#include "elf_symbols.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    ELF32_CLASS = 1,
    ELF64_CLASS = 2,
    ELF_LITTLE_ENDIAN = 1,
    ELF_BIG_ENDIAN = 2,
    ELF_SECTION_SYMTAB = 2,
    ELF_SECTION_EXEC = 4,
    ELF_SYMBOL_NOTYPE = 0,
    ELF_SYMBOL_FUNC = 2,
    ELF_SECTION_INDEX_RESERVED = 0xff00
};

static uint64_t read_uint(const uint8_t *ptr, size_t bytes, unsigned int order)
{
    uint64_t value = 0;
    size_t i;

    for (i = 0; i < bytes; ++i) {
        size_t at = order == ELF_LITTLE_ENDIAN ? bytes - 1 - i : i;
        value = (value << 8) | ptr[at];
    }
    return value;
}

static int in_range(uint64_t offset, uint64_t length, size_t file_size)
{
    return offset <= (uint64_t)file_size && length <= (uint64_t)file_size - offset;
}

static int invalid(char *error, size_t error_size, const char *reason)
{
    if (error_size != 0)
        snprintf(error, error_size, "%s", reason);
    return 0;
}

static int compare_symbols(const void *a, const void *b)
{
    const host_elf_symbol_t *x = (const host_elf_symbol_t *)a;
    const host_elf_symbol_t *y = (const host_elf_symbol_t *)b;

    if (x->value != y->value)
        return x->value < y->value ? -1 : 1;
    if (x->is_function != y->is_function)
        return x->is_function ? -1 : 1;
    return strcmp(x->name, y->name);
}

typedef struct elf_layout {
    const uint8_t *bytes;
    size_t size;
    unsigned int order;
    int elf64;
    uint64_t sections_offset;
    uint64_t section_stride;
    uint64_t section_count;
} elf_layout_t;

static const uint8_t *section_header(const elf_layout_t *elf, uint64_t index)
{
    return elf->bytes + (size_t)(elf->sections_offset + index * elf->section_stride);
}

static uint64_t section_field(const elf_layout_t *elf, uint64_t index, int field)
{
    /* field: 0 type, 1 flags, 2 offset, 3 size, 4 link, 5 entry size */
    static const size_t at32[] = {4, 8, 16, 20, 24, 36};
    static const size_t at64[] = {4, 8, 24, 32, 40, 56};
    static const size_t width32[] = {4, 4, 4, 4, 4, 4};
    static const size_t width64[] = {4, 8, 8, 8, 4, 8};
    const uint8_t *header = section_header(elf, index);

    return elf->elf64 ? read_uint(header + at64[field], width64[field], elf->order)
                      : read_uint(header + at32[field], width32[field], elf->order);
}

