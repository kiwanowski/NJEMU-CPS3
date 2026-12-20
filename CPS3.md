# CPS-3 core notes

How the CPS-3 core is put together and what was changed for the PSP.

## Layout

| File | Contents |
|---|---|
| `src/cps3/cps3.c` | Memory map, program decryption, DMA, EEPROM, idle hook, frame loop |
| `src/cps3/cps3_video.c` | Sprite list / tilemap renderer into a palette-index buffer, screen zoom, text layer |
| `src/cps3/cps3_sound.c` | 16-channel PCM sound chip |
| `src/cps3/cps3_sh2soc.c` | SH-2 on-chip peripherals (timers, DMA, interrupts) |
| `src/cps3/cps3_flash.c` | Paging of the graphics/sound flash from `cache/<set>.c3f` |
| `src/cps3/cps3_games.c` | The 63 sets of FBNeo's `d_cps3.cpp`: ROMs, keys, speed-up addresses |
| `src/cps3/cps3drv.c` | Front-end glue: ROM loading, video/audio/input, diagnostics |
| `src/cpu/sh2/` | PicoDrive SH-2 interpreter (`mame/`) and recompiler (`compiler.c`, `drc/emit_*.c`) |
| `src/cpu/sh2/sh2_host.h` | The shim between PicoDrive's SH-2 and the CPS-3 memory map |

`cps3.h` is the platform-neutral interface; `tests/cps3_headless.c` uses it
without any of the front end.

## Design decisions

**BE16 memory layout.** Memory the SH-2 sees directly (BIOS, program flash,
work RAM, sprite RAM, character RAM, text RAM, palette) is stored in
PicoDrive's layout: host-endian 16-bit words in big-endian word order. On a
little-endian host a byte lives at `a ^ 1` and a 32-bit value is the two
halves swapped. The recompiler then runs game code without per-access byte
swaps. Read core memory with `be16_rd32()` / `be16_rd8()`. The
graphics/sound flash keeps FBNeo's byte layout.

**Fast boot.** Like FBNeo, the machine starts directly in the game code.

**Program flash size.** The program flash has a 16 MB address space, two
8 MB SIMMs; sfiii and Red Earth / Warzard have one. Their `cps3.prg` holds
8 MB (`cps3.prg_size`), not FBNeo's 16 MB with an empty upper half, which
on the PSP leaves 8 MB more for the flash pool. The empty half reads as
that image does: a zero word stored, so decrypted it is the crypt mask of
its address. One entry of the SH-2 memory map covers 8 MB
(`SH2_READ_SHIFT` 23; it was 32 MB), so the half the set has stays
directly mapped for the recompiler while reads of the empty half go
through the handlers, which compute the value (`prg_word()`). Should code
run there or a write land there (the flash in its normal mode), it is made
real (`prg_upper_real()`: 8 MB filled with those values, then mapped).
Neither game touches it in the regression runs, boot included, and reads
of it, computed or made real, match the old image word for word.

**sfiii2-style sets** (`is_special`): code fetches see the decrypted
program, data reads see the stored (encrypted) bytes. Instead of a second
16 MB copy, `prg_split` recomputes the stored value as
`decrypted ^ cps3_crypt_mask(address)`. The interpreter fetches opcodes
through `sh2_host_fetch16()`; the recompiler reads literal pools through the
memory handlers when `sh2_host_split_code_data` is set. sfiii2's flash has
two erased stretches (pages 88-126 and 219-254 of 64 KB, 4.7 MB), and as
its data reads go through the handlers anyway, `prg_pack()` keeps only the
pages that hold something, packed in address order in `cps3.prg`, with
`prg_page[]` pointing at each (`NULL` for an erased page left out, which
reads as stored 0xffffffff): it holds 11.4 MB, and on the PSP the 4.6 MB
go to the flash pool (175 pages there became about 250). The first erased
page after each run of pages that hold data is kept too, since the
recompiler reads a block's code through one base pointer
(`sh2_host_get_mem_ptr()`) and may read past the code it translates;
should code run in an erased page left out, or a write land there, the
page is made real (`prg_page_real()`: a block with the page and a copy
of the next one). None is in the regression runs, either core.

