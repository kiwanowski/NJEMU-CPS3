#ifndef NJEMU_HOST_ELF_SYMBOLS_H
#define NJEMU_HOST_ELF_SYMBOLS_H

#include "file.h"

#include <stddef.h>
#include <stdint.h>

typedef struct host_elf_symbol {
    uint64_t value;
    uint64_t size;
    const char *name;       /* points into the ELF's string table */
    int is_function;        /* STT_FUNC; otherwise an untyped label */
} host_elf_symbol_t;

typedef struct host_elf_symbols {
    host_elf_symbol_t *items;
    size_t count;
} host_elf_symbols_t;

/* The named symbols defined in executable sections (functions and untyped
   labels), sorted by address, functions first at an address, then by
   name. The names point into file, which must outlive the result. */
int host_elf_symbols_parse(const host_buffer_t *file, host_elf_symbols_t *result,
    char *error, size_t error_size);
void host_elf_symbols_free(host_elf_symbols_t *symbols);

#endif
