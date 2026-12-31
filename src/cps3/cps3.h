/******************************************************************************

	cps3.h

	Capcom CPS-3 machine core (platform neutral).

	Ported from FinalBurn Neo's CPS-3 driver (OopsWare, MetalliC, et al.),
	itself based on the MAME driver by David Haywood, Andreas Naive,
	Tomasz Slanina, ElSemi and Philip Bennett.  The SH-2 CPU is PicoDrive's
	interpreter/recompiler (notaz, irixxxx).

	Memory that the SH-2 sees directly (BIOS, program flash, work RAM,
	sprite RAM, character RAM, SS RAM, palette) is stored in the recompiler's
	"BE16" layout: host-endian 16-bit words in big-endian word order.

******************************************************************************/

#ifndef CPS3_H
#define CPS3_H

#include <stdint.h>

#define CPS3_SCREEN_WIDTH       384
#define CPS3_SCREEN_WIDE_WIDTH  496
#define CPS3_SCREEN_HEIGHT      224
#define CPS3_FPS                59.59949
#define CPS3_SH2_CLOCK          25000000
#define CPS3_SOUND_CLOCK        (42954500 / 3 / 384)

enum {
	CPS3_ROM_BIOS = 0,
	CPS3_ROM_PRG,          /* program SIMMs (4 chips byte-interleaved per SIMM) */
	CPS3_ROM_GFX           /* graphics/sound SIMMs (2 chips byte-interleaved) */
};

typedef struct cps3_rom
{
	const char *name;
	uint32_t size;
	uint32_t crc;
	uint8_t type;
} cps3_rom_t;

typedef struct cps3_game
{
	const char *name;
	const char *parent;
	const char *fullname;
	const char *year;
	const cps3_rom_t *roms;
	int rom_count;
	uint32_t key1, key2;
	int is_special;
	uint32_t bios_test_hack, game_test_hack;
	uint32_t speedup_ram, speedup_code;
	uint32_t region_address, ncd_address;
	uint8_t default_region;      /* value of the FBNeo "Region" DIP */
	uint8_t flags;
} cps3_game_t;

#define CPS3_FLAG_NOCD   0x01
#define CPS3_FLAG_JOJO   0x02     /* 3-attack "all attacks" macro button */
#define CPS3_FLAG_WIDE   0x04

extern const cps3_game_t cps3_games[];
extern const int cps3_game_count;
const cps3_game_t *cps3_find_game(const char *name);

/* ROM placement, in table order */
typedef struct cps3_rom_layout
{
	uint8_t *dst;        /* destination base (NULL: paged flash image) */
	uint8_t type;        /* CPS3_ROM_* */
	uint32_t offset;     /* byte offset of the first byte */
	uint32_t stride;     /* interleave stride (1, 2 or 4) */
} cps3_rom_layout_t;

/* reads 'size' bytes of the graphics/sound flash image at 'offset' (in the
   layout produced by cps3_rom_layout()); returns nonzero on success */
typedef int (*cps3_user_reader_t)(void *ctx, uint32_t offset, void *dst, uint32_t size);

/* optional background reads, one at a time: start returns nonzero when the
   read of 'size' bytes at 'offset' into 'dst' has started; finish returns 1
   once it has completed successfully, 0 while it is still running (only
   when wait == 0) and -1 if it failed.  'dst' must not be touched until
   finish has returned 1 or -1. */
typedef int (*cps3_user_read_start_t)(void *ctx, uint32_t offset, void *dst, uint32_t size);
typedef int (*cps3_user_read_finish_t)(void *ctx, int wait);

/* Machine configuration */
typedef struct cps3_config
{
	int use_drc;                 /* 1: recompiler, 0: interpreter */
	int sprite_lag_fix;          /* FBNeo "Less sprite lag" fake DIP */
	uint32_t cycles_per_frame;   /* 0: default (25 MHz) */

	/* graphics/sound flash paging; 0 keeps the whole region resident.  When
	   paged, GFX ROMs are not placed by cps3_rom_place(): the front end
	   provides an uncompressed image through user_read. */
	int user_paged;
	uint32_t user_pinned_bytes;  /* resident from offset 0 (sound samples) */
	uint32_t user_cache_bytes;   /* LRU pool for the remaining pages */
	cps3_user_reader_t user_read;
	void *user_read_ctx;
	/* optional: background loading of the pages after a missing one and of
	   the sound chip's pages (same context as user_read) */
	cps3_user_read_start_t user_read_start;
	cps3_user_read_finish_t user_read_finish;
} cps3_config_t;