**Idle hook.** The games wait for the next frame in a task-scheduler loop
that PicoDrive's loop detection cannot see, so without help the recompiler
would run the full 419,466 cycles of every frame. FBNeo's speed-up check
(a work-RAM load at a known PC) is applied through a translator hook:
`sh2_host_hook_pc` marks the load and `sh2_host_pc_hook()` ends the time
slice. FBNeo compares the SH-2 PC register, which inside a delay slot is
the branch target; Red Earth's load sits in a delay slot, so
`find_idle_hook()` hooks the branch in that case. R0, R3, R15 (SP) and SR are
statically mapped host registers in the recompiler, so the hook receives
the load's base register as an argument instead of reading `sh2->r[]`.
`CPS3_NO_SPEEDHACK=1` disables it.

**Work-RAM fast paths** (`SH2_HOST_RAM_FASTPATH`). The game code is
unoptimized compiled C that keeps locals on the stack: a 3rd Strike fight
frame does about 14,000 work-RAM reads and 8,500 writes. The recompiler's
read/write helpers handle work RAM first (writes still check the
self-modifying-code flags), and stack-pointer-based reads are emitted
inline. Inlining every read gave no extra speed and grew the PSP code from
2.2 to 2.9 MB of its 3.8 MB cache.

**Allegrex instructions.** psp-gcc leaves `__mips_isa_rev` undefined for
`-march=allegrex`; `emit_mips.c` sets it to 2 so the emitter uses ROTR, EXT,
INS, SEB and SEH.

**Flash paging.** When the memory budget cannot hold the graphics/sound
flash, the front end writes `cache/<set>.c3f` (uncompressed) on first
launch, pins the sound samples (the first few MB) and pages the rest in
64 KB blocks through an LRU pool. Character DMA reads its source through a
page window and copies the 256-byte compression table first. The games
issue many small DMAs (about 1 KB each; a fight runs 4-6 a frame), about
30% of their output literal bytes and 70% RLE runs, most of 2-9 bytes,
and 40% of the source bytes dictionary pairs. So the decoder
(`do_char_dma()`) keeps the last table read while the list's table
address stays the same (the graphics flash is never written) and notes,
for each dictionary pair of two literals, the BE16 word they make at an
even offset (one halfword store). Both processors use `dma_fast()` in the
interior of a transfer. Each source byte produces at least one output byte,
so limiting the next output span by the input window also keeps the reads
inside the current flash page. This leaves one bound check per token.

The single-literal case falls through in the fast loop. At an odd BE16
offset on a little-endian host, the two bytes of a literal pair go to
offsets -1 and +2 relative to the output pointer. Runs use only the low
six bits of the preceding literal. The loop can therefore keep the
packed pair and extract the last byte when returning to its caller.

After an odd leading byte, the fast loop writes two aligned halfwords
unconditionally. Longer runs continue eight bytes at a time. On PSP
GCC 15 the loop uses `novector` to
avoid generating another loop with runtime alignment and length checks.
The fast loop starts a token only with more than 135 bytes left in this
processor's part of the transfer. Two 64-byte runs plus seven bytes of
padding fit. Later tokens replace the padding. The checked tail uses exact
stores and retains FBNeo's stop rules for a dictionary pair, a split
between processors and the end of character RAM.

The 8bpp decoder used in New Generation has different run rules. Two
equal literals make the following byte a count, with 0xff meaning zero.
Both bytes of a dictionary pair are processed before testing the output
length. When neither byte is a count and the destination is even, the
pair goes to character RAM in a single halfword store. Runs use the
exact fill routine, splitting at the 8 MiB boundary when necessary.

At scene changes the games repeat large DMAs (whole sets of stage and
character graphics, up to a megabyte in a frame) into character RAM that
still holds their output. `cps3_cram_invalidate()`, which every writer of
character RAM calls, stamps each 256-byte tile with a clock that every
write advances; a DMA of 16 KB or more that repeats one of the last ones
(source, destination, length and dictionary address) with no tile of its
output written since (`cps3_cram_newest()`) is left in place: its
interrupt and statistics are as before, the decoder's last literal byte
is set from the earlier one, and the row classes stay valid. A check
build decoded every DMA it skipped and compared: identical in all five
games' regression runs (sfiii3 skips 3.3 MB in 4 DMAs of the fight script,
5.6 MB of the attract mode; Red Earth uses the uncompressed DMA and skips
none). The log counts the bytes left in place ("already in place").

