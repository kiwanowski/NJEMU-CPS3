#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include <miniz.h>

/* The archive's file: how it is read, and errors. (On a PSP not every error is
   -1, and after sleep mode no call for a file that was open works again.) */
#define BLOCK 0x10000
static int calls, reads;
static int fail_from, fail_to;  /* these calls. 0: none */
static int error;               /* not negative: only so many bytes are read */

static bool fails(void)
{
    ++calls;
    return calls >= fail_from && calls < fail_to;
}

static int test_open(const char *path, int flags)
{
    return fails() ? (error < 0 ? error : -1) : open(path, flags);
}

static off_t test_lseek(int fd, off_t offset, int whence)
{
    return fails() ? (error < 0 ? error : -1) : lseek(fd, offset, whence);
}

static ssize_t test_read(int fd, void *dst, size_t size)
{
    /* only so is a PSP as fast as it can be */
    assert(size == BLOCK && (uintptr_t)dst % 64 == 0);
    assert(lseek(fd, 0, SEEK_CUR) % BLOCK == 0);
    ++reads;
    if (!fails())
        return read(fd, dst, size);
    memset(dst, 0xee, size);
    return error < 0 ? error : read(fd, dst, (size_t)error);
}

#define open test_open
#define lseek test_lseek
#define read test_read
#include "common/zip_archive.c"
#undef open
#undef lseek
#undef read

#ifndef TEST_ZIP_ARCHIVE_PATH
#define TEST_ZIP_ARCHIVE_PATH "zip_archive_tests.zip"
#endif

#ifndef TEST_ZIP_DIRECTORY
#define TEST_ZIP_DIRECTORY "."
#endif

/* 64 KB, what miniz reads of a file at a time */
#define READ_SIZE 65536
#define DELTA_SIZE (READ_SIZE - 5)

static unsigned char delta[DELTA_SIZE];

/* A good entry whose compressed data goes on after its last byte, as some
   programs write it: a stored block that fills the first read exactly, and an
   empty last block behind it. */
static void add_delta(mz_zip_archive *writer)
{
    static unsigned char packed[READ_SIZE + 5];
    static const unsigned char last[5] = { 0x01, 0x00, 0x00, 0xff, 0xff };
    size_t i;

    for (i = 0; i < DELTA_SIZE; ++i)
        delta[i] = (unsigned char)(i * 7 + (i >> 8));
    packed[0] = 0x00;
    packed[1] = DELTA_SIZE & 0xff;
    packed[2] = DELTA_SIZE >> 8;
    packed[3] = (unsigned char)~packed[1];
    packed[4] = (unsigned char)~packed[2];
    memcpy(packed + 5, delta, DELTA_SIZE);
    memcpy(packed + READ_SIZE, last, sizeof(last));
    assert(mz_zip_writer_add_mem_ex(writer, "delta.bin", packed, sizeof(packed),
                                    NULL, 0, MZ_ZIP_FLAG_COMPRESSED_DATA, DELTA_SIZE,
                                    (mz_uint32)mz_crc32(MZ_CRC32_INIT, delta, DELTA_SIZE)));
}

/* one bit of delta.bin's data turned over in the finished archive */
static void damage_test_archive(const char *path)
{
    static unsigned char file[2 * READ_SIZE];
    FILE *f = fopen(path, "r+b");
    size_t size, i;

    assert(f != NULL);
    size = fread(file, 1, sizeof(file), f);
    for (i = 0; i + 64 <= size && memcmp(file + i, delta + 1000, 64) != 0; ++i)
        ;
    assert(i + 64 <= size);
    file[i] ^= 0x10;
    assert(fseek(f, (long)i, SEEK_SET) == 0);
    assert(fwrite(file + i, 1, 1, f) == 1);
    assert(fclose(f) == 0);
}

/* what zip_entry_close() says of delta.bin after reading 'size' bytes of it;
   *same: they are the right ones */
static bool delta_closes(const char *path, size_t size, bool *same)
{
    static unsigned char read[DELTA_SIZE];
    zip_archive_t archive = { 0 };
    zip_entry_t entry = { 0 };
    bool ok;

    assert(zip_archive_open(&archive, path));
    assert(zip_entry_open(&archive, "delta.bin", &entry));
    assert(zip_entry_read(&entry, read, size) == size);
    *same = memcmp(read, delta, size) == 0;
    ok = zip_entry_close(&entry);
    zip_archive_close(&archive);
    return ok;
}

