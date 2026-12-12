#include "crc32.h"
#include "endian.h"
#include "commands.h"
#include "elf_footprint.h"
#include "elf_symbols.h"
#include "file.h"
#include "game_metadata.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "host test failed at %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        return 0; \
    } \
} while (0)

static int path_join(char *output, size_t output_size, const char *a, const char *b)
{
    size_t length = strlen(a);
    const char *separator = length != 0 && (a[length - 1] == '/' || a[length - 1] == '\\') ? "" : "/";
    int written = snprintf(output, output_size, "%s%s%s", a, separator, b);
    return written >= 0 && (size_t)written < output_size;
}

static int write_text(const char *path, const char *text)
{
    return host_make_parent_directories(path) && host_write_file(path, text, strlen(text));
}

static int buffer_equal(const host_buffer_t *a, const host_buffer_t *b)
{
    return a->size == b->size && (a->size == 0 || memcmp(a->data, b->data, a->size) == 0);
}

static int buffer_contains(const host_buffer_t *buffer, const char *needle)
{
    size_t needle_size = strlen(needle);
    size_t i;
    if (needle_size == 0)
        return 1;
    if (needle_size > buffer->size)
        return 0;
    for (i = 0; i <= buffer->size - needle_size; ++i) {
        if (memcmp(buffer->data + i, needle, needle_size) == 0)
            return 1;
    }
    return 0;
}

static void write_elf_integer(uint8_t *where, uint64_t value, size_t bytes, int big_endian)
{
    size_t i;
    for (i = 0; i < bytes; ++i) {
        size_t shift = big_endian ? bytes - 1 - i : i;
        where[i] = (uint8_t)(value >> (shift * 8));
    }
}

static void elf_test_section(uint8_t *data, size_t header, int elf64, int big_endian,
    uint32_t type, uint64_t flags, uint64_t offset, uint64_t size)
{
    write_elf_integer(data + header + 4, type, 4, big_endian);
    write_elf_integer(data + header + 8, flags, elf64 ? 8 : 4, big_endian);
    write_elf_integer(data + header + (elf64 ? 24 : 16), offset,
        elf64 ? 8 : 4, big_endian);
    write_elf_integer(data + header + (elf64 ? 32 : 20), size,
        elf64 ? 8 : 4, big_endian);
}