The pool takes the most 64 KB pages it can allocate (found by halving the
range; it used to shrink by an eighth at a time, which could leave up to
an eighth unused) after the core's fixed allocations, while the front end
holds 4 MB back for loading the game (`CPS3_MEMORY_SLACK_BYTES`: a 2 MB
ROM buffer, the ZIP reader). Once the game is loaded `cps3_flash_grow()`
adds pages from what is free, the largest free blocks first (up to four;
sfiii2's packed program leaves a block of its own), keeping 1.25 MB for
the front end
(`CPS3_KEEP_FREE_BYTES`: a screenshot takes about 0.6 MB, the menu's copy
of the screen 0.3 MB); debug runs log both. Memory probes write to the
blocks they try: GCC drops a `malloc()` whose block is only freed and
takes it to have succeeded, which once made the search find more than
there was. On a PSP-2000 the pool got about 8.5 MB, on a PSP-3000 with ARK
8 MB before these changes (9.2 MB for sfiii2/sfiii3 and 17 MB for sfiii
with the search and sfiii's 8 MB program flash, 3.5 MB of the reserve
still free once loaded; PPSSPP: 14-23 MB). The
sound samples of 3rd Strike take the first 7.5 MB of the flash. Pages the
sound chip reads are locked in the pool while it plays them (the mixer
thread reads them unguarded); they used to stay locked for good, which on
a PSP-3000 took 2.4-4 MB of the pools in 1.2-2.4 minutes of play, still
growing (debug runs log the share every 10 s, "held for the sound
chip"), so a long session could leave little of the pool for character
DMA. Now a voice keyed on (`cps3_sound_write16()`, the emulation thread)
has the first 8 pages of its sample locked at once if they are in memory,
read if not (`cps3_flash_sound_keep()`), so that its first mix finds them
instead of playing silence until the next frame; the mixer asks for the
next page as it starts one. Once the sound chip holds more than a quarter
of the pool, the pages no voice has read for 10 s (`cps3_sound_uses()`:
the keyed-on voices' sample and loop ranges, those played to the end left
out) go back to it, the longest unheard first (`sound_let_go()`), and
only between two mixes: `cps3_sound_render()` raises a counter as it
starts and ends, and as the emulation thread runs above the sound thread,
the mixer cannot start one while pages are let go and asks for them again
on its next. Against unpaged sound, the paged attract modes' samples that
differ went from 0.96% to 0.80% (sfiii, 19 MB pool), 1.13% to 0.98%
(sfiii2, 16 MB) and 1.07% to 0.89% (sfiii3, 11 MB), and 1.64% to 1.26% in
the sfiii3 fight; letting go of every page unheard for 10 s whatever the
share reloaded pages the next sounds needed and was worse in sfiii2
(1.29%).

Most of the waits are reads the pool could not have avoided: replaying
page traces of the regression runs (each list's entries, every page the
decoder enters with its output position, sound pins) against the pool
with one 4.5 ms read at a time and 40 us per KB decoded, reading each
list's pages in list order as soon as it starts (even with each entry's
exact source end known) waited as long as the read-ahead below, as the
reads are the bottleneck, though it halved the worst second. Unlocking
sound pages no voice plays would save up to a quarter where the pool is
short (sfiii2's attract mode at 175 pages), and a pool of 250 pages
saves about 40% there. With exact byte ranges in the traces, 32 KB pages
(the same memory, background reads of up to 64 KB at a time) waited
6-19% less than 64 KB ones if a read costs 0.7 ms plus the transfer (a
64 KB read takes 4 ms on a PSP-3000), 16 KB pages about as much and
more if a read costs more; the Memory Stick's cluster size made no
difference (a 64 KB read takes 4 ms with 32 or 64 KB clusters).

**Background page loading.** Most page reads are first touches during scene
loads, and character data is mostly read in increasing order. After a page
the emulation had to wait for, `cps3_flash.c` reads the next three pages in
the background, and the first use of such a page queues the one after
them; the sound chip's pages are loaded the same way, ahead of those, so
the main loop no longer stops for them at the start of a frame. One read
runs at a time into a spare 64 KB buffer; the emulation thread collects it
at the start of a frame or when it next needs a page, and swaps the buffer
with the evicted slot's, so nothing it is reading is replaced under it. A
page still being read is waited for rather than read twice. The front end
supplies the reads (`cps3_config_t::user_read_start` / `user_read_finish`)
through `cache_storage_driver_t::readAtAsync` / `finishAsync`; on the PSP
that is a second handle on the cache file and the kernel's
`sceIoReadAsync`, whose worker runs one priority above the emulation
thread. If a background read fails, paging falls back to blocking reads.
On the host, 3rd Strike with an 8 MB pool: blocking reads 130 -> 43 in the
scripted fight and 292 -> 129 in 12,000 attract frames, for about 60% more
reading in total.

**Learning the graphics read order.** During a paged session with background
I/O, the emulation thread records the first use of up to 256 distinct
graphics pages. On normal game exit it saves the order in
`cache/<set>.pages`, keeping unused hints from the previous session at the
end if there is space. The file contains one decimal 64 KB page number per
line. A fresh installation can supply `cache/<set>.seed.pages` for the
first run. The two files are independent of the SH-2 block lists.

The background reader takes at most one hint per frame after sound and
sequential requests. It starts with a prefix of up to two thirds of the
pool's slot count. As the game uses these pages, it can read further
down the list. Beyond that prefix it allows up to 32 unused hints or a
fifth of the pool, whichever is smaller. Repeated hits on the same page
do not advance the window. Planned reads stop when eight slots remain
free and never evict a resident page. Demand reads evict unused hints
first. A new scene can still need blocking reads, especially with a
different set of characters. Without background I/O the lists have no
effect.

On the host, use `CPS3_FLASH_RECORD=path` with `cps3_headless -P 0:16`
to record a run, and `CPS3_FLASH_PLAN=path` to replay the hints.
The host simulates background reads completing on the second poll.
Compare page counts, waits and frame hashes. Measure time on the PSP.

**Renderer caches.** Tilemaps are drawn per tile block; a 2-bit row class
per character-RAM tile row (blank / opaque / mixed) skips or simplifies
pixel work and is invalidated by every character DMA (with a 0x400 margin)
and by direct character-RAM writes; the text layer keeps a blank-tile cache.

**Memory traffic on the PSP.** The real PSP (16 KB 2-way data cache, slow
RAM) is limited by memory traffic, which PPSSPP does not model.

**Strip rendering.** For 1:1 screens `cps3_render()` records the sprite
list once and sorts the commands into strips of four lines. Each strip
replays its commands in list order. Use `cps3_set_strip_rows()` or
`CPS3_STRIP_ROWS` to select 2, 4 or 8 lines.

In A and S, a strip with no blending draws directly into the 16-bit
framebuffer. `draw_direct()` fills it with the current colour of palette
entry zero. A nonzero pen replaces the colour underneath. Tilemap columns
at either edge are clipped because the framebuffer has no margins.
The converted palette starts on a 512-byte boundary so `rgb_pen()` can
combine a palette's halfword address with an eight-bit pen using OR.
This preserves overlapping bits in six-bit palettes.

Blending combines bits of the underlying palette index, so
`bucket_commands()` marks every strip touched by a blending command for
indexed drawing. Screen zoom and variant M also use indexes. The indexed
path clears the strip before drawing and drops it after the palette
lookup (`strip_clear()`, `resolve_strip()`). On PSP these use `cache 24`
and `cache 25` to avoid reading and writing the temporary lines in RAM. With
8-line strips (13-17 KB of index lines) that barely helped: on a PSP-3000
the strip filled the 16 KB data cache, the tile data drawn into it pushed
most lines out anyway, and 9-15k lines a frame were still written back,
against 2.7k for the frame itself. Hence 4 lines (6.5-8.3 KB): a PSP-3000
run that turned the height through 4, 8 and 2 lines showed 4 lines writing
back about 37% fewer lines than 8 and spending 16-18% of drawing on memory
stalls instead of 21-24%, with draw time equal or lower; sprites cost a
little more (each is set up once a strip), and 2 lines cost far more. The
timing log names the height. Every pixel gets the same draws in the same
order at any height, so the output is identical.
The text layer of a 1:1 frame is drawn in the strips too: `text_record()`
lists the cells `draw_ss_layer()` would draw (in its order, rowscroll
redraws included, with the blank-tile cache worked out on the main CPU),
and each strip draws its 8-line row's cells last in the same format as
the rest of that strip.
Before, a screen full of text (1,344 cells; menus, fades, win quotes)
cost the main CPU 1.5-2 ms a frame on a PSP-3000, mostly rereading the
frame's lines from RAM. Zoomed frames (whose text is not zoomed), the
full-screen path and frames of over 2,048 cells still draw the text over
the frame; the log counts those frames.
`cps3_set_resolve_variant()` (`CPS3_RESOLVE`) picks who draws and resolves
the strips: A (0) the main CPU alone, as above; with a second processor
(see **Media Engine** below), M (1) the main CPU draws and the second
processor resolves each strip while the main CPU draws the next ones, or
S (2) each draws and resolves strips of its own. A is the default, S when
a second processor is in use. Debug runs with one can turn through
variants every 600 frames (`debug_variants` in `cps3drv.c`; S alone now)
and name the variant in each timing line, for S with the second
processor's average share of the strips. A PSP-3000
also tried zeroing the indexes in the resolve with the lines kept in the
cache (tilemaps 15-45 ms/s slower: the dirty zero lines went out to RAM
and were read back when drawn over) and reading the colour table's next
row ahead with `cache 30` (resolve slower); neither beat A.

**Media Engine.** The PSP's second CPU draws strips (`cps3_worker_t`,
`cps3_set_worker()`; `src/psp/psp_me.c`, takes it from the firmware: the
firmware's ME code saves its memory and halts as before a sleep, ours
starts at the reset vector, and it is given back when the game ends, on
HOME and before a sleep). It is on by default; an optional
`media_engine.txt` next to `EBOOT.PBP` containing `off` leaves it alone
(the main CPU does everything), and one containing `thread` runs the same
jobs on a thread (below).

S, the default with the ME: posting `cps3_split_work()` writes the main
CPU's data cache back, so the ME (which empties its own data cache before
each job) reads the frame's state as the main CPU left it, through plain
pointers. The ME draws strips from the
bottom up and writes the finished framebuffer lines back to memory.
Both processors use the same drawing functions with separate
`draw_target_t` values. The two inclusions of `cps3_draw.inc` generate
the indexed and direct-colour versions. The main CPU draws from the top
as A does. Who takes the next strip is settled by three counters, each written by one
side and reached uncached by both (`split_claim()`, `cps3_split_work()`):
a side asks for a strip by writing its counter, syncs and reads the
other's; at least one of them sees the other's request, and when both do
the ME gives way. Nothing passes between them but the finished lines, and
the main CPU waits only for the ME's last strip. The two may classify the
same character-RAM tiles: each writes only correct classes, so a class
lost when a cache line written back by one replaces the other's is
computed again later; the main CPU waits for the ME's job to end before
emulating the next frame, whose character DMA may clear classes. The
frame's lines must not share cache lines between the two (64-byte aligned
rows a multiple of 64 bytes apart; otherwise the frame is drawn as A).