static void create_test_archive(const char *path)
{
    static const char alpha[] = "Hello from Alpha";
    static const unsigned char beta[] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x60 };
    mz_zip_archive writer;

    remove(path);
    memset(&writer, 0, sizeof(writer));
    assert(mz_zip_writer_init_file(&writer, path, 0));
    assert(mz_zip_writer_add_mem(&writer,
                                 "Alpha.TXT",
                                 alpha,
                                 sizeof(alpha) - 1,
                                 MZ_BEST_SPEED));
    assert(mz_zip_writer_add_mem(&writer,
                                 "beta.bin",
                                 beta,
                                 sizeof(beta),
                                 MZ_BEST_SPEED));
    add_delta(&writer);
    assert(mz_zip_writer_finalize_archive(&writer));
    assert(mz_zip_writer_end(&writer));
}

/* An archive of several blocks. 'big' does not become smaller, and neither of
   its ends is at the end of a block. */
#define BIG_SIZE (6 * BLOCK + 1234)
static unsigned char big[BIG_SIZE], big_copy[BIG_SIZE];

static void create_big_archive(const char *path)
{
    mz_zip_archive writer;
    uint32_t x = 1;
    size_t i;

    for (i = 0; i < BIG_SIZE; ++i)
    {
        x = x * 1664525u + 1013904223u;
        big[i] = (unsigned char)(x >> 24);
    }
    remove(path);
    memset(&writer, 0, sizeof(writer));
    assert(mz_zip_writer_init_file(&writer, path, 0));
    assert(mz_zip_writer_add_mem(&writer, "first.bin", big, 100, MZ_NO_COMPRESSION));
    assert(mz_zip_writer_add_mem(&writer, "big.bin", big, BIG_SIZE, MZ_BEST_SPEED));
    assert(mz_zip_writer_finalize_archive(&writer));
    assert(mz_zip_writer_end(&writer));
}

/* the whole way to big.bin and through it, 'step' bytes at a time. false: an
   error was reported on the way */
static bool read_big(const char *path, size_t step)
{
    zip_archive_t archive = { 0 };
    zip_entry_info_t info;
    zip_entry_t entry = { 0 };
    size_t size = 0;
    bool ok = false;

    calls = reads = 0;
    memset(big_copy, 0, BIG_SIZE);
    if (!zip_archive_open(&archive, path))
        return false;
    if (zip_archive_find_crc(&archive, (uint32_t)mz_crc32(MZ_CRC32_INIT, big, BIG_SIZE), &info) &&
        zip_entry_open(&archive, info.name, &entry))
    {
        while (size < BIG_SIZE)
        {
            const size_t wanted = step < BIG_SIZE - size ? step : BIG_SIZE - size;
            const size_t n = zip_entry_read(&entry, big_copy + size, wanted);

            size += n;
            if (n < wanted)
                break;
        }
        ok = zip_entry_close(&entry) && size == BIG_SIZE;
    }
    zip_archive_close(&archive);
    /* what is said to be right must be right */
    assert(!ok || memcmp(big, big_copy, BIG_SIZE) == 0);
    return ok;
}

/* an error in the second block: the first one is read again, too */
static void test_reading_again(const char *path)
{
    zip_archive_t archive = { 0 };
    zip_entry_t entry = { 0 };

    assert(zip_archive_open(&archive, path));
    assert(zip_entry_open(&archive, "big.bin", &entry));
    calls = 0;
    error = -1;
    fail_from = 2;
    fail_to = 3;
    assert(zip_entry_read(&entry, big_copy, BIG_SIZE) < BIG_SIZE && calls == 2);
    zip_entry_close(&entry);
    fail_from = fail_to = 0;
    memset(big_copy, 0, BIG_SIZE);
    assert(zip_entry_open(&archive, "big.bin", &entry));
    assert(zip_entry_read(&entry, big_copy, BIG_SIZE) == BIG_SIZE);
    assert(zip_entry_close(&entry) && memcmp(big, big_copy, BIG_SIZE) == 0);
    zip_archive_close(&archive);
}

static void test_reading(const char *path)
{
    static const int errors[] = { -1, (int)0x80020321, (int)0x80010013, 0, 100 };
    int all, i, e;

    create_big_archive(path);
    assert(read_big(path, BIG_SIZE));
    /* the directory at the end, then each block once */
    assert(reads <= 1 + BIG_SIZE / BLOCK + 2);
    all = calls;
    assert(read_big(path, 1000) && calls == all);

    for (e = 0; e < (int)(sizeof(errors) / sizeof(errors[0])); ++e)
    {
        error = errors[e];
        for (i = 1; i <= all; ++i)
        {
            /* only this call, or none works from then on */
            fail_from = i;
            fail_to = i + 1;
            assert(!read_big(path, BIG_SIZE));
            fail_to = all + 1000;
            assert(!read_big(path, 1000));
        }
    }
    fail_from = fail_to = 0;
    assert(read_big(path, BIG_SIZE));
    test_reading_again(path);
    remove(path);
}