static int test_elf_footprint(const char *source_dir, const char *scratch_dir)
{
    uint8_t bytes[1024];
    host_buffer_t file;
    host_elf_footprint_t result;
    char error[128];
    int elf64;
    int big_endian;
    (void)source_dir;
    (void)scratch_dir;

    host_buffer_init(&file);
    file.data = bytes;
    file.size = sizeof(bytes);
    file.capacity = sizeof(bytes);

    for (elf64 = 0; elf64 <= 1; ++elf64) {
        for (big_endian = 0; big_endian <= 1; ++big_endian) {
            const size_t section_header = 256;
            const size_t section_stride = elf64 ? 64 : 40;
            memset(bytes, 0, sizeof(bytes));
            memcpy(bytes, "\177ELF", 4);
            bytes[4] = (uint8_t)(elf64 ? 2 : 1);
            bytes[5] = (uint8_t)(big_endian ? 2 : 1);
            bytes[6] = 1;
            write_elf_integer(bytes + (elf64 ? 32 : 28),
                128, elf64 ? 8 : 4, big_endian);
            write_elf_integer(bytes + (elf64 ? 54 : 42),
                elf64 ? 56 : 32, 2, big_endian);
            write_elf_integer(bytes + (elf64 ? 56 : 44), 1, 2, big_endian);
            write_elf_integer(bytes + 128, 1, 4, big_endian);
            write_elf_integer(bytes + 128 + (elf64 ? 8 : 4),
                64, elf64 ? 8 : 4, big_endian);
            write_elf_integer(bytes + 128 + (elf64 ? 32 : 16),
                60, elf64 ? 8 : 4, big_endian);
            write_elf_integer(bytes + 128 + (elf64 ? 40 : 20),
                100, elf64 ? 8 : 4, big_endian);
            write_elf_integer(bytes + (elf64 ? 40 : 32),
                section_header, elf64 ? 8 : 4, big_endian);
            write_elf_integer(bytes + (elf64 ? 58 : 46), section_stride, 2, big_endian);
            write_elf_integer(bytes + (elf64 ? 60 : 48), 5, 2, big_endian);
            elf_test_section(bytes, section_header + section_stride,
                elf64, big_endian, 1, 2 | 4, 64, 10);
            elf_test_section(bytes, section_header + section_stride * 2,
                elf64, big_endian, 1, 2, 96, 20);
            elf_test_section(bytes, section_header + section_stride * 3,
                elf64, big_endian, 1, 2 | 1, 128, 30);
            elf_test_section(bytes, section_header + section_stride * 4,
                elf64, big_endian, 8, 2 | 1, 768, 40);

            CHECK(host_elf_footprint_parse(&file, &result, error, sizeof(error)));
            CHECK(result.elf_class == (unsigned int)(elf64 ? 2 : 1));
            CHECK(result.byte_order == (unsigned int)(big_endian ? 2 : 1));
            CHECK(result.file_bytes == sizeof(bytes));
            CHECK(result.text_bytes == 10);
            CHECK(result.rodata_bytes == 20);
            CHECK(result.data_bytes == 30);
            CHECK(result.bss_bytes == 40);
            CHECK(result.load_file_bytes == 60);
            CHECK(result.load_memory_bytes == 100);
            bytes[0] = 'X';
            CHECK(!host_elf_footprint_parse(&file, &result, error, sizeof(error)));
            bytes[0] = 0x7f;
            write_elf_integer(bytes + (elf64 ? 40 : 32), 1010,
                elf64 ? 8 : 4, big_endian);
            CHECK(!host_elf_footprint_parse(&file, &result, error, sizeof(error)));
            write_elf_integer(bytes + (elf64 ? 40 : 32), section_header,
                elf64 ? 8 : 4, big_endian);
            elf_test_section(bytes, section_header + section_stride,
                elf64, big_endian, 1, 2 | 4, 950, 100);
            CHECK(!host_elf_footprint_parse(&file, &result, error, sizeof(error)));
        }
    }
    return 1;
}

/* a 32-bit ELF with .text, .symtab and .strtab: functions, labels and
   symbols that elf-symbols leaves out */
static void elf_test_symbol(uint8_t *at, uint32_t name, uint32_t value, uint32_t size,
    unsigned int type, uint16_t section, int big_endian)
{
    write_elf_integer(at, name, 4, big_endian);
    write_elf_integer(at + 4, value, 4, big_endian);
    write_elf_integer(at + 8, size, 4, big_endian);
    at[12] = (uint8_t)(0x10 | type);
    write_elf_integer(at + 14, section, 2, big_endian);
}