M: one job a frame (`psp_me_resolve.c`) walks the strips: strip k is
drawn into one of three buffers in turn; the main CPU writes its lines back
(`cache 27`) and sets an uncached `ready` counter; the ME drops its own
copies of the buffer, resolves the strip with `cps3_resolve_strip()` (no
calls, no globals: everything comes in `cps3_resolve_frame_t`), writes the
strip's frame lines back and sets `consumed`, after which the main CPU may
draw into that buffer again. Posting the job writes the main CPU's data
cache back (the colour table, the frame description); at the frame's end
the main CPU drops its old copies of the frame lines, over which a zoomed
frame's text layer is drawn. This job reaches main RAM through the kernel segment
(cached `0x80000000`, uncached `0xA0000000`). A wait of over 200 ms holds
the ME in reset and the main CPU resolves the rest (the strips not
consumed are still in their buffers), for the rest of the session; in S
the main CPU then draws every strip the ME had.

On a PSP-3000 at 454 MHz, M cut the main CPU's resolve from 160-213 to
77-93 ms a second in fights (draw 486-628 to 364-483 ms/s); what remains
is mostly writing each strip's index lines back for the ME. S needs no
such write-back: the ME took 28-29 of the 56 strips, and the main CPU's
draw fell to 238-297 ms/s (A 529-565, M 379-440), its writebacks halved.