int main(void)
{
    static const char alpha[] = "Hello from Alpha";
    static const unsigned char beta[] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x60 };
    const uint32_t alpha_crc = (uint32_t)mz_crc32(MZ_CRC32_INIT,
                                                  (const unsigned char *)alpha,
                                                  sizeof(alpha) - 1);
    const uint32_t beta_crc = (uint32_t)mz_crc32(MZ_CRC32_INIT,
                                                 beta,
                                                 sizeof(beta));
    zip_archive_t archive = { 0 };
    zip_archive_t directory_archive = { 0 };
    zip_entry_info_t info;
    zip_entry_t alpha_entry = { 0 };
    zip_entry_t beta_entry = { 0 };
    unsigned char buffer[64];
    size_t length;
    size_t i;
    bool same;

    create_test_archive(TEST_ZIP_ARCHIVE_PATH);

    assert(!zip_archive_open(&directory_archive, TEST_ZIP_DIRECTORY));
    assert(zip_archive_open(&archive, TEST_ZIP_ARCHIVE_PATH));
    assert(!zip_archive_open(&archive, TEST_ZIP_ARCHIVE_PATH));

    /* Filename lookup remains case-insensitive and metadata-only. */
    assert(zip_archive_stat(&archive, "alpha.txt", &info));
    assert(strcmp(info.name, "Alpha.TXT") == 0);
    assert(info.size == sizeof(alpha) - 1);
    assert(info.crc32 == alpha_crc);

    assert(zip_archive_find_crc(&archive, beta_crc, &info));
    assert(strcmp(info.name, "beta.bin") == 0);
    assert(info.size == sizeof(beta));
    assert(!zip_archive_find_crc(&archive, 0x12345678U, &info));

    /* Two entries may be open at once; opening one must not close the other. */
    assert(!zip_entry_is_open(&alpha_entry));
    assert(zip_entry_open(&archive, "ALPHA.TXT", &alpha_entry));
    assert(zip_entry_is_open(&alpha_entry));
    assert(!zip_entry_open(&archive, "beta.bin", &alpha_entry));
    assert(zip_entry_open(&archive, "beta.bin", &beta_entry));
    assert(zip_entry_read(&alpha_entry, buffer, 5) == 5);
    assert(memcmp(buffer, alpha, 5) == 0);
    assert(zip_entry_read(&beta_entry, buffer, 3) == 3);
    assert(memcmp(buffer, beta, 3) == 0);
    assert(zip_entry_close(&alpha_entry));
    assert(!zip_entry_is_open(&alpha_entry));
    assert(zip_entry_close(&beta_entry));

    /* Sequential reuse has no hidden iterator or byte-cache state. */
    assert(zip_entry_open(&archive, "beta.bin", &beta_entry));
    for (i = 0; i < sizeof(beta); ++i)
        assert(zip_entry_getc(&beta_entry) == beta[i]);
    assert(zip_entry_getc(&beta_entry) == EOF);
    assert(zip_entry_close(&beta_entry));

    assert(zip_entry_open(&archive, "Alpha.TXT", &alpha_entry));
    memset(buffer, 0, sizeof(buffer));
    length = zip_entry_read(&alpha_entry, buffer, sizeof(buffer));
    assert(length == sizeof(alpha) - 1);
    assert(memcmp(buffer, alpha, length) == 0);
    assert(zip_entry_read(&alpha_entry, buffer, sizeof(buffer)) == 0);
    assert(zip_entry_close(&alpha_entry));

    zip_archive_close(&archive);

    /* Data read to its end is right or wrong by its CRC alone; data read in
       part is not judged. */
    assert(delta_closes(TEST_ZIP_ARCHIVE_PATH, DELTA_SIZE, &same) && same);
    damage_test_archive(TEST_ZIP_ARCHIVE_PATH);
    assert(!delta_closes(TEST_ZIP_ARCHIVE_PATH, DELTA_SIZE, &same) && !same);
    assert(delta_closes(TEST_ZIP_ARCHIVE_PATH, DELTA_SIZE / 2, &same) && !same);

    test_reading(TEST_ZIP_ARCHIVE_PATH);

    remove(TEST_ZIP_ARCHIVE_PATH);
    return 0;
}