typedef struct cps3_flash_stats
{
	uint32_t faults;
	uint32_t evictions;
	uint32_t page_reads;
	uint32_t sound_pins;
	uint64_t bytes_read;         /* blocking reads */
	uint32_t bg_reads;           /* background reads completed */
	uint32_t bg_used;            /* read ahead and later used */
	uint32_t bg_waits;           /* needed while still being read */
	uint32_t bg_failures;
	uint32_t planned_reads;      /* background reads from the startup list */
	uint32_t planned_used;       /* those pages later used by graphics */
	uint32_t resident_pages;     /* 64 KB pages held in memory (pinned + pool) */
	uint32_t sound_locked;       /* pool pages the sound chip holds (never evicted) */
	uint32_t total_pages;        /* 64 KB pages of graphics/sound flash */
} cps3_flash_stats_t;

/* Inputs, active high, laid out like FBNeo's Cps3Input[] */
extern uint16_t cps3_input[4];
extern uint8_t cps3_region;          /* region DIP */

int  cps3_init(const cps3_game_t *game, const cps3_config_t *config);
/* where ROM index i of the game's table must be copied; for GFX ROMs the
   offset/stride describe the flash image layout even when it is paged */
int  cps3_rom_layout(int index, cps3_rom_layout_t *layout);
/* same, for any game and without a running machine (dst is NULL) */
int  cps3_game_rom_layout(const cps3_game_t *game, int index, cps3_rom_layout_t *layout);
uint32_t cps3_game_user_size(const cps3_game_t *game);
/* place one ROM image (as stored in the ZIP) into machine memory */
void cps3_rom_place(int index, const uint8_t *data, uint32_t size);
int  cps3_finish_load(void);
void cps3_exit(void);
void cps3_reset(void);
void cps3_run_frame(void);

/* Recompiler warm-up: the start addresses of the blocks translated so far
   in the BIOS and program flash, in order and without repeats (the ones
   translated ahead included). The front end keeps them per game and, after
   the next start or reset (which empty the recompiler's cache), has them
   translated ahead of need: cps3_drc_ahead_begin() takes the list (pcs must
   stay valid until the next reset or cps3_exit(); all of it stays in the
   list), and each cps3_drc_ahead() translates its next block not yet
   translated: 0 when none is left, or 85% of a recompiler ring is in use.
   cps3_drc_ahead_left() counts what is left; cps3_drc_pretranslate() does
   it all at once and returns how many it translated. */
const uint32_t *cps3_drc_blocks(uint32_t *count);
void cps3_drc_ahead_begin(const uint32_t *pcs, uint32_t count);
int cps3_drc_ahead(void);
uint32_t cps3_drc_ahead_left(void);
uint32_t cps3_drc_pretranslate(const uint32_t *pcs, uint32_t count);
/* a saved list for the set: its count (0 if none, or not this set's), at
   most max addresses into pcs; and cps3_drc_blocks() saved */
#define CPS3_DRC_LIST_MAX 8192
uint32_t cps3_drc_list_load(const char *path, const char *set, uint32_t *pcs, uint32_t max);
/* Given loaded personal PCs, replace them with a seed if missing or the
   boot addresses disagree. Returns seed count, or 0 to keep the list. */
uint32_t cps3_drc_list_seed(const char *path, const char *set, uint32_t *pcs,
	uint32_t max, uint32_t loaded);
int cps3_drc_list_save(const char *path, const char *set);

/* EEPROM (NVRAM) contents for persistence */
uint8_t *cps3_eeprom_data(void);
uint32_t cps3_eeprom_size(void);

/* bytes of program flash held in memory once loaded (erased pages of the
   sets whose data reads are recomputed are left out) */
uint32_t cps3_program_held(void);

/* Video: render into a 16-bit host-format frame buffer.  colors is the
   current 0x20000 entry palette converted by cps3_set_color_converter(). */