Character DMA was also tried on the ME (a list decoded there while the
emulation went on, its source pages held in the pool, the main CPU
waiting at any access to the lines it wrote): in fights 32-43 lists a
second went there without waiting, but at scene changes, where the
spikes are, the pages were not resident and the main CPU decoded the
entries again after waiting, and the main CPU's own drawing and
emulation came out no faster. It was removed.

The scene-change bursts are now shared out instead (`split_plan()` in
`cps3.c`, through the worker's job hooks): they are lists of 2-8 large
compressed DMAs (280 KB to 1.4 MB each, 0.9-1.9 MB a list in the fight
scripts) to destinations that do not touch. A list of at least 64 KB to
decode, with at least 32 KB for the second processor (`SPLIT_MIN`), is
split into groups of entries whose ranges
(destination through length plus the last run, rounded out to cache lines) meet, and the
largest groups go to the side with less to decode; the second processor
decodes its groups straight into character RAM while the main CPU decodes
the rest, so the two never write the same cache line. The main CPU holds
the resident source pages of its entries (`cps3_flash_hold()`) and reads
the dictionaries; for any other page the job asks through the job's words
(`split_ask()`), and the main CPU answers when it holds no page of its own
(between entries, at its own page boundaries, while it waits:
`split_serve()`), handing the page over in a cache line the job has not
read. Each entry's lines and result go to memory before the job raises its
counter. After its own entries the main CPU takes the second processor's
in the list's order: waits for each, drops its own copies of the lines,
and does the list's bookkeeping (the in-place check, the row classes, the
DMA-skip note); doing that after its own entries only changes which tiles
the skip bookkeeping counts as written, which the skip's exactness makes
harmless. Should it refuse a page (too many held), the job stops between
two source bytes and leaves the rest to the main CPU, which goes on from
where it stopped (`char_dma_from()`). In mixed lists, the main CPU
keeps 8bpp entries and all entries sharing their output lines. The range
check reserves 256 extra bytes for an 8bpp pair (one literal and up to
255 repeats) and 64 for a normal run. The worker can decode independent
normal groups in parallel. Lists with other kinds of entries,
entries near the end of character RAM or over the list itself are not
split. On the host, `CPS3_TEST_RESOLVER=1` runs the job on a thread of its
own, started at the main CPU's first wait or, with `CPS3_TEST_JOB=early`,
when posted; `CPS3_TEST_REFUSE=1` refuses every page asked for, so that
entries are handed back. A check build that decoded each split list again
sequentially from the same starting character RAM found all 8 MB and the
decoder's last byte identical in all four games' regression runs (over
400 lists), unpaged and with 2-8 MB pools, with pages served and with
every page refused (57 entries handed back); with a 4 KB threshold it
found the same over more than 4,000 split lists of all five games'
attract and fight runs (6000 frames each), with the job started late and
early, unpaged and with 4 and 8 MB pools, pages refused.

