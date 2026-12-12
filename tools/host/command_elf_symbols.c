#include "commands.h"

#include "elf_symbols.h"
#include "file.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* The first C string literal in a file (the build ID in generated/build_id.c),
   without its quotes; backslash escapes are kept as written. */
static int first_string_literal(const char *path, char *output, size_t output_size)
{
    host_buffer_t text;
    size_t i, n = 0;
    int inside = 0, ok = 0;

    host_buffer_init(&text);
    if (!host_read_file(path, &text))
        return 0;
    for (i = 0; i < text.size && n + 1 < output_size; ++i) {
        char c = (char)text.data[i];
        if (!inside) {
            /* skip comments, which may quote the source */
            if (c == '/' && i + 1 < text.size && text.data[i + 1] == '*') {
                const char *end = NULL;
                size_t j;
                for (j = i + 2; j + 1 < text.size; ++j) {
                    if (text.data[j] == '*' && text.data[j + 1] == '/') {
                        end = (const char *)text.data + j;
                        break;
                    }
                }
                if (end == NULL)
                    break;
                i = (size_t)(end - (const char *)text.data) + 1;
            } else if (c == '"') {
                inside = 1;
            }
            continue;
        }
        if (c == '\\' && i + 1 < text.size) {
            output[n++] = c;
            if (n + 1 < output_size)
                output[n++] = (char)text.data[++i];
            continue;
        }
        if (c == '"') {
            ok = 1;
            break;
        }
        output[n++] = c;
    }
    output[n] = '\0';
    host_buffer_free(&text);
    return ok;
}

int command_elf_symbols(int argc, char **argv)
{
    const char *elf_path = NULL;
    const char *output_path = NULL;
    const char *base_name = "_ftext";
    const char *title_path = NULL;
    char title[512];
    char error[128];
    host_buffer_t elf;
    host_buffer_t output;
    host_elf_symbols_t symbols;
    uint64_t base = 0, last = UINT64_MAX;
    size_t i, written = 0;
    int found = 0, ok;

    for (i = 1; i < (size_t)argc; ++i) {
        if (strcmp(argv[i], "--base") == 0 && i + 1 < (size_t)argc)
            base_name = argv[++i];
        else if (strcmp(argv[i], "--build-id-from") == 0 && i + 1 < (size_t)argc)
            title_path = argv[++i];
        else if (argv[i][0] == '-' || (elf_path != NULL && output_path != NULL))
            break;
        else if (elf_path == NULL)
            elf_path = argv[i];
        else
            output_path = argv[i];
    }
    if (i != (size_t)argc || elf_path == NULL || output_path == NULL) {
        fprintf(stderr, "usage: njemu-tool elf-symbols PROGRAM.elf OUTPUT.txt "
            "[--base SYMBOL] [--build-id-from FILE.c]\n");
        return 2;
    }
    title[0] = '\0';
    if (title_path != NULL && !first_string_literal(title_path, title, sizeof(title))) {
        fprintf(stderr, "elf-symbols: no string literal in %s\n", title_path);
        return 1;
    }

    host_buffer_init(&elf);
    if (!host_read_file(elf_path, &elf)) {
        fprintf(stderr, "elf-symbols: cannot read %s\n", elf_path);
        return 1;
    }
    if (!host_elf_symbols_parse(&elf, &symbols, error, sizeof(error))) {
        fprintf(stderr, "elf-symbols: %s: %s\n", elf_path, error);
        host_buffer_free(&elf);
        return 1;
    }
    for (i = 0; i < symbols.count; ++i) {
        if (strcmp(symbols.items[i].name, base_name) == 0) {
            base = symbols.items[i].value;
            found = 1;
            break;
        }
    }
    if (!found) {
        fprintf(stderr, "elf-symbols: %s: no symbol %s\n", elf_path, base_name);
        host_elf_symbols_free(&symbols);
        host_buffer_free(&elf);
        return 1;
    }

    /* "offset size name", offsets in hex from the base symbol; one name an
       address */
    host_buffer_init(&output);
    ok = host_buffer_append_string(&output, "# njemu symbols 1\n") &&
        host_buffer_append_format(&output, "# build %s\n", title) &&
        host_buffer_append_format(&output, "# base %s\n", base_name);
    for (i = 0; ok && i < symbols.count; ++i) {
        const host_elf_symbol_t *symbol = &symbols.items[i];
        if (symbol->value < base || symbol->value == last)
            continue;
        last = symbol->value;
        ok = host_buffer_append_format(&output, "%08" PRIx64 " %" PRIx64 " %s\n",
            symbol->value - base, symbol->size, symbol->name);
        written++;
    }
    if (ok)
        ok = host_make_parent_directories(output_path) &&
            host_write_file_if_different(output_path, output.data, output.size);
    if (!ok)
        fprintf(stderr, "elf-symbols: cannot write %s\n", output_path);
    else
        printf("elf-symbols: %u symbols from %s written to %s\n", (unsigned)written,
            elf_path, output_path);
    host_buffer_free(&output);
    host_elf_symbols_free(&symbols);
    host_buffer_free(&elf);
    return ok ? 0 : 1;
}
