# NJEMU CPS3

Capcom CPS-3 arcade emulator for the PSP.

The CPS-3 core is ported from FinalBurn Neo; the SH-2 CPU uses PicoDrive's
interpreter and dynamic recompiler.

Source code and documentation: https://github.com/kiwanowski/NJEMU-CPS3

## Requirements

- A PSP with 64 MB of memory: PSP-2000, PSP-3000, PSP Go or PSP Street
  (E1000). The PSP-1000 does not have enough.
- Custom firmware: ARK (tested) or PRO. Through their kernel bridge
  NJEMU CPS3 borrows the Media Engine (the PSP's second CPU) while a game
  runs, to draw about half of each frame.

## Folder contents

```
CPS3/
├── EBOOT.PBP               # Emulator
├── roms/                   # Put your ROM zips here (e.g. sfiii3.zip)
├── cache/                  # Graphics flash copies (<set>.c3f), written on first launch,
│                           # and the code each game ran (<set>.drc; <set>.seed.drc ships)
├── nvram/                  # EEPROM saves
├── config/                 # Settings of each game
├── njemu.ini               # Settings of the program, written on first launch
├── game_metadata.cps3      # Game titles for the file browser
├── gamelist_cps3.txt       # Supported sets
└── game_name.ini           # Game to start in builds without menus
```

## CPU clock

NJEMU CPS3 does not change the CPU clock. Raise the game clock in your
custom firmware: 333 MHz, or ARK's overclock.

## ROMs

Use FinalBurn Neo or MAME ROM sets. Clone sets also look in their parent
zip (for example `sfiii3n.zip` falls back to `sfiii3.zip`). Files are
matched by CRC, so merged sets whose SIMM images live in sub-folders work.

The first launch of a game writes `cache/<set>.c3f` (36-64 MB) because the
PSP cannot hold the whole graphics flash; this takes a while. Later launches
reuse it. Leave enough free space on the Memory Stick. If a game shows wrong
graphics, delete its file there (a clone uses its parent's): it is then
written again.

## Controls

| Pad      | CPS-3            |
|----------|------------------|
| Square   | Light Punch      |
| Triangle | Medium Punch     |
| R        | Heavy Punch      |
| Cross    | Light Kick       |
| Circle   | Medium Kick      |
| L        | Heavy Kick       |
| Select   | Coin             |
| Start    | Start            |
| L+R+Start | Service switch (test menu) |

L + R + Select returns to the browser; Start + Select opens the emulator
menu.
