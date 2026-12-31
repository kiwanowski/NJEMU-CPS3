/******************************************************************************
 *
 *    zip_archive.c
 *
 *    Explicit ZIP archive and entry objects backed by miniz
 *
 ******************************************************************************/

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include <miniz.h>

#include "common/zip_archive.h"

#define ZIP_ENTRY_BYTE_CACHE_SIZE 4096

/* An archive is read in whole blocks of its file, to memory that starts on a
   cache line: anything else takes the PSP longer. */
#define ZIP_BLOCK_SIZE 0x10000
#define ZIP_BLOCK_ALIGN 64

typedef struct zip_archive_state_t
{
    mz_zip_archive archive;
    int fd;
    unsigned char *memory;
    unsigned char *block;       /* in memory: the last block read */
    mz_uint64 block_start;      /* its place in the file */
    size_t block_size;          /* 0: there is none */
} zip_archive_state_t;

typedef struct zip_entry_state_t
{
    mz_zip_reader_extract_iter_state *reader;
    uint64_t size;
    uint64_t bytes_read;
    uint32_t crc32;
    unsigned char *byte_cache;
    size_t byte_cache_pos;
    size_t byte_cache_len;
} zip_entry_state_t;

static bool zip_entry_info_from_stat(const mz_zip_archive_file_stat *stat,
                                     zip_entry_info_t *info)
{
    if (stat == NULL || info == NULL)
        return false;

    strncpy(info->name, stat->m_filename, sizeof(info->name) - 1);
    info->name[sizeof(info->name) - 1] = '\0';
    info->size = stat->m_uncomp_size;
    info->crc32 = stat->m_crc32;
    return true;
}

/* What miniz asks for. Not from a FILE: the PSP's C library knows only -1 as an
   error, and fseek() took the firmware's other error codes for a place in the
   file. If the PSP fell asleep while an archive was opened, the program
   crashed. */
static size_t zip_archive_read(void *opaque, mz_uint64 offset, void *dst, size_t size)
{
    zip_archive_state_t *state = opaque;
    size_t done = 0;

    while (done < size)
    {
        const size_t skip = (size_t)((offset + done) % ZIP_BLOCK_SIZE);
        const mz_uint64 start = offset + done - skip;
        size_t length;

        if (state->block_size == 0 || state->block_start != start)
        {
            ssize_t result;

            state->block_size = 0;
            if (lseek(state->fd, (off_t)start, SEEK_SET) != (off_t)start)
                break;
            result = read(state->fd, state->block, ZIP_BLOCK_SIZE);
            if (result <= 0)
                break;
            state->block_start = start;
            state->block_size = (size_t)result;
        }
        if (skip >= state->block_size)
            break;

        length = state->block_size - skip;
        if (length > size - done)
            length = size - done;
        memcpy((unsigned char *)dst + done, state->block + skip, length);
        done += length;
    }

    return done;
}

static void zip_archive_free(zip_archive_state_t *state)
{
    if (state->fd >= 0)
        close(state->fd);
    free(state->memory);
    free(state);
}

bool zip_archive_open(zip_archive_t *archive, const char *path)
{
    zip_archive_state_t *state;
    off_t size;

    if (archive == NULL || path == NULL || archive->state != NULL)
        return false;

    state = calloc(1, sizeof(*state));
    if (state == NULL)
        return false;

    state->fd = open(path, O_RDONLY);
    if (state->fd < 0)
        goto error;
    size = lseek(state->fd, 0, SEEK_END);
    if (size <= 0)
        goto error;

    state->memory = malloc(ZIP_BLOCK_SIZE + ZIP_BLOCK_ALIGN - 1);
    if (state->memory == NULL)
        goto error;
    state->block = state->memory +
        (0 - (uintptr_t)state->memory) % ZIP_BLOCK_ALIGN;

    state->archive.m_pRead = zip_archive_read;
    state->archive.m_pIO_opaque = state;
    if (!mz_zip_reader_init(&state->archive, (mz_uint64)size, 0))
        goto error;

    archive->state = state;
    return true;

error:
    zip_archive_free(state);
    return false;
}

void zip_archive_close(zip_archive_t *archive)
{
    zip_archive_state_t *state;

    if (archive == NULL)
        return;

    state = archive->state;
    if (state != NULL)
    {
        mz_zip_reader_end(&state->archive);
        zip_archive_free(state);
    }

    memset(archive, 0, sizeof(*archive));
}