static int test_elf_symbols(const char *scratch_dir)
{
    static const char strings[] = "\0_ftext\0main\0helper\0table\0label\0.L1\0";
    uint8_t bytes[1024];
    host_buffer_t file;
    host_buffer_t text;
    host_elf_symbols_t symbols;
    char error[128];
    char elf_path[1024], out_path[1024], id_path[1024];
    char *args[7];
    int big_endian;

    for (big_endian = 0; big_endian <= 1; ++big_endian) {
        const size_t sections = 512, stride = 40, symtab = 128, strtab = 448;
        memset(bytes, 0, sizeof(bytes));
        memcpy(bytes, "\177ELF", 4);
        bytes[4] = 1;
        bytes[5] = (uint8_t)(big_endian ? 2 : 1);
        bytes[6] = 1;
        write_elf_integer(bytes + 32, sections, 4, big_endian);
        write_elf_integer(bytes + 46, stride, 2, big_endian);
        write_elf_integer(bytes + 48, 5, 2, big_endian);
        /* 1: .text, 2: .data, 3: .symtab (link 4), 4: .strtab */
        elf_test_section(bytes, sections + stride, 0, big_endian, 1, 2 | 4, 64, 64);
        elf_test_section(bytes, sections + stride * 2, 0, big_endian, 1, 2 | 1, 64, 0);
        elf_test_section(bytes, sections + stride * 3, 0, big_endian, 2, 0, symtab, 16 * 7);
        write_elf_integer(bytes + sections + stride * 3 + 24, 4, 4, big_endian);
        write_elf_integer(bytes + sections + stride * 3 + 36, 16, 4, big_endian);
        elf_test_section(bytes, sections + stride * 4, 0, big_endian, 3, 0, strtab,
            sizeof(strings));
        memcpy(bytes + strtab, strings, sizeof(strings));
        elf_test_symbol(bytes + symtab + 16, 1, 0x100, 0, 0, 1, big_endian);      /* _ftext */
        elf_test_symbol(bytes + symtab + 32, 8, 0x100, 0x40, 2, 1, big_endian);   /* main */
        elf_test_symbol(bytes + symtab + 48, 13, 0x140, 0x20, 2, 1, big_endian);  /* helper */
        elf_test_symbol(bytes + symtab + 64, 20, 0x10, 4, 1, 2, big_endian);      /* table */
        elf_test_symbol(bytes + symtab + 80, 26, 0x180, 0, 0, 1, big_endian);     /* label */
        elf_test_symbol(bytes + symtab + 96, 32, 0x190, 0, 0, 1, big_endian);    /* .L1 */

        host_buffer_init(&file);
        file.data = bytes;
        file.size = sizeof(bytes);
        file.capacity = sizeof(bytes);
        CHECK(host_elf_symbols_parse(&file, &symbols, error, sizeof(error)));
        CHECK(symbols.count == 4);
        CHECK(strcmp(symbols.items[0].name, "main") == 0 && symbols.items[0].is_function);
        CHECK(strcmp(symbols.items[1].name, "_ftext") == 0 && !symbols.items[1].is_function);
        CHECK(strcmp(symbols.items[2].name, "helper") == 0 && symbols.items[2].value == 0x140);
        CHECK(strcmp(symbols.items[3].name, "label") == 0 && symbols.items[3].size == 0);
        host_elf_symbols_free(&symbols);
    }

    CHECK(path_join(elf_path, sizeof(elf_path), scratch_dir, "symbols.elf"));
    CHECK(path_join(out_path, sizeof(out_path), scratch_dir, "symbols.txt"));
    CHECK(path_join(id_path, sizeof(id_path), scratch_dir, "build_id.c"));
    CHECK(host_write_file(elf_path, bytes, sizeof(bytes)));
    CHECK(write_text(id_path, "/* source: \"x\" */\nconst char id[] = \"1.0.0 (abc, built now)\";\n"));
    args[0] = "elf-symbols";
    args[1] = elf_path;
    args[2] = out_path;
    args[3] = "--build-id-from";
    args[4] = id_path;
    args[5] = NULL;
    CHECK(command_elf_symbols(5, args) == 0);
    host_buffer_init(&text);
    CHECK(host_read_file(out_path, &text));
    CHECK(buffer_contains(&text, "# build 1.0.0 (abc, built now)\n# base _ftext\n"
        "00000000 40 main\n00000040 20 helper\n00000080 0 label\n"));
    CHECK(!buffer_contains(&text, " 0 _ftext\n"));
    host_buffer_free(&text);
    return 1;
}