Small lists (8-32 KB, eight or more entries, one in a frame now and then)
carry half or more of what the games decode, about 2-3 ms each on a
PSP-3000, and stay on the main CPU. Sharing them from 4 KB on raised the
second processor's part of all decoding from 17-21% to 30-32% on the
hardware (13-25% to 25-35% on the host), but the main CPU's time per
megabyte decoded in seconds of small lists stayed at 40-48 ms: what it
handed over cost it as much as decoding it, a fixed cost per list of a
few tenths of a millisecond against a few kilobytes saved. In the sfiii3 fight script
the second processor decodes 1.7 MB (1.5 MB with a 2 MB pool) of the
bursts' 3.7 MB not already in place. The debug log names the second
processor's share and how long the main CPU waited for it ("N KB decoded
(M KB by the second processor, waited for W ms)").

On a PSP-3000 that left the second processor about 10% of all decoding
(3466 KB in 85 ms instead of 114 at best): many of the large lists are
one entry (430-910 KB), and others have one entry much larger than the
rest. When the second processor has less than a third of the output,
the largest eligible entry that is the last (in the list's order) of a group
the main CPU has is decoded by both, its group's other entries staying
with the main CPU; they must end before the second processor's part
(which starts later if need be), and as they come earlier in the list the
shared entry's bookkeeping after the list keeps the list's order. An
entry whose length (the bound on its source) runs past the end of the
flash is shared too: the second processor stops where the flash ends and
the main CPU, which reads zeros there, goes on, as after a refused page.
That gave the second processor sfiii's 908 KB stage entries and lists
whose large last entry meets a smaller one (sfiii attract 6.5 -> 8.0 MB,
fight 3.0 -> 3.8 MB, sfiii3 attract 10.4 -> 10.8 MB). The main CPU decodes its start up to the first boundary between
two source bytes where the output has reached s bytes (`char_dma_part()`:
a pair's second byte is always decoded with its first), at the entry's
place in the list; the second processor reads the start's source without
output (`split_skim()`) and decodes the rest. The scan sums four source
bytes at a time when the first three cannot reach the split point, then
finishes one at a time. It finds the last literal by looking back from
the end of each scanned window. A window made entirely of runs retains
the preceding literal. This keeps both decoders at the same boundary.

The split estimates scanning at a quarter of the cost of decoding.
For shared entries of at least 256 KiB the planner estimates worker
throughput at nine tenths of main CPU throughput, giving the main CPU
about 61% of a lone entry. Smaller jobs keep the three-fifths estimate
(about 74% to the main CPU). These are scheduling estimates. The
cache line the main CPU's part ends
in is the main CPU's: the second processor decodes its bytes of that line
into an edge buffer (`split_edge`, three lines, as the decoder may run up
to 127 bytes past the line before reaching a boundary) and copies those
past the line into character RAM, and the main CPU copies the rest into
the line when it takes the entry, having dropped only the lines after it.
Both sides divide character RAM offsets into lines, so character RAM is
allocated on a cache line (`malloc()` on the PSP aligns only to 8 bytes):
misaligned, the line at the boundary holds bytes of both, and one side's
write-back or drop can lose the other's on hardware (rectangles in
sfiii2's CAPCOM logo, whose tilemaps draw tiles from both parts of one
shared entry, gone on a PSP-3000 once aligned; the PC and PPSSPP, which
model no caches, drew it correctly).
If the second processor does not finish the entry, the main CPU decodes
the rest from where its own part ended. In the attract modes the second
processor's share went from 3.3 to 6.5 MB (sfiii), 4.1 to 8.3 MB
(sfiii2) and 6.6 to 10.3 MB (sfiii3).

`thread` runs the same jobs on a worker thread of the main CPU's, to try
the protocols in PPSSPP (which has no ME: there the default falls back to
the main CPU); in S the main thread pauses 2 ms after posting so the thread
takes some strips. On the host, `CPS3_TEST_RESOLVER=1` with
`CPS3_RESOLVE=1` resolves on the main CPU as late as the protocol allows,
so the regression catches a buffer drawn over too early, and with
`CPS3_RESOLVE=2` draws a share of each frame's strips (moving from none to
all) through the second copy of the drawing functions before the main
CPU's own. Drawing code addresses the
index buffer through `DEST_ROW(y)` and clips to `clip_y0..clip_y1`.