bool zip_archive_stat(zip_archive_t *archive,
                      const char *name,
                      zip_entry_info_t *info)
{
    zip_archive_state_t *state;
    mz_zip_archive_file_stat stat;
    int index;

    if (archive == NULL || name == NULL || info == NULL)
        return false;

    state = archive->state;
    if (state == NULL)
        return false;

    index = mz_zip_reader_locate_file(&state->archive, name, NULL, 0);
    if (index < 0)
        return false;
    if (!mz_zip_reader_file_stat(&state->archive, (mz_uint)index, &stat))
        return false;

    return zip_entry_info_from_stat(&stat, info);
}

bool zip_archive_find_crc(zip_archive_t *archive,
                          uint32_t crc32,
                          zip_entry_info_t *info)
{
    zip_archive_state_t *state;
    mz_uint i;
    mz_uint count;

    if (archive == NULL || info == NULL)
        return false;

    state = archive->state;
    if (state == NULL)
        return false;

    count = mz_zip_reader_get_num_files(&state->archive);
    for (i = 0; i < count; ++i)
    {
        mz_zip_archive_file_stat stat;

        if (!mz_zip_reader_file_stat(&state->archive, i, &stat))
            continue;
        if (stat.m_crc32 == crc32)
            return zip_entry_info_from_stat(&stat, info);
    }

    return false;
}

bool zip_entry_open(zip_archive_t *archive,
                    const char *name,
                    zip_entry_t *entry)
{
    zip_archive_state_t *archive_state;
    zip_entry_state_t *entry_state;
    mz_zip_archive_file_stat stat;
    int index;

    if (archive == NULL || name == NULL || entry == NULL || entry->state != NULL)
        return false;

    archive_state = archive->state;
    if (archive_state == NULL)
        return false;

    entry_state = calloc(1, sizeof(*entry_state));
    if (entry_state == NULL)
        return false;

    index = mz_zip_reader_locate_file(&archive_state->archive, name, NULL, 0);
    if (index < 0)
        goto error;
    if (!mz_zip_reader_file_stat(&archive_state->archive, (mz_uint)index, &stat))
        goto error;

    entry_state->reader = mz_zip_reader_extract_iter_new(&archive_state->archive,
                                                        (mz_uint)index,
                                                        0);
    if (entry_state->reader == NULL)
        goto error;

    entry_state->size = stat.m_uncomp_size;
    entry_state->crc32 = stat.m_crc32;
    entry->state = entry_state;
    return true;

error:
    free(entry_state);
    return false;
}

size_t zip_entry_read(zip_entry_t *entry, void *dst, size_t size)
{
    zip_entry_state_t *state;
    size_t result;

    if (entry == NULL || dst == NULL || size == 0)
        return 0;

    state = entry->state;
    if (state == NULL || state->reader == NULL)
        return 0;

    result = mz_zip_reader_extract_iter_read(state->reader, dst, size);
    state->bytes_read += result;
    return result;
}

int zip_entry_getc(zip_entry_t *entry)
{
    zip_entry_state_t *state;

    if (entry == NULL)
        return EOF;

    state = entry->state;
    if (state == NULL || state->reader == NULL)
        return EOF;

    if (state->byte_cache == NULL)
    {
        state->byte_cache = malloc(ZIP_ENTRY_BYTE_CACHE_SIZE);
        if (state->byte_cache == NULL)
        {
            unsigned char value;
            return zip_entry_read(entry, &value, 1) == 1 ? value : EOF;
        }
    }

    if (state->byte_cache_pos >= state->byte_cache_len)
    {
        state->byte_cache_len = zip_entry_read(entry,
                                               state->byte_cache,
                                               ZIP_ENTRY_BYTE_CACHE_SIZE);
        state->byte_cache_pos = 0;
        if (state->byte_cache_len == 0)
            return EOF;
    }

    return state->byte_cache[state->byte_cache_pos++] & 0xff;
}

bool zip_entry_is_open(const zip_entry_t *entry)
{
    return entry != NULL && entry->state != NULL;
}

bool zip_entry_close(zip_entry_t *entry)
{
    zip_entry_state_t *state;
    bool complete;
    bool ok = true;

    if (entry == NULL)
        return false;

    state = entry->state;
    if (state != NULL)
    {
        /* Preserve the established behavior: a CRC failure matters only after
           the complete uncompressed entry has been consumed. */
        complete = state->bytes_read >= state->size;
        if (state->reader != NULL)
        {
            /* The CRC of what was read decides, not the reader's own result:
               that also fails if the read ended just before the end mark of
               the compressed data. */
            ok = !complete || state->reader->file_crc32 == state->crc32;
            mz_zip_reader_extract_iter_free(state->reader);
        }
        free(state->byte_cache);
        free(state);
    }

    memset(entry, 0, sizeof(*entry));
    return ok;
}
