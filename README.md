# NJEMU CPS3

A Capcom CPS-3 arcade emulator for the Sony PSP.

NJEMU CPS3 is a fork of [NJEMU](https://github.com/fjtrujy/NJEMU) that keeps
only the PSP front end and adds a CPS-3 core:

- the machine (memory map, decryption, DMA, video, sound) is ported from
  FinalBurn Neo's CPS-3 driver;
- the Hitachi SH-2 CPU runs on PicoDrive's interpreter and dynamic
  recompiler, with a MIPS (Allegrex) back end for the PSP.

The CPS1, CPS2, Neo Geo and Neo Geo CD cores, the PS2, PS Vita and desktop
back ends, the ROM converter and the website of upstream NJEMU are not part
of this fork.

### Requirements

- A PSP with 64 MB of memory: PSP-2000, PSP-3000, PSP Go or PSP Street
  (E1000). The PSP-1000's 32 MB is not enough.
- Custom firmware: ARK (tested) or PRO. Through their kernel bridge
  (kubridge) NJEMU CPS3 takes the Media Engine, the PSP's second CPU,
  from the firmware while a game runs and gives it back afterwards; it
  draws about half of each frame and shares the largest graphics
  transfers.

## Installing

1. Build or download the `CPS3` folder (see [Building](#building)) and copy it
   to `ms0:/PSP/GAME/CPS3` on the memory stick.
2. Put the ROM zips in `roms/`. Use FBNeo or MAME sets; files are matched by
   CRC, so merged sets whose SIMM images sit in sub-folders work, and clone
   sets fall back to their parent zip.
3. Raise the game CPU clock in your custom firmware (333 MHz, or ARK's
   overclock, which the tests above used). NJEMU CPS3 never changes the
   clock itself; at the default 222 MHz the games run well below full
   speed.
4. Start NJEMU CPS3 from the XMB and pick a game.

The PSP cannot hold a game's whole graphics flash (up to 64 MB). The first
time a game starts, NJEMU CPS3 writes an uncompressed copy to
`cache/<set>.c3f` (36-64 MB, which takes a while) and then pages it in 64 KB
blocks, keeping the sound samples resident. Leave enough free space on the
memory stick.

### Controls

| PSP | CPS-3 |
|---|---|
| Square | Light Punch |
| Triangle | Medium Punch |
| R | Heavy Punch |
| Cross | Light Kick |
| Circle | Medium Kick |
| L | Heavy Kick |
| Select | Coin |
| Start | Start |
| L + R + Start | Service switch (opens the game's test menu) |

L + R + Select returns to the file browser and Start + Select opens the
emulator menu.

## Building

PSP (needs [pspdev](https://github.com/pspdev/pspdev), which provides the
toolchain, PSPSDK and miniz):

```bash
cmake -S . -B build_psp -DCMAKE_TOOLCHAIN_FILE=$PSPDEV/psp/share/pspdev.cmake
cmake --build build_psp -j8
cmake --install build_psp
```

The memory-stick folder is written to `build_psp/install`. `-DGUI=OFF` builds a
version without menus that starts the game named in `game_name.ini`.

## Source layout

```text
src/
├── cps3/      CPS-3 machine, renderer, sound and the PSP front-end glue (cps3drv.c)
├── cpu/sh2/   PicoDrive SH-2 interpreter and recompiler
├── common/    NJEMU front end: menus, file browser, configuration, drivers
├── psp/       PSP back end (video, audio, input, threads, JIT memory)
└── emumain.c  start-up and the main loop
tests/         cps3_headless runner, regression script, unit tests
tools/host/    build-time tool (game metadata, profiler symbols, frame comparison)
metadata/      cps3.tsv: game titles shown in the browser
```

## Credits and licenses

- NJEMU: NJ's original PSP emulator, phoe-nix's NJEMU and fjtrujy's
  multi-platform NJEMU. GNU GPL v3, see [Licence.txt](Licence.txt).
- CPS-3 driver: FinalBurn Neo (OopsWare, MetalliC and others), based on the
  MAME driver by David Haywood, Andreas Naive, Tomasz Slanina, ElSemi and
  Philip Bennett. FinalBurn Neo license: non-commercial use.
- SH-2 recompiler: PicoDrive (notaz, irixxxx), MAME license. The SH-2
  interpreter core is by Juergen Buchmueller (see `src/cpu/sh2/mame/sh2.c`).

Each component keeps its own license; see the file headers.

NJEMU CPS3 does not include ROMs or BIOS files.