Frames using the full-screen zoom (`fullscreenzoom` other than 0x40: below
it the screen shows part of a smaller area magnified, above it a larger
area, up to twice the screen, shrunk) are drawn in strips too, A or S:
the area 0..`gfx_max_x` x 0..`gfx_max_y` is drawn as a 1:1 frame and
each strip resolves the output lines whose source line it holds (output
line r shows source line (r * fsz) >> 16, column x source column
(x * fsz) >> 16; `zoom_resolve()`). Strip lines are 544 entries apart as
before, or 1040 for areas wider than that (`strip_pitch`); each strip
clears the columns the drawing reaches, which for tilemaps is up to 31
past the area (`strip_end`), and tilemaps are recorded down to the area's
last line, below the screen when zoomed out. FBNeo draws these frames
into its full-screen buffer, which later frames see: at odd zooms up to
31 (and some in widescreen) its stretch reads the line below (or the
column right of) the area, which holds what earlier frames left there.
Those zooms, zoom 0, and areas too large for the strips keep the
full-screen path, and so that it finds the buffer as FBNeo leaves it,
each zoomed strip also writes its lines into it (`zoom_copy_back()`: the
area as drawn on its cleared background, and outside it only the
tilemap pixels drawn this frame, never 0), and the tilemaps' line below
the area is drawn into it (`zoom_line_below()`); with S, the main CPU
drops its old copies of the lines the second processor wrote. M draws
zoomed frames as A. The regression's runs hold about 4,800 zoomed frames
(sfiii, sfiii3, JoJo and Red Earth attract modes and Red Earth's fight),
about 410 of them on the full-screen path between strip frames. On a
PSP-3000 the full-screen path drew zoomed frames at 936-983 ms a second
(clear 136, tilemaps 477, resolve 194) and they made 68% of sfiii's late
seconds. The timing log counts zoomed frames by path.
`strip_frames_width` restores the full-screen buffer's state after 1:1
strip frames.
`CPS3_NO_STRIPS=1` forces the full-screen path. The full-screen buffer
rows are 1040 entries apart (not 1024) and 64-byte aligned, so rows do not
compete for the same cache sets. The finished frame is resolved
straight into a main-RAM buffer (`video_driver_t::lockDirectTexture`) and
the GE's transfer engine copies the written area (`unlockDirectTexture`)
into EDRAM (`sceGuCopyImage`) before it is drawn. The frame's GE list runs
while the CPU emulates the next frame (`endFrameAsync`; the main loop calls
`update_screen()` for frame N after emulating N+1, and the backend waits for
the GE before any flip, new list or texture write). The graphics flash
cache file is read with `open`/`read`, one request per 64 KB page: newlib's
stdio splits large reads into 1 KB buffer refills.

Writes that cover whole cache lines take them with the Allegrex's
`cache 24` (Create Dirty Exclusive, `cps3_lines_new()` in
`src/cps3/cps3_cache.h`): a store that misses the data cache otherwise
reads the 64-byte line from RAM first. Direct drawing and resolve take each output line
before writing it, character DMA takes the lines up to 2 KB ahead of
its output, and the sprite list DMA copies a kilobyte at a time. A taken
line's old contents are lost, so only lines that are written completely
before anything reads them may be taken. `cps3_lines_drop()` (`cache 25`,
Hit Invalidate) discards dead lines without writing them back; RAM then
keeps stale data, which must be rewritten before it is read.

**Pacing.** CPS-3 configs default to Adaptive VSync: a frame that overruns
16.7 ms is shown at once instead of waiting for another refresh, which
would halve the speed, but it tears. VSync "Triple buffer"
(`video_driver_t::flipScreenQueued()`, keeps a third colour buffer in EDRAM: a finished frame is set to
appear at the next vblank (`PSP_DISPLAY_SETBUF_NEXTFRAME`) and the next
frame is drawn at once in the buffer that is neither on screen nor
queued, so a late frame neither tears nor waits; only a frame finished
while another still waits for its vblank waits too, which paces the
emulation to the display. A queued frame counts as shown once the vblank
count has moved past the count read after queuing it. Menus keep the
two-buffer flip, which first lets a queued frame reach the screen. The CPU
never writes EDRAM, which is slow and, through the write-allocate cache,
reads every line back first; and the GE never samples main RAM, which on
hardware doubled the present time.

**Colour format.** NJEMU's 1555 convention uses bit 15 set = transparent, so
CPS-3 colours keep it clear.
