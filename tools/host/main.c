#include "commands.h"

#include <stdio.h>
#include <string.h>

typedef int (*command_fn_t)(int argc, char **argv);

typedef struct command_entry {
    const char *name;
    command_fn_t function;
    const char *summary;
} command_entry_t;

static const command_entry_t commands[] = {
    {"elf-footprint", command_elf_footprint, "measure and compare ELF allocated sections"},
    {"elf-symbols", command_elf_symbols, "list an ELF's code symbols for the PSP profiler"},
    {"game-metadata", command_game_metadata, "validate/build runtime game metadata"},
    {"compare-frames", command_compare_frames, "compare Desktop PPM frame dumps"},
};

static void print_usage(const char *program)
{
    size_t i;

    fprintf(stderr, "usage: %s <command> [options]\n\ncommands:\n", program);
    for (i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i)
        fprintf(stderr, "  %-20s %s\n", commands[i].name, commands[i].summary);
}

int main(int argc, char **argv)
{
    size_t i;

    if (argc < 2) {
        print_usage(argv[0]);
        return 2;
    }
    for (i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        if (strcmp(argv[1], commands[i].name) == 0)
            return commands[i].function(argc - 1, argv + 1);
    }
    fprintf(stderr, "%s: unknown command %s\n", argv[0], argv[1]);
    print_usage(argv[0]);
    return 2;
}