typedef uint16_t (*cps3_color_converter_t)(int r, int g, int b);
void cps3_set_color_converter(cps3_color_converter_t conv);
/* height of the strips the renderer draws as palette indexes, 2, 4 or 8
   lines (others are ignored): what blends or is zoomed, the rest goes
   8 lines at a time straight into the frame. Returns the height in use.
   Between frames only; the picture is the same for every height.
   CPS3_STRIP_ROWS sets it at start-up. */
int cps3_set_strip_rows(int rows);
/* who draws and resolves the strips: 0 (A) the main CPU; with a second
   processor set (cps3_set_worker()), 1 (M) the main CPU draws and
   the second processor resolves, 2 (S) each draws bands of 8 lines of its
   own, the main CPU from the top and the second processor from the bottom.
   Returns the variant in use. Between frames only; the picture is the
   same. CPS3_RESOLVE sets it at start-up. */
int cps3_set_resolve_variant(int variant);

/* A second processor that resolves the renderer's strips while the main
   CPU draws the next ones (the PSP's Media Engine), with variant 1 (M) of
   cps3_set_resolve_variant(). Strip k is drawn into buffers[k % 3]; the
   main CPU writes its lines back to memory before ready(k), and draws into
   that buffer again only after wait(k). */
#define CPS3_RESOLVE_BUFFERS 3
typedef struct cps3_resolve_frame {
	uint16_t *out;               /* the frame: pitch pixels a line */
	int pitch;
	int width;                   /* pixels resolved a line */
	int height;                  /* lines */
	int strip_rows;              /* lines a strip: strip k starts at line k * strip_rows */
	int strips;
	int row_pitch;               /* index buffer entries a line */
	const uint16_t *conv;        /* the colour table */
	uint32_t *buffers[CPS3_RESOLVE_BUFFERS];   /* column 0 of each buffer's first line */
} cps3_resolve_frame_t;

/* resolves strip k of f: reads only f, its buffer and the colour table,
   writes only the strip's lines of f->out, and leaves them in memory. No
   calls, no globals: it runs on the second processor. */
void cps3_resolve_strip(const cps3_resolve_frame_t *f, int k);

/* The second processor (the PSP's Media Engine) and the work it takes
   from the renderer: resolving strips (M) or drawing bands of them (S). */
struct cps3_split_view;
typedef struct cps3_worker {
	void *ctx;
	/* a frame starts (f's memory and the colour table in memory); false:
	   the main CPU resolves this frame */
	int (*begin)(void *ctx, const cps3_resolve_frame_t *f);
	void (*ready)(void *ctx, int k);
	void (*wait)(void *ctx, int k);
	/* until every strip is resolved and in memory; returns how many strips
	   from the first the second processor resolved (the rest the resolver
	   did on the main CPU, should the processor have stopped) */
	int (*end)(void *ctx);

	/* S: the bands a processor draws are decided one by one through three
	   counters, each written by one side only (cps3_video.c,
	   split_claim()); both sides reach them uncached. NULL hooks: no S. */
	/* the counters set (top 0, bottom and committed `bands`) and
	   cps3_split_work() posted to the second processor with its view of
	   them, everything the main CPU wrote now in memory; the main CPU's
	   view in *main. False: the main CPU draws this frame alone. */
	int (*split_begin)(void *ctx, int bands, struct cps3_split_view *main);
	/* called while the main CPU waits on the second processor (first: the
	   wait starts); false once it has waited too long: the processor is
	   then stopped, and the main CPU draws what is left */
	int (*split_pause)(void *ctx, int first);
	/* until the second processor's job has ended, its lines in memory;
	   false if it stopped answering (it is then stopped) */
	int (*split_end)(void *ctx);

	/* Jobs (character DMA lists, cps3.c): fn(arg, words) run on the second
	   processor, everything the main CPU wrote now in memory; words is the
	   job's view of CPS3_JOB_WORDS words the two sides talk through (zero
	   at the start, reached uncached on both sides, each written by one
	   side only), *main the main CPU's view of them. False: not run. NULL
	   hooks: no jobs. */
	int (*job_begin)(void *ctx, void (*fn)(void *arg, volatile uint32_t *words),
		void *arg, volatile uint32_t **main);
	/* called while the main CPU waits on the job (first: the wait starts);
	   false once it has waited too long: the processor is then stopped */
	int (*job_pause)(void *ctx, int first);
	/* until the job has ended; false if it stopped answering (it is then
	   stopped) */
	int (*job_end)(void *ctx);
} cps3_worker_t;

