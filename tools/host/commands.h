#ifndef NJEMU_HOST_COMMANDS_H
#define NJEMU_HOST_COMMANDS_H

int command_compare_frames(int argc, char **argv);
int command_elf_footprint(int argc, char **argv);
int command_elf_symbols(int argc, char **argv);
int command_game_metadata(int argc, char **argv);

#endif