static int test_metadata(const char *source_dir, const char *scratch_dir)
{
    static const size_t expected_count = 63;
    host_game_metadata_t metadata;
    host_buffer_t first;
    host_buffer_t second;
    host_buffer_t list;
    const host_metadata_record_t *record;
    uint32_t expected_crc;
    char path[1024];
    char error[1024];
    (void)scratch_dir;

    host_game_metadata_init(&metadata);
    host_buffer_init(&first);
    host_buffer_init(&second);
    host_buffer_init(&list);
    CHECK(path_join(path, sizeof(path), source_dir, "metadata/cps3.tsv"));
    CHECK(host_game_metadata_load(path, HOST_CORE_CPS3, &metadata, error, sizeof(error)));
    CHECK(host_game_metadata_validate(&metadata, NULL, error, sizeof(error)));
    CHECK(metadata.count == expected_count);
    CHECK(host_game_metadata_build_blob(&metadata, &first, error, sizeof(error)));
    CHECK(host_game_metadata_build_blob(&metadata, &second, error, sizeof(error)));
    CHECK(buffer_equal(&first, &second));
    CHECK(first.size >= 32);
    CHECK(memcmp(first.data, "NJGM", 4) == 0);
    CHECK(host_read_le16(first.data + 4) == 1);
    CHECK(host_read_le16(first.data + 6) == (uint16_t)HOST_CORE_CPS3);
    CHECK(host_read_le32(first.data + 8) == expected_count);
    CHECK(host_read_le32(first.data + 12) == 52);
    CHECK(host_read_le32(first.data + 16) == 32);
    CHECK((size_t)host_read_le32(first.data + 20)
        + (size_t)host_read_le32(first.data + 24) == first.size);
    expected_crc = host_crc32(first.data + 32, first.size - 32);
    CHECK(host_read_le32(first.data + 28) == expected_crc);

    CHECK(host_game_metadata_build_gamelist(&metadata, &list, error, sizeof(error)));
    CHECK(buffer_contains(&list, "Generated from metadata/cps3.tsv"));
    CHECK(buffer_contains(&list, "sfiii3"));

    record = host_game_metadata_find(&metadata, "sfiii3");
    CHECK(record != NULL && record->titles[0][0] != '\0');
    record = host_game_metadata_find(&metadata, "sfiii2");
    CHECK(record != NULL);
    record = host_game_metadata_find(&metadata, "redearth");
    CHECK(record != NULL);

    host_buffer_free(&list);
    host_buffer_free(&second);
    host_buffer_free(&first);
    host_game_metadata_free(&metadata);
    return 1;
}

static void usage(const char *program)
{
    fprintf(stderr, "usage: %s --source-dir DIR --scratch-dir DIR --suite SUITE\n", program);
}

int main(int argc, char **argv)
{
    const char *source_dir = NULL;
    const char *scratch_dir = NULL;
    const char *suite = NULL;
    int i;
    int ok = 0;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--source-dir") == 0 && i + 1 < argc)
            source_dir = argv[++i];
        else if (strcmp(argv[i], "--scratch-dir") == 0 && i + 1 < argc)
            scratch_dir = argv[++i];
        else if (strcmp(argv[i], "--suite") == 0 && i + 1 < argc)
            suite = argv[++i];
        else {
            usage(argv[0]);
            return 2;
        }
    }
    if (source_dir == NULL || scratch_dir == NULL || suite == NULL) {
        usage(argv[0]);
        return 2;
    }
    if (!host_make_directories(scratch_dir)) {
        fprintf(stderr, "could not create scratch directory: %s\n", scratch_dir);
        return 1;
    }

    if (strcmp(suite, "metadata") == 0)
        ok = test_metadata(source_dir, scratch_dir);
    else if (strcmp(suite, "elf") == 0)
        ok = test_elf_footprint(source_dir, scratch_dir) && test_elf_symbols(scratch_dir);
    else {
        fprintf(stderr, "unknown host test suite: %s\n", suite);
        return 2;
    }
    if (!ok)
        return 1;
    printf("PASS: host-tool %s suite\n", suite);
    return 0;
}