#define CPS3_JOB_WORDS 8

typedef struct cps3_split_view {
	volatile uint32_t *top;        /* the main CPU's: it has bands 0..top-1 */
	volatile uint32_t *bottom;     /* the second processor's: bands it asks for, bottom..bands-1 */
	volatile uint32_t *committed;  /* the second processor's: bands it draws, committed..bands-1 */
} cps3_split_view_t;

/* S, on the second processor: draws bands from the bottom up until they
   meet the main CPU's. Reads the frame's state as the main CPU left it
   in memory and writes only its bands' lines of the frame (left in
   memory), the row classes of character RAM, and its own state. */
void cps3_split_work(const cps3_split_view_t *v);

/* NULL: none. Allocates the strip buffers; returns 0 when it cannot.
   CPS3_TEST_RESOLVER=1 installs one that, on the main CPU, resolves three
   strips late (M) and draws a share of the strips that moves each frame
   before the main CPU's own (S), to test both. */
int cps3_set_worker(const cps3_worker_t *resolver);
int  cps3_render(uint16_t *dst, int pitch, int *width, int *height);

/* Optional profiling: with a microsecond clock installed, the core adds
   the time of each stage to cps3_profile (the caller resets it). */
typedef struct cps3_profile
{
	uint64_t clear_us;     /* index buffer clear (when not done by the resolve) */
	uint64_t tilemap_us;   /* tilemap entries of the sprite list */
	uint64_t sprite_us;    /* the rest of the sprite list */
	uint64_t resolve_us;   /* palette lookup, screen zoom, buffer clear */
	uint64_t text_us;      /* SS (text) layer */
	uint64_t sh2_us;       /* SH-2 execution, including the DMAs below */
	uint64_t chardma_us;   /* character DMA (graphics flash -> character RAM) */
	uint64_t chardma_wait_us;   /* of that, waiting for the second processor's entries */
	uint64_t paldma_us;    /* palette DMA */
	uint64_t sprdma_us;    /* sprite list DMA */
	uint32_t chardma_skipped;   /* character DMA bytes already in place (not decoded) */
	uint32_t chardma_decoded;   /* character DMA bytes decoded */
	uint32_t chardma_worker;    /* of those, by the second processor */
	uint32_t chardma_alt;       /* 8bpp bytes decoded by the main CPU */
	uint32_t chardma_mixed_worker; /* worker bytes in lists containing 8bpp */
	uint32_t zoom_strip_frames; /* zoomed frames drawn in strips */
	uint32_t zoom_full_frames;  /* zoomed frames drawn in the full-screen buffer */
	uint32_t text_over_frames;  /* frames whose text was drawn over the resolved frame */
	uint32_t split_frames; /* frames drawn as S */
	uint32_t split_strips; /* their strips */
	uint32_t worker_strips;/* of those, the second processor's */
} cps3_profile_t;
extern cps3_profile_t cps3_profile;
extern uint64_t (*cps3_profile_clock)(void);
void cps3_set_profile_clock(uint64_t (*now_us)(void));

/* Sound: mix 'samples' stereo frames at 'rate' Hz, interleaved L/R, into a
   buffer aligned to 4 bytes */
void cps3_sound_render(int16_t *buffer, int samples, int rate);

/* Debug / statistics */
typedef struct cps3_stats
{
	uint32_t frames;
	uint32_t sh2_cycles_run;     /* cycles executed in the last frame */
	uint32_t sh2_cycles_idle;    /* cycles skipped (idle/poll) */
	uint32_t char_dma_bytes;
	uint32_t pal_dma_count;
} cps3_stats_t;
extern cps3_stats_t cps3_stats;
extern int cps3_log_level;
uint32_t cps3_debug_pc(void);
uint32_t cps3_user_size(void);
int cps3_flash_is_paged(void);
/* once the game is loaded: more flash pool pages from what is free, keeping
   keep_free bytes; returns the pages added */
uint32_t cps3_flash_grow(uint32_t keep_free);
/* Optional ordered list of graphics pages. Load after growing the pool.
   The next session uses this session's first touches before older hints. */
uint32_t cps3_flash_plan_load(const char *path);
int cps3_flash_plan_save(const char *path);
const cps3_flash_stats_t *cps3_flash_stats(void);

#endif /* CPS3_H */