int host_elf_symbols_parse(const host_buffer_t *file, host_elf_symbols_t *result,
    char *error, size_t error_size)
{
    elf_layout_t elf;
    host_elf_symbols_t parsed;
    size_t capacity = 0;
    uint64_t table;

    if (file == NULL || result == NULL || file->data == NULL || file->size < 16)
        return invalid(error, error_size, "missing or truncated ELF header");
    memset(&elf, 0, sizeof(elf));
    elf.bytes = file->data;
    elf.size = file->size;
    if (memcmp(elf.bytes, "\177ELF", 4) != 0)
        return invalid(error, error_size, "not an ELF file");
    elf.elf64 = elf.bytes[4] == ELF64_CLASS;
    elf.order = elf.bytes[5];
    if ((elf.bytes[4] != ELF32_CLASS && elf.bytes[4] != ELF64_CLASS) ||
        (elf.order != ELF_LITTLE_ENDIAN && elf.order != ELF_BIG_ENDIAN) || elf.bytes[6] != 1)
        return invalid(error, error_size, "unsupported ELF class, byte order, or version");
    if (file->size < (elf.elf64 ? 64u : 52u))
        return invalid(error, error_size, "truncated ELF header");
    if (elf.elf64) {
        elf.sections_offset = read_uint(elf.bytes + 40, 8, elf.order);
        elf.section_stride = read_uint(elf.bytes + 58, 2, elf.order);
        elf.section_count = read_uint(elf.bytes + 60, 2, elf.order);
    } else {
        elf.sections_offset = read_uint(elf.bytes + 32, 4, elf.order);
        elf.section_stride = read_uint(elf.bytes + 46, 2, elf.order);
        elf.section_count = read_uint(elf.bytes + 48, 2, elf.order);
    }
    if (elf.section_count == 0 || elf.section_stride < (elf.elf64 ? 64u : 40u) ||
        elf.section_count > UINT64_MAX / elf.section_stride ||
        !in_range(elf.sections_offset, elf.section_count * elf.section_stride, file->size))
        return invalid(error, error_size, "missing or invalid ELF section table");

    memset(&parsed, 0, sizeof(parsed));
    for (table = 0; table < elf.section_count; ++table) {
        uint64_t offset, size, entry, strings, strings_offset, strings_size, i;

        if (section_field(&elf, table, 0) != ELF_SECTION_SYMTAB)
            continue;
        offset = section_field(&elf, table, 2);
        size = section_field(&elf, table, 3);
        entry = section_field(&elf, table, 5);
        strings = section_field(&elf, table, 4);
        if (entry < (elf.elf64 ? 24u : 16u) || !in_range(offset, size, file->size) ||
            strings >= elf.section_count) {
            host_elf_symbols_free(&parsed);
            return invalid(error, error_size, "invalid ELF symbol table");
        }
        strings_offset = section_field(&elf, strings, 2);
        strings_size = section_field(&elf, strings, 3);
        if (!in_range(strings_offset, strings_size, file->size) || strings_size == 0 ||
            elf.bytes[strings_offset + strings_size - 1] != '\0') {
            host_elf_symbols_free(&parsed);
            return invalid(error, error_size, "invalid ELF string table");
        }
        for (i = 0; i + entry <= size; i += entry) {
            const uint8_t *symbol = elf.bytes + (size_t)(offset + i);
            uint64_t name, value, symbol_size, section;
            unsigned int type;
            const char *text;

            name = read_uint(symbol, 4, elf.order);
            if (elf.elf64) {
                type = symbol[4] & 0xf;
                section = read_uint(symbol + 6, 2, elf.order);
                value = read_uint(symbol + 8, 8, elf.order);
                symbol_size = read_uint(symbol + 16, 8, elf.order);
            } else {
                value = read_uint(symbol + 4, 4, elf.order);
                symbol_size = read_uint(symbol + 8, 4, elf.order);
                type = symbol[12] & 0xf;
                section = read_uint(symbol + 14, 2, elf.order);
            }
            if ((type != ELF_SYMBOL_FUNC && type != ELF_SYMBOL_NOTYPE) || name == 0 ||
                name >= strings_size || section == 0 ||
                section >= ELF_SECTION_INDEX_RESERVED || section >= elf.section_count ||
                !(section_field(&elf, section, 1) & ELF_SECTION_EXEC))
                continue;
            text = (const char *)elf.bytes + (size_t)(strings_offset + name);
            if (text[0] == '\0' || text[0] == '.' || text[0] == '$')
                continue;
            if (parsed.count == capacity) {
                size_t grown = capacity ? capacity * 2 : 1024;
                host_elf_symbol_t *items = (host_elf_symbol_t *)realloc(parsed.items,
                    grown * sizeof(*items));
                if (items == NULL) {
                    host_elf_symbols_free(&parsed);
                    return invalid(error, error_size, "out of memory");
                }
                parsed.items = items;
                capacity = grown;
            }
            parsed.items[parsed.count].value = value;
            parsed.items[parsed.count].size = symbol_size;
            parsed.items[parsed.count].name = text;
            parsed.items[parsed.count].is_function = type == ELF_SYMBOL_FUNC;
            parsed.count++;
        }
    }
    if (parsed.count != 0)
        qsort(parsed.items, parsed.count, sizeof(*parsed.items), compare_symbols);
    *result = parsed;
    if (error_size != 0)
        error[0] = '\0';
    return 1;
}

void host_elf_symbols_free(host_elf_symbols_t *symbols)
{
    if (symbols == NULL)
        return;
    free(symbols->items);
    symbols->items = NULL;
    symbols->count = 0;
}
