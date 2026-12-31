/******************************************************************************

	cps3drv.c

	NJEMU front end for the CPS-3 core: ROM loading through the common ZIP
	loader, frame presentation through video_driver_t, the sound thread and
	controller mapping.

	The core renders a complete 16-bit frame in software; it is uploaded to a
	direct-colour texture layer, drawn into the work frame and scaled to the
	output with the user's display mode.

******************************************************************************/

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "emucfg.h"
#include "cps3/cps3drv.h"
#ifdef DRC_SH2
#include "cpu/sh2/compiler.h"
#endif
#include "common/cache_storage_driver.h"
#include "common/display_mode.h"
#include "common/config.h"
#include "common/emulator_options.h"
#include "common/emulator_runtime.h"
#include "common/emulator_video.h"
#include "common/input_driver.h"
#include "common/loadrom.h"
#include "common/platform_driver.h"
#include "common/power_driver.h"
#include "common/platform_memory_info.h"
#include "common/runtime_paths.h"
#include "common/sound.h"
#include "common/thread_driver.h"
#include "common/ticker_driver.h"
#include "common/ui.h"
#include "common/ui_text.h"
#include "common/video_driver.h"
#include "sound/sndintrf.h"

void showmenu(void);
static void drc_list_store(void);

layer_texture_info_t emu_layer_textures[] = {
	{ 512, 256, 2 },   /* TEXTURE_LAYER_FRAME: 16-bit direct colour */
};
uint8_t emu_layer_textures_count = TEXTURE_LAYER_COUNT;

/* the core resolves colours itself; no CLUT is used */
static uint16_t dummy_clut[256];
clut_info_t emu_clut_info = {
	.base = dummy_clut,
	.entries_per_bank = 256,
	.bank_count = 1
};

int option_controller;

static const cps3_game_t *game;
static uint16_t *frame_buffer;
static int frame_width = CPS3_SCREEN_WIDTH;
static int frame_height = CPS3_SCREEN_HEIGHT;


/******************************************************************************
	Colours
******************************************************************************/

/* xBGR1555. NJEMU backends treat a set bit 15 as transparent (PSP alpha
   test / SDL custom blend), so opaque colours keep it clear. */
static uint16_t color_conv(int r, int g, int b)
{
	return (uint16_t)(((r >> 3) & 0x1f) | (((g >> 3) & 0x1f) << 5) |
		(((b >> 3) & 0x1f) << 10));
}


/******************************************************************************
	ROM loading
******************************************************************************/

/* sleep_count when loading began */
static int loading_since;

/* Something could not be read or written. If the PSP has slept since loading
   began, that is why: files that were open are gone then. Without an error the
   game is loaded once more (cps3_main()), or the program ends if HOME was
   used. */
static int loading_interrupted(void)
{
	return sleep_count != loading_since || Loop < LOOP_RESET;
}

/* 0: not read, and shown on the screen if it is the file's fault */
static int read_rom(const cps3_rom_t *r, uint8_t *buf)
{
	const char *parent = game->parent ? game->parent : game->name;
	int opened;

	/* HOME ends the program after 5 seconds, whatever it is doing */
	if (Loop < LOOP_RESET)
		return 0;
	opened = file_open(game->name, parent, r->crc) == ROM_FILE_OPEN_OK;
	if (opened && file_read(buf, r->size) == r->size && file_close())
		return 1;
	if (loading_interrupted())
		file_close();
	else if (opened)
		error_crc(r->name);
	else
		error_file(r->name);
	return 0;
}

static int load_roms(void)
{
	uint8_t *buf = NULL;
	uint32_t buf_size = 0;
	int i;

	for (i = 0; i < game->rom_count; i++) {
		const cps3_rom_t *r = &game->roms[i];

		/* paged graphics/sound flash is read from the cache image */
		if (r->type == CPS3_ROM_GFX && cps3_flash_is_paged())
			continue;
		if (r->size > buf_size) {
			free(buf);
			buf = malloc(r->size);
			buf_size = r->size;
			if (!buf) {
				error_memory("CPS3 ROM buffer");
				return 0;
			}
		}

		msg_printf("Loading \"%s\"\n", r->name);
		if (!read_rom(r, buf)) {
			free(buf);
			return 0;
		}
		cps3_rom_place(i, buf, r->size);
	}
	free(buf);
	return 1;
}

/******************************************************************************
	Graphics/sound flash paging

	When the platform cannot keep the whole graphics/sound flash resident
	(PSP: ~50 MB usable vs. 64 MB of flash for SFIII 3rd Strike), the core
	pages it from an uncompressed image kept in cache/.  The image is built
	once from the ZIP; clones that share their parent's SIMMs share the
	parent's image.
******************************************************************************/

/* program flash, character RAM, sprite/palette RAM, render buffers, JIT */
#define CPS3_CORE_RESIDENT_BYTES  (32u << 20)
/* kept free while the game loads (a 2 MB ROM buffer, the ZIP reader) and
   for the front end; once loaded the flash pool takes all but
   CPS3_KEEP_FREE_BYTES of it (cps3_flash_grow()) */
#define CPS3_MEMORY_SLACK_BYTES   (4u << 20)
/* free after loading: a screenshot (about 0.6 MB), the menu's copy of the
   screen (0.3 MB), debug reports */
#define CPS3_KEEP_FREE_BYTES      (1280u << 10)
#define CPS3_FLASH_CHUNK          (4u << 20)

/* Read with POSIX I/O, not stdio: read() is one sceIoRead per 64 KB page,
   straight to where the page belongs, and shows the firmware's errors. A FILE
   has a buffer of its own that all of it would be copied from. */
static int flash_fd = -1;
static char flash_path[PATH_MAX];
static int debug_enabled;
static int cps3_using_drc;
static uint64_t debug_flash_us;

/* A second handle on the cache file for the core's background reads
   (cache_storage_driver: the PSP kernel's asynchronous I/O). */
static int flash_bg = -1;
static uint32_t flash_bg_offset, flash_bg_size;
static void *flash_bg_dst;
static int flash_bg_failed;
static uint64_t debug_bg_wait_us;

/* Files that were open when the PSP went to sleep cannot be used after it
   has woken up, and the Memory Stick is not back at once: the cache file is
   opened again, for up to 5 seconds, until it can be read. */
#define FLASH_OPEN_TRIES     20
#define FLASH_OPEN_RETRY_US  250000

static void debug_log(const char *fmt, ...);

static int flash_read_page(uint32_t offset, void *dst, uint32_t size)
{
	if (flash_fd < 0 || lseek(flash_fd, (off_t)offset, SEEK_SET) != (off_t)offset)
		return 0;
	while (size) {
		ssize_t n = read(flash_fd, dst, size);
		if (n <= 0)
			return 0;
		dst = (uint8_t *)dst + n;
		size -= (uint32_t)n;
	}
	return 1;
}

/* the file's name for a message, below the program's folder: the whole path
   can be wider than the screen */
static const char *flash_name(const char *path)
{
	return path + strlen(launchDir);
}

/* needed: 0 for a page that is only read ahead */
static int flash_read_again(uint32_t offset, void *dst, uint32_t size, int needed)
{
	int tries;

	for (tries = 1; ; tries++) {
		if (flash_fd >= 0)
			close(flash_fd);
		flash_fd = open(flash_path, O_RDONLY);
		if (flash_read_page(offset, dst, size))
			break;
		/* no waiting while the game is being left */
		if (Loop < LOOP_RESET)
			return 0;
		if (tries == FLASH_OPEN_TRIES) {
			/* the file is there, but not this page of it: the game may
			   never need one that is only read ahead */
			if (needed || flash_fd < 0)
				fatalerror("CPS3: cannot read %s", flash_name(flash_path));
			return 0;
		}
		usleep(FLASH_OPEN_RETRY_US);
	}
	/* (a background read that was still running fails now and is made up
	   for in flash_read_finish()) */
	if (flash_bg >= 0) {
		cache_storage_driver->close(flash_bg);
		flash_bg = cache_storage_driver->open(flash_path);
	}
	if (debug_enabled)
		debug_log("cps3: graphics flash: cache file opened again, %d tries\n", tries);
	return 1;
}

static int flash_read(void *ctx, uint32_t offset, void *dst, uint32_t size)
{
	uint64_t t0 = debug_enabled ? ticker_driver->currentUs(ticker_data) : 0;
	int ok;

	(void)ctx;
	ok = flash_read_page(offset, dst, size) || flash_read_again(offset, dst, size, 1);
	if (debug_enabled)
		debug_flash_us += ticker_driver->currentUs(ticker_data) - t0;
	return ok;
}

static int flash_read_start(void *ctx, uint32_t offset, void *dst, uint32_t size)
{
	(void)ctx;
	if (flash_bg < 0)
		return 0;
	flash_bg_offset = offset;
	flash_bg_dst = dst;
	flash_bg_size = size;
	/* if it cannot start, it fails in flash_read_finish() */
	cache_storage_driver->readAtAsync(flash_bg, offset, dst, size);
	return 1;
}

static int flash_read_finish(void *ctx, int wait)
{
	uint64_t t0 = (debug_enabled && wait) ? ticker_driver->currentUs(ticker_data) : 0;
	int64_t bytes = -1;
	int r;

	(void)ctx;
	if (flash_bg < 0)
		return -1;
	r = cache_storage_driver->finishAsync(flash_bg, wait, &bytes);
	if (debug_enabled && wait)
		debug_bg_wait_us += ticker_driver->currentUs(ticker_data) - t0;
	if (r == 0)
		return 0;
	if (r > 0 && bytes == (int64_t)flash_bg_size) {
		flash_bg_failed = 0;
		return 1;
	}
	/* The PSP has slept: the page is read here instead, or the core would
	   do without background reads from now on. Twice in a row there is
	   another reason, and it should. */
	if (flash_bg_failed)
		return -1;
	flash_bg_failed = 1;
	return flash_read_again(flash_bg_offset, flash_bg_dst, flash_bg_size, 0) ? 1 : -1;
}

static int gfx_lists_equal(const cps3_game_t *a, const cps3_game_t *b)
{
	int i = 0, j = 0;

	for (;;) {
		while (i < a->rom_count && a->roms[i].type != CPS3_ROM_GFX) i++;
		while (j < b->rom_count && b->roms[j].type != CPS3_ROM_GFX) j++;
		if (i >= a->rom_count || j >= b->rom_count)
			return i >= a->rom_count && j >= b->rom_count;
		if (a->roms[i].crc != b->roms[j].crc || a->roms[i].size != b->roms[j].size)
			return 0;
		i++;
		j++;
	}
}

static void flash_image_path(char *path, size_t size)
{
	const cps3_game_t *owner = game;
	const cps3_game_t *parent = game->parent ? cps3_find_game(game->parent) : NULL;

	if (parent && gfx_lists_equal(game, parent))
		owner = parent;
	snprintf(path, size, "%scache/%s.c3f", launchDir, owner->name);
}

static int flash_should_page(uint32_t user_size)
{
	platform_memory_info_t info;
	uint64_t budget;

	if (getenv("CPS3_PAGED"))
		return 1;
	if (!platform_driver->queryMemoryInfo ||
	    !platform_driver->queryMemoryInfo(platform_data, &info)) {
		/* no telemetry (PSP): probe for everything resident at once */
		void *probe = malloc((size_t)CPS3_CORE_RESIDENT_BYTES + user_size +
			CPS3_MEMORY_SLACK_BYTES);

		if (!probe)
			return 1;
		/* used, or GCC may drop the malloc() and take it to have succeeded */
		*(volatile char *)probe = 0;
		free(probe);
		return 0;
	}
	platform_memory_info_apply_env_overrides(&info);
	budget = platform_memory_info_effective_budget(&info);
	return budget < (uint64_t)CPS3_CORE_RESIDENT_BYTES + user_size + CPS3_MEMORY_SLACK_BYTES;
}

static uint32_t flash_cache_budget(uint32_t user_size)
{
	platform_memory_info_t info;
	uint64_t budget, need = CPS3_CORE_RESIDENT_BYTES + CPS3_MEMORY_SLACK_BYTES;

	if (!platform_driver->queryMemoryInfo ||
	    !platform_driver->queryMemoryInfo(platform_data, &info))
		return user_size;
	platform_memory_info_apply_env_overrides(&info);
	budget = platform_memory_info_effective_budget(&info);
	if (budget <= need + (2u << 20))
		return 2u << 20;
	budget -= need;
	return budget < user_size ? (uint32_t)budget : user_size;
}

/* write the interleaved flash image, one 4 MB chunk at a time */
static int build_flash_image(const char *path, uint32_t user_size)
{
	char tmp[PATH_MAX], dir[PATH_MAX];
	/* on a cache line, as everything large that goes to the Memory Stick or
	   comes from it (malloc() on the PSP aligns only to 8 bytes) */
	uint8_t *memory = malloc(CPS3_FLASH_CHUNK + 63);
	uint8_t *chunk = (uint8_t *)(((uintptr_t)memory + 63) & ~(uintptr_t)63);
	uint8_t *rom = NULL;
	uint32_t rom_size = 0, c;
	struct stat st;
	FILE *f = NULL;
	int ok = 0, i;

	snprintf(dir, sizeof(dir), "%scache", launchDir);
	mkdir(dir, 0777);
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	if (!memory || !(f = fopen(tmp, "wb"))) {
		if (!loading_interrupted())
			fatalerror("CPS3: cannot create %s", flash_name(tmp));
		goto out;
	}

	msg_printf("Building graphics cache (one time, %u MB)\n", (unsigned)(user_size >> 20));
	for (c = 0; c < user_size; c += CPS3_FLASH_CHUNK) {
		uint32_t len = user_size - c < CPS3_FLASH_CHUNK ? user_size - c : CPS3_FLASH_CHUNK;

		memset(chunk, 0, CPS3_FLASH_CHUNK);
		for (i = 0; i < game->rom_count; i++) {
			const cps3_rom_t *r = &game->roms[i];
			cps3_rom_layout_t l;
			uint32_t start, end, k;

			if (r->type != CPS3_ROM_GFX || !cps3_game_rom_layout(game, i, &l))
				continue;
			start = l.offset;
			end = l.offset + (r->size - 1) * l.stride + 1;
			if (end <= c || start >= c + len)
				continue;
			if (r->size > rom_size) {
				free(rom);
				rom = malloc(r->size);
				rom_size = r->size;
				if (!rom) {
					error_memory("CPS3 cache buffer");
					goto out;
				}
			}
			if (!read_rom(r, rom))
				goto out;
			for (k = 0; k < r->size; k++) {
				uint32_t d = l.offset + k * l.stride;
				if (d >= c && d < c + len)
					chunk[d - c] = rom[k];
			}
		}
		if (fwrite(chunk, 1, len, f) != len) {
			if (!loading_interrupted())
				fatalerror("CPS3: write error on %s", flash_name(tmp));
			goto out;
		}
		msg_printf("  %u%%\r", (unsigned)(((uint64_t)(c + len) * 100) / user_size));
	}
	msg_printf("\n");
	ok = 1;

out:
	if (f)
		fclose(f);
	free(memory);
	free(rom);
	/* after a sleep the Memory Stick is not back at once: this waits for it.
	   An unfinished file would stay there, with up to 64 MB */
	files_begin();
	if (ok) {
		/* if the PSP slept just before it was closed, a part is missing */
		ok = stat(tmp, &st) == 0 && (uint64_t)st.st_size == user_size;
		if (ok) {
			remove(path);
			ok = rename(tmp, path) == 0;
		}
		/* without an error the game would be started, and this built,
		   again and again */
		if (!ok && !loading_interrupted())
			fatalerror("CPS3: cannot create %s", flash_name(path));
	}
	if (!ok)
		remove(tmp);
	files_end();
	return ok;
}

static int open_flash_image(uint32_t user_size)
{
	struct stat st;

	flash_image_path(flash_path, sizeof(flash_path));
	if (stat(flash_path, &st) != 0 || (uint64_t)st.st_size != user_size) {
		/* (asleep just then: it is there, and need not be built again) */
		if (loading_interrupted() || !build_flash_image(flash_path, user_size))
			return 0;
	}
	flash_fd = open(flash_path, O_RDONLY);
	if (flash_fd < 0) {
		if (!loading_interrupted())
			fatalerror("CPS3: cannot open %s", flash_name(flash_path));
		return 0;
	}
	/* background reads are optional: without them every page is read when
	   the emulation needs it */
	if (cache_storage_driver && cache_storage_driver->open &&
	    cache_storage_driver->readAtAsync && cache_storage_driver->finishAsync)
		flash_bg = cache_storage_driver->open(flash_path);
	flash_bg_failed = 0;
	return 1;
}

static void close_flash_image(void)
{
	if (flash_bg >= 0) {
		cache_storage_driver->close(flash_bg);
		flash_bg = -1;
	}
	if (flash_fd >= 0) {
		close(flash_fd);
		flash_fd = -1;
	}
}

static void nvram_path(char *path, size_t size)
{
	snprintf(path, size, "%snvram/%s.nv", launchDir, game->name);
}

/* There may be a file, but it could not be read: the game has started with an
   empty EEPROM, and the file is not overwritten with that. */
static int nvram_unread;

static void nvram_load(void)
{
	char path[PATH_MAX];
	struct stat st;
	FILE *f;

	nvram_path(path, sizeof(path));
	nvram_unread = !files_begin();
	f = fopen(path, "rb");
	if (f) {
		nvram_unread = 0;
		if (fread(cps3_eeprom_data(), 1, cps3_eeprom_size(), f) != cps3_eeprom_size()) {
			memset(cps3_eeprom_data(), 0, cps3_eeprom_size());
			nvram_unread = ferror(f) != 0;
		}
		fclose(f);
	} else if (stat(path, &st) == 0) {
		nvram_unread = 1;
	}
	files_end();
}

/* 0: the scores are not in the file */
static int nvram_save(void)
{
	const ssize_t size = (ssize_t)cps3_eeprom_size();
	char path[PATH_MAX];
	int fd, ok;

	if (nvram_unread)
		return 0;
	nvram_path(path, sizeof(path));
	files_begin();
	/* not emptied first: if it cannot be written, the older scores stay */
	fd = open(path, O_WRONLY | O_CREAT, 0666);
	ok = fd >= 0 && write(fd, cps3_eeprom_data(), (size_t)size) == size;
	if (fd >= 0 && close(fd) < 0)
		ok = 0;
	files_end();
	return ok;
}

/* The Memory Stick may be full or write-protected: then the player has to
   know, unless another error has already been met */
static void save_scores_and_settings(void)
{
	int scores = nvram_save(), settings = save_gamecfg(game_name);

	if (fatal_error)
		return;
	if (!scores)
		fatalerror("The scores%s were not saved: cannot %s nvram/%s.nv",
			settings ? "" : " and settings", nvram_unread ? "read" : "write", game->name);
	else if (!settings)
		fatalerror("The settings were not saved: cannot write config/%s.ini", game->name);
}


/******************************************************************************
	Sound (replaces sound/sndintrf.c for this target)
******************************************************************************/

static volatile uint64_t debug_sound_us;

static void cps3_sound_update(int16_t *buffer)
{
	uint64_t (*clock)(void) = cps3_profile_clock;
	uint64_t t0 = clock ? clock() : 0;

	cps3_sound_render(buffer, sound->samples, sound->frequency);
	if (clock)
		debug_sound_us += clock() - t0;
}

int sound_init(void)
{
	sound->stack = 0x4000;
	sound->channels = 2;
	sound->frequency = 44100;
	sound->samples = SOUND_SAMPLES_44100 / 2;    /* ~1 frame of stereo samples */
	sound->update = cps3_sound_update;
	sound->callback = NULL;
	return sound_thread_start();
}

void sound_exit(void)
{
	sound_thread_stop();
}

void sound_reset(void)
{
	sound_thread_reset_producer();
	sound_mute(0);
}

void sound_set_samplerate(void)
{
}

void sound_mute(int mute)
{
	if (mute) {
		sound_thread_pause(1);
		sound_thread_enable(0);
	} else {
		sound_thread_enable(option_sound_enable);
		sound_thread_pause(0);
	}
}


/******************************************************************************
	Input
******************************************************************************/

int input_map[MAX_INPUTS];
/* referenced by the common controls menu; CPS3 has no autofire/analog */
int af_interval = 1;
int analog_sensitivity;

/* the common menu calls this after closing; the core redraws every frame */
void blit_clear_all_sprite(void)
{
}

/*
 * Default pad layout (CPS-3 six button), configurable in config/<game>.ini:
 *   B3 (Square) = LP   B4 (Triangle) = MP   R = HP
 *   B2 (Cross)  = LK   B1 (Circle)   = MK   L = HK
 *   Start = Start      Select = Coin
 *   L + R + Start = service switch (test menu)
 *   L + R + Select = return to the browser
 *   Save Screenshot, Switch Player: not bound
 *
 * An input can be bound to a combination of buttons (the controls menu
 * offers them for the service switch, the screenshot and switching
 * players); it is pressed while all of them are held.
 */

#define PRESSED(i) (input_map[i] && \
	(pad & (uint32_t)input_map[i]) == (uint32_t)input_map[i])

static int pad_buttons(uint32_t code)
{
	int n = 0;

	for (; code; code &= code - 1)
		n++;
	return n;
}

/* Which of the system keys (SERV_SWITCH, SNAPSHOT, SWPLAYER) are held, as
   bits 1 << key. The game does not see the buttons of a held combination,
   nor do smaller combinations inside it (L + Start inside L + R + Start),
   so bigger ones are looked at first. */
static uint32_t system_keys(uint32_t *pad, const int *keys, int count)
{
	uint32_t held = 0;
	int n, k;

	for (n = 32; n > 0; n--) {
		for (k = 0; k < count; k++) {
			uint32_t code = (uint32_t)input_map[keys[k]];

			if (code && pad_buttons(code) == n && (*pad & code) == code) {
				held |= 1u << keys[k];
				if (n > 1)
					*pad &= ~code;
			}
		}
	}
	return held;
}

static void map_player(uint32_t pad, int player, uint32_t held)
{
	uint16_t *in0 = &cps3_input[0], *in1 = &cps3_input[1], *in3 = &cps3_input[3];
	int shift = player ? 8 : 0;

	if (held & (1u << SERV_SWITCH))
		*in1 |= 0x0002;   /* diagnostic (test menu) */
	if (PRESSED(P1_UP))    *in0 |= 0x01 << shift;
	if (PRESSED(P1_DOWN))  *in0 |= 0x02 << shift;
	if (PRESSED(P1_LEFT))  *in0 |= 0x04 << shift;
	if (PRESSED(P1_RIGHT)) *in0 |= 0x08 << shift;
	if (PRESSED(P1_LP))    *in0 |= 0x10 << shift;
	if (PRESSED(P1_MP))    *in0 |= 0x20 << shift;
	if (PRESSED(P1_HP))    *in0 |= 0x40 << shift;

	if (!player) {
		if (PRESSED(P1_LK))    *in3 |= 0x08;
		if (PRESSED(P1_MK))    *in3 |= 0x04;
		if (PRESSED(P1_HK))    *in3 |= 0x02;
		if (PRESSED(P1_COIN))  *in1 |= 0x0100;
		if (PRESSED(P1_START)) *in1 |= 0x1000;
	} else {
		if (PRESSED(P1_LK))    *in3 |= 0x10;
		if (PRESSED(P1_MK))    *in3 |= 0x20;
		if (PRESSED(P1_HK))    *in1 |= 0x0400;
		if (PRESSED(P1_COIN))  *in1 |= 0x0200;
		if (PRESSED(P1_START)) *in1 |= 0x2000;
	}
}
#undef PRESSED

/* A frame whose drawing was submitted but whose update_screen() (FPS
   overlay, pacing, flip) is still due: it is finished after the next frame
   has been emulated, so the GPU draws it while the CPU runs the SH-2. */
static int frame_pending;

static void present_frame(void);

static void finish_pending_frame(void)
{
	if (frame_pending) {
		frame_pending = 0;
		update_screen();
	}
}

static void update_inputs(void)
{
	static const int p1_keys[] = { SERV_SWITCH, SNAPSHOT, SWPLAYER };
	static const int p2_keys[] = { SERV_SWITCH };
	/* the system keys held in the last frame: the screenshot and the
	   player switch act once when their buttons go down */
	static uint32_t keys_down;
	uint32_t p1, p2 = 0, held, pressed;

	cps3_input[0] = 0;
	cps3_input[1] = 0;
	cps3_input[3] = 0;

	p1 = poll_gamepad_index(0);
	if (gamepad_count() > 1)
		p2 = poll_gamepad_index(1);

	if ((p1 & PLATFORM_PAD_L) && (p1 & PLATFORM_PAD_R) && (p1 & PLATFORM_PAD_SELECT)) {
		/* once they are released: Select opens the browser's help */
		sound_mute(1);
		pad_wait_clear();
		if (Loop == LOOP_EXEC)
			Loop = LOOP_BROWSER;
		return;
	}
	if (pad_menu_combo_pressed(p1)) {
		finish_pending_frame();
		/* the scores first: what a nearly full Memory Stick still takes is
		   for them */
		nvram_save();
		drc_list_store();
		showmenu();
		/* the PSP may have slept in the menu: see cps3_run() */
		flash_bg_failed = 0;
		p1 = poll_gamepad_index(0);
	}

	held = system_keys(&p1, p1_keys, 3);
	pressed = held & ~keys_down;
	keys_down = held;
	if (pressed & (1u << SWPLAYER)) {
		option_controller ^= 1;
		ui_popup(TEXT(CONTROLLER_PLAYERx), option_controller + 1);
	}
	if (pressed & (1u << SNAPSHOT)) {
		/* of this frame, as on the screen (display mode, FPS), but without the
		   message about the one before: a skipped frame, which would leave it
		   there, is drawn after all */
		ui_popup_reset();
		if (!frame_pending || skip_this_frame()) {
			keep_this_frame();
			present_frame();
			frame_pending = 1;
		}
		finish_pending_frame();
		save_snapshot();
		autoframeskip_reset();
	}

	map_player(p1, option_controller ? 1 : 0, held);
	if (p2)
		map_player(p2, option_controller ? 0 : 1, system_keys(&p2, p2_keys, 1));

	/* SOCD: clear opposite directions */
	if ((cps3_input[0] & 0x0003) == 0x0003) cps3_input[0] &= ~0x0003;
	if ((cps3_input[0] & 0x000c) == 0x000c) cps3_input[0] &= ~0x000c;
	if ((cps3_input[0] & 0x0300) == 0x0300) cps3_input[0] &= ~0x0300;
	if ((cps3_input[0] & 0x0c00) == 0x0c00) cps3_input[0] &= ~0x0c00;

	/* JoJo: the 5th button fires all three attacks */
	if (game->flags & CPS3_FLAG_JOJO) {
		if (cps3_input[3] & (1 << 2)) {
			cps3_input[3] &= ~(1 << 2);
			cps3_input[0] |= (1 << 4) | (1 << 5) | (1 << 6);
		}
		if (cps3_input[3] & (1 << 5)) {
			cps3_input[3] &= ~(1 << 5);
			cps3_input[0] |= (1 << 12) | (1 << 13) | (1 << 14);
		}
	}
}


/******************************************************************************
	Video
******************************************************************************/

static int debug_dump_every;
static uint64_t debug_draw_us, debug_upload_us;
/* the last rendered frame, for the debug frame dump */
static const uint16_t *last_frame;
static int last_frame_pitch;

static uint16_t *ensure_frame_buffer(void)
{
	if (!frame_buffer)
		frame_buffer = calloc(512 * 256, sizeof(uint16_t));
	return frame_buffer;
}

static void present_frame(void)
{
	RECT src, dst;
	int wide, pitch = 512;
	uint16_t *target = NULL;
	uint64_t t0 = debug_enabled ? ticker_driver->currentUs(ticker_data) : 0, t1;

	/* render straight into the frame texture when the backend allows it,
	   instead of copying the finished frame */
	if (video_driver->lockDirectTexture)
		target = video_driver->lockDirectTexture(video_data, TEXTURE_LAYER_FRAME, &pitch);
	if (!target) {
		target = ensure_frame_buffer();
		if (!target)
			return;
		pitch = 512;
	}
	cps3_render(target, pitch, &frame_width, &frame_height);
	if (target != frame_buffer)
		video_driver->unlockDirectTexture(video_data, TEXTURE_LAYER_FRAME,
			frame_width, frame_height);
	last_frame = target;
	last_frame_pitch = pitch;
	t1 = debug_enabled ? ticker_driver->currentUs(ticker_data) : 0;
	if (debug_enabled)
		debug_draw_us += t1 - t0;

	if (target == frame_buffer)
		video_driver->writeDirectTextureRect(video_data, TEXTURE_LAYER_FRAME,
			0, 0, frame_width, frame_height, frame_buffer, 512);
	video_driver->commitTextureUpdates(video_data, TEXTURE_LAYER_FRAME);
	if (debug_enabled)
		debug_upload_us += ticker_driver->currentUs(ticker_data) - t1;

	src.left = 0;
	src.top = 0;
	src.right = frame_width;
	src.bottom = frame_height;
	wide = frame_width > CPS3_SCREEN_WIDTH;
	dst = display_mode_presentation_rect_aspect(option_display_mode,
		frame_width, frame_height, wide ? 16 : 4, wide ? 9 : 3);

	video_driver->beginFrame(video_data);
	if (video_driver->presentDirectTexture) {
		video_driver->presentDirectTexture(video_data, TEXTURE_LAYER_FRAME, &src, &dst);
	} else {
		video_sprite_vertex_t v[2];

		video_driver->startWorkFrame(video_data, 0);
		video_driver->scissor(video_data, 0, 0, BUF_WIDTH, SCR_HEIGHT);

		memset(v, 0, sizeof(v));
		v[0].u = 0;            v[0].v = 0;
		v[0].x = 0;            v[0].y = 0;
		v[1].u = frame_width;  v[1].v = frame_height;
		v[1].x = frame_width;  v[1].y = frame_height;
		video_driver->blitSpriteVertices(video_data, TEXTURE_LAYER_FRAME, NULL, 0, 2, v);

		video_driver->transferWorkFrame(video_data, &src, &dst);
	}
	if (video_driver->endFrameAsync)
		video_driver->endFrameAsync(video_data);
	else
		video_driver->endFrame(video_data);
}


/******************************************************************************
	Diagnostics: a "debug_dump.txt" file next to the executable makes the
	front end log timing every 60 frames, to stdout and to debug_log.txt next
	to the executable (so it works on hardware). If the file contains a
	number N > 0, every Nth emulated frame is also written to
	frames/fNNNNN.ppm. Works without host screenshot support. A second
	number sets the sampling profiler's interval in microseconds (500 when
	absent, 0 for none): where the platform can sample (the PSP with ARK or
	PRO CFW), debug_profile_<game>.txt gets the share of samples by
	function, for all frames and for slow ones, every 1800 frames and at
	the end of the game's session (each session of a game rewrites it).
******************************************************************************/

#define DEBUG_SAMPLE_US      500
#define DEBUG_SLOW_FRAME_US  17500      /* past one 60 Hz refresh */
#define DEBUG_PAUSE_US       250000     /* longer: a pause, not a frame */

static uint32_t debug_frame, debug_rendered, debug_last_reads;
static uint32_t debug_last_bg_reads, debug_last_bg_used;
static uint64_t debug_emu_us, debug_render_us, debug_wait_us, debug_last_us, debug_logio_us;
/* blocks translated ahead (drc_ahead()) this interval, part of the wait */
static uint32_t debug_ahead_blocks;
static uint64_t debug_ahead_us;
/* One bounded report per interval. DMA may include a flash read, and a
   single frame can have all three costs. Keep them separate. */
typedef struct {
	unsigned dma, flash, drc;
} debug_cost_t;

static struct {
	unsigned count, with_dma, with_flash, with_drc;
	unsigned frame, total, emu, wait, render;
	debug_cost_t cost;
} debug_slow;
static uint32_t debug_last_late;

static debug_cost_t debug_cost(void)
{
	debug_cost_t cost = {
		(unsigned)cps3_profile.chardma_us,
		(unsigned)(debug_flash_us + debug_bg_wait_us),
		0
	};
#ifdef DRC_SH2
	cost.drc = (unsigned)sh2_drc_translate_us;
#endif
	return cost;
}

#define DEBUG_LOG_SIZE 32768
static char debug_log_first[DEBUG_LOG_SIZE];
static char *debug_log_buf = debug_log_first;   /* the one being filled */
static size_t debug_log_len;
/* hardware CPU counters (ticker_driver->readCpuCounters), summed per
   60-frame interval over emulation, the wait for the previous frame's flip,
   and drawing */
static int debug_cpu_on;
/* what the log's header found: the device, the measured CPU clock */
static char debug_device[96];
static int debug_cpu_mhz;
/* the renderer's strip height, for the log: 4 lines (a PSP-3000 compared
   2, 4 and 8 in turn and drew fastest with 4) */
static int debug_strip_rows;
/* debug runs turn through the renderer's ways of clearing and resolving
   strips every 600 frames (cps3_set_resolve_variant()), to compare them on
   the hardware; the picture is the same: with a second processor, M and A. */
static int debug_resolve_variant;
static int debug_variant_index;
/* cps3_set_resolve_variant()'s that debug runs with a second processor
   turn through, 600 frames each, to compare them on the hardware: S alone
   since it beat M and A (more entries to try another against it) */
static const int debug_variants[] = { 2 };
#define DEBUG_VARIANTS ((int)(sizeof(debug_variants) / sizeof(debug_variants[0])))

/* S: the second processor's share of the strips over the interval */
static const char *debug_split_note(void)
{
	static char note[64];
	uint32_t n = cps3_profile.split_frames;

	if (!n)
		return "";
	snprintf(note, sizeof(note), ", second processor %u.%u of %u strips",
		(unsigned)(cps3_profile.worker_strips / n),
		(unsigned)(cps3_profile.worker_strips * 10 / n % 10),
		(unsigned)(cps3_profile.split_strips / n));
	return note;
}

/* character DMA left in place over the interval */
static const char *debug_dma_note(void)
{
	static char note[144];
	int n = 0;

	note[0] = 0;
	if (cps3_profile.chardma_worker)
		n = snprintf(note, sizeof(note), ", %u KB decoded (%u KB by the second processor, waited for %u ms)",
			(unsigned)(cps3_profile.chardma_decoded >> 10),
			(unsigned)(cps3_profile.chardma_worker >> 10),
			(unsigned)(cps3_profile.chardma_wait_us / 1000));
	else if (cps3_profile.chardma_decoded)
		n = snprintf(note, sizeof(note), ", %u KB decoded",
			(unsigned)(cps3_profile.chardma_decoded >> 10));
	if (cps3_profile.chardma_skipped && n >= 0 && (size_t)n < sizeof(note))
		snprintf(note + n, sizeof(note) - n, ", %u KB already in place",
			(unsigned)(cps3_profile.chardma_skipped >> 10));
	return note;
}

/* the largest block malloc() still gives, to 64 KB: room left for a
   larger flash pool. Each block is written to: GCC drops a malloc() whose
   block is only freed, and takes it to have succeeded. */
static uint32_t debug_largest_free_kb(void)
{
	size_t lo = 0, hi = (size_t)64 << 20;

	while (hi - lo > ((size_t)64 << 10)) {
		size_t mid = lo + (hi - lo) / 2;
		void *p = malloc(mid);

		if (p) {
			*(volatile char *)p = 0;
			free(p);
			lo = mid;
		} else {
			hi = mid;
		}
	}
	return (uint32_t)(lo >> 10);
}

/* frames whose text layer was drawn over the resolved frame, not in the
   strips (zoomed frames, the full-screen path, too many cells) */
static const char *debug_text_note(void)
{
	static char note[48];

	if (!cps3_profile.text_over_frames)
		return "";
	snprintf(note, sizeof(note), " (%u frames' text after the resolve)",
		(unsigned)cps3_profile.text_over_frames);
	return note;
}

/* zoomed frames over the interval: in strips, or the full-screen path */
static const char *debug_zoom_note(void)
{
	static char note[64];

	if (!cps3_profile.zoom_strip_frames && !cps3_profile.zoom_full_frames)
		return "";
	snprintf(note, sizeof(note), "; zoomed frames %u in strips, %u full-screen",
		(unsigned)cps3_profile.zoom_strip_frames, (unsigned)cps3_profile.zoom_full_frames);
	return note;
}

/* The second processor (the PSP's Media Engine) shares the drawing and the
   large character DMA lists; where it cannot be taken (PPSSPP), the main
   CPU does it all. An optional media_engine.txt next to the executable
   overrides that: "off" (or "0") leaves the Media Engine alone, "thread"
   runs the same jobs on a worker thread of the main CPU's (the protocols,
   in an emulator without one) */
static int worker_on;
static const char *worker_logged;

static int media_engine_mode(void)
{
	char path[PATH_MAX], word[16] = "";
	FILE *f;

	snprintf(path, sizeof(path), "%smedia_engine.txt", launchDir);
	files_begin();
	f = fopen(path, "r");
	if (f) {
		if (fscanf(f, "%15s", word) != 1)
			word[0] = '\0';
		fclose(f);
	}
	files_end();
	if (!strcmp(word, "off") || !strcmp(word, "0"))
		return 0;
	if (!strcmp(word, "thread"))
		return 2;
	return 1;
}

/* between frames: given back when the PSP is about to sleep, taken again
   once it has woken up */
static void worker_frame(void)
{
	if (worker_on && platform_driver->workerFrame)
		platform_driver->workerFrame(platform_data);
}

/* The power switch was used: wait until the PSP has slept and woken up. It
   sleeps only once the second processor has been given back, so that is seen
   to all the while: the switch may be used again right after waking. If the
   PSP doesn't sleep at all, the game goes on. */
#define SLEEP_WAIT_POLLS  (5 * 1000 * 1000 / EMULATOR_SLEEP_POLL_US)

static void wait_for_sleep(void)
{
	unsigned int polls;

	for (polls = 0; Sleep && Loop == LOOP_EXEC && polls < SLEEP_WAIT_POLLS; polls++) {
		worker_frame();
		usleep(EMULATOR_SLEEP_POLL_US);
	}
	if (Sleep) {
		sound_thread_notify_power_event(0);
		Sleep = 0;
	}
}

static void start_worker(void)
{
	int mode = media_engine_mode();
	const cps3_worker_t *r = NULL;

	worker_on = 0;
	worker_logged = NULL;
	if (!mode || !platform_driver->startWorker)
		return;
	/* the PSP sleeps first, as it could not once the second processor is
	   ours; HOME's quit may have been chosen while the game was loaded */
	wait_for_sleep();
	if (Loop != LOOP_EXEC)
		return;
	r = platform_driver->startWorker(platform_data, mode);
	if (r && cps3_set_worker(r))
		worker_on = 1;
	else if (r && platform_driver->stopWorker)
		platform_driver->stopWorker(platform_data);
}

static void stop_worker(void)
{
	cps3_set_worker(NULL);
	if (platform_driver->stopWorker)
		platform_driver->stopWorker(platform_data);
	worker_on = 0;
}

static const char *worker_state(void)
{
	return platform_driver->workerState ?
		platform_driver->workerState(platform_data) : "unavailable";
}
/* the sampling profiler (ticker_driver->startSampling) */
static int debug_sample_us, debug_sampling;
static uint64_t debug_frame_us;
static uint64_t debug_cpu_emu[TICKER_CPU_COUNTERS], debug_cpu_wait[TICKER_CPU_COUNTERS];
static uint64_t debug_cpu_draw[TICKER_CPU_COUNTERS];

/* The log is appended to debug_log.txt every 600 frames and when the game
   exits, so the memory stick is not touched every second, and the profile
   rewritten every 1800 frames. A thread of their own writes both, below
   the emulation and sound threads, while those wait for the display: done
   between frames, the log's write took 20-40 ms of play on a PSP-3000 and
   the profile's 30-45 ms more. The emulation thread hands over the filled
   log buffer and goes on in the other one; a writer still busy takes the
   log next time (it keeps filling meanwhile) and the profile at the next
   1800 frames. Without the thread (or its buffer) they are written here,
   between frames, as before. */
#ifndef NJEMU_DEBUG_THREAD_PRIORITY
#define NJEMU_DEBUG_THREAD_PRIORITY (NJEMU_SOUND_THREAD_PRIORITY + 8)
#endif
#define DEBUG_WRITE_LOG     1
#define DEBUG_WRITE_REPORT  2

static void *debug_writer;
static char *debug_log_second;       /* the log buffer allocated for the writer */
static char *debug_log_spare;        /* the one not being filled */
static const char *debug_write_buf;  /* the writer's */
static size_t debug_write_len;
static volatile int debug_write_job, debug_writer_quit;

static void debug_log_append(const char *buf, size_t len)
{
	char path[PATH_MAX];
	FILE *f;

	if (!len)
		return;
	snprintf(path, sizeof(path), "%sdebug_log.txt", launchDir);
	f = fopen(path, "a");
	if (f) {
		fwrite(buf, 1, len, f);
		fclose(f);
	}
}

static int32_t debug_writer_main(uint32_t args, void *argp)
{
	(void)args;
	(void)argp;
	for (;;) {
		int job;

		thread_driver->sleepThread(debug_writer);
		job = debug_write_job;
		if (job & DEBUG_WRITE_LOG)
			debug_log_append(debug_write_buf, debug_write_len);
		if (job & DEBUG_WRITE_REPORT)
			ticker_driver->writeSampleReport(ticker_data);
		debug_write_job = 0;
		if (debug_writer_quit)
			break;
	}
	return 0;
}

/* until the writer has written what it was given */
static void debug_writer_wait(void)
{
	while (debug_writer && debug_write_job)
		usleep(1000);
}

static void debug_writer_start(void)
{
	debug_write_job = 0;
	debug_writer_quit = 0;
	debug_log_second = (char *)malloc(DEBUG_LOG_SIZE);
	debug_log_spare = debug_log_second;
	debug_writer = debug_log_second ? thread_driver->init() : NULL;
	if (debug_writer && !thread_driver->createThread(debug_writer, "Debug writer",
			debug_writer_main, NJEMU_DEBUG_THREAD_PRIORITY, 0x8000)) {
		thread_driver->free(debug_writer);
		debug_writer = NULL;
	}
	if (debug_writer) {
		thread_driver->startThread(debug_writer);
	} else {
		free(debug_log_second);
		debug_log_second = debug_log_spare = NULL;
	}
}

static void debug_writer_stop(void)
{
	if (!debug_writer)
		return;
	debug_writer_wait();
	debug_writer_quit = 1;
	thread_driver->wakeupThread(debug_writer);
	thread_driver->waitThreadEnd(debug_writer);
	thread_driver->deleteThread(debug_writer);
	thread_driver->free(debug_writer);
	debug_writer = NULL;
	/* the static buffer is filled from here on */
	if (debug_log_buf != debug_log_first) {
		memcpy(debug_log_first, debug_log_buf, debug_log_len);
		debug_log_buf = debug_log_first;
	}
	free(debug_log_second);
	debug_log_second = debug_log_spare = NULL;
}

/* the log so far written here, after what the writer was given */
static void debug_log_flush(void)
{
	debug_writer_wait();
	debug_log_append(debug_log_buf, debug_log_len);
	debug_log_len = 0;
}

static void debug_log(const char *fmt, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n >= sizeof(line))
		n = sizeof(line) - 1;
	fputs(line, stdout);
	if (debug_log_len + (size_t)n > DEBUG_LOG_SIZE)
		debug_log_flush();
	memcpy(debug_log_buf + debug_log_len, line, n);
	debug_log_len += n;
}

static uint64_t debug_clock_us(void)
{
	return ticker_driver->currentUs(ticker_data);
}

/* the clock of the core's stage timings and of the recompiler's
   translation time, NULL for none */
static void debug_set_clock(uint64_t (*now_us)(void))
{
	cps3_set_profile_clock(now_us);
#ifdef DRC_SH2
	sh2_drc_clock = now_us;
	sh2_drc_translate_us = 0;
	sh2_drc_translate_blocks = 0;
#endif
}

/* reads the CPU counters; once a read fails they stay off */
static int debug_cpu_read(uint32_t *c)
{
	if (debug_cpu_on && !ticker_driver->readCpuCounters(ticker_data, c))
		debug_cpu_on = 0;
	return debug_cpu_on;
}

static void debug_cpu_add(uint64_t *sum, const uint32_t *from, const uint32_t *to)
{
	int i;

	for (i = 0; i < TICKER_CPU_COUNTERS; i++)
		sum[i] += (uint32_t)(to[i] - from[i]);
}

static void debug_cpu_log(const char *phase, const uint64_t *c)
{
	uint64_t cycles = c[TICKER_CPU_CYCLES] ? c[TICKER_CPU_CYCLES] : 1;
	uint64_t cached = c[TICKER_CPU_CACHED_ACCESSES] ? c[TICKER_CPU_CACHED_ACCESSES] : 1;
	unsigned dmiss = (unsigned)(c[TICKER_CPU_DCACHE_MISSES] * 1000 / cached);

	debug_log("cps3:   cpu %s %u M cycles (stalled on memory %u%%, other %u%%; asleep %u%%), "
		"misses %uk I + %uk D (%u.%u%% of %uk cached accesses), %uk writebacks, %uk uncached\n",
		phase, (unsigned)(c[TICKER_CPU_CYCLES] / 1000000),
		(unsigned)(c[TICKER_CPU_STALL_MEMORY] * 100 / cycles),
		(unsigned)(c[TICKER_CPU_STALL_OTHER] * 100 / cycles),
		(unsigned)(c[TICKER_CPU_SLEEP] * 100 / cycles),
		(unsigned)(c[TICKER_CPU_ICACHE_MISSES] / 1000),
		(unsigned)(c[TICKER_CPU_DCACHE_MISSES] / 1000), dmiss / 10, dmiss % 10,
		(unsigned)(c[TICKER_CPU_CACHED_ACCESSES] / 1000),
		(unsigned)(c[TICKER_CPU_DCACHE_WRITEBACKS] / 1000),
		(unsigned)(c[TICKER_CPU_UNCACHED_ACCESSES] / 1000));
}

/* The clocks the CPU really runs at, from its cycle counters over a busy
   20 ms: ARK's overclock raises the PLL past what scePower reports. */
static void debug_measure_clocks(void)
{
	uint32_t a[TICKER_CPU_COUNTERS], b[TICKER_CPU_COUNTERS];
	uint64_t t0, t1, cpu10;
	uint32_t us;

	debug_cpu_mhz = 0;
	if (!debug_cpu_on || !debug_cpu_read(a))
		return;
	t0 = ticker_driver->currentUs(ticker_data);
	do {
		t1 = ticker_driver->currentUs(ticker_data);
	} while (t1 - t0 < 20000);
	if (!debug_cpu_read(b))
		return;
	us = (uint32_t)(t1 - t0);
	cpu10 = (uint64_t)(uint32_t)(b[TICKER_CPU_CYCLES] - a[TICKER_CPU_CYCLES]) * 10 / us;
	debug_cpu_mhz = (int)((cpu10 + 5) / 10);
	/* the profiler's "system clock" counter runs at the CPU's rate (a
	   PSP-3000 at 454 MHz showed both at 454.2), so it says nothing about
	   the bus */
	debug_log("cps3: CPU clock measured by its cycle counter over %u ms: %u.%u MHz\n",
		(unsigned)(us / 1000), (unsigned)(cpu10 / 10), (unsigned)(cpu10 % 10));
}

static void debug_start_sampling(void)
{
	ticker_sampling_t setup;
	char symbols[PATH_MAX], report[PATH_MAX], title[256];

	debug_sampling = 0;
	if (debug_sample_us <= 0) {
		debug_log("cps3: sampling profiler off\n");
		return;
	}
	if (!ticker_driver->startSampling) {
		debug_log("cps3: sampling profiler unavailable on this platform\n");
		return;
	}
	memset(&setup, 0, sizeof(setup));
	setup.interval_us = (uint32_t)debug_sample_us;
	setup.slow_frame_us = DEBUG_SLOW_FRAME_US;
#ifdef DRC_SH2
	if (cps3_using_drc)
		sh2_drc_get_code_range(&setup.jit_start, &setup.jit_helpers_end, &setup.jit_end);
#endif
	snprintf(symbols, sizeof(symbols), "%sdebug_symbols.txt", launchDir);
	/* one file a game, so playing another does not overwrite it */
	snprintf(report, sizeof(report), "%sdebug_profile_%s.txt", launchDir, game->name);
	snprintf(title, sizeof(title), "%s %s, %s, %s, CPU %d MHz%s", APPNAME_STR,
		njemu_build_id, game->name, debug_device[0] ? debug_device : "unknown device",
		debug_cpu_mhz ? debug_cpu_mhz : (int)power_query_cpu_clock_mhz(),
		debug_cpu_mhz ? " (measured)" : "");
	setup.symbols_path = symbols;
	setup.report_path = report;
	setup.build_id = njemu_build_id;
	setup.title = title;
	debug_sampling = ticker_driver->startSampling(ticker_data, &setup);
	if (debug_sampling)
		debug_log("cps3: sampling profiler every %d us, written to debug_profile_%s.txt\n",
			debug_sample_us, game->name);
	else
		debug_log("cps3: sampling profiler unavailable (it needs ARK or PRO CFW; PPSSPP has none)\n");
}

/* every 600 frames: the log, and with report the profile, to the writer */
static void debug_write_behind(int report)
{
	char *full;

	if (!debug_writer) {
		debug_log_flush();
		if (report && debug_sampling)
			ticker_driver->writeSampleReport(ticker_data);
		return;
	}
	if (debug_write_job)
		return;
	full = debug_log_buf;
	debug_write_buf = full;
	debug_write_len = debug_log_len;
	debug_log_buf = debug_log_spare;
	debug_log_spare = full;
	debug_log_len = 0;
	debug_write_job = (debug_write_len ? DEBUG_WRITE_LOG : 0) |
		(report && debug_sampling ? DEBUG_WRITE_REPORT : 0);
	if (debug_write_job)
		thread_driver->wakeupThread(debug_writer);
}

/* the profile so far, and with stop the end of sampling */
static void debug_sample_report(int stop)
{
	if (!debug_sampling)
		return;
	debug_writer_wait();
	ticker_driver->writeSampleReport(ticker_data);
	if (stop) {
		ticker_driver->stopSampling(ticker_data);
		debug_sampling = 0;
	}
}

static void debug_init(void)
{
	char path[PATH_MAX];
	FILE *f;

	debug_enabled = 0;
	debug_dump_every = 0;
	debug_frame = debug_rendered = debug_last_reads = 0;
	memset(&debug_slow, 0, sizeof(debug_slow));
	debug_last_late = frames_late;
	debug_last_bg_reads = debug_last_bg_used = 0;
	debug_bg_wait_us = 0;
	debug_set_clock(NULL);
	debug_emu_us = debug_render_us = debug_draw_us = debug_upload_us = debug_wait_us = debug_flash_us = 0;
	debug_cpu_on = 0;
	debug_strip_rows = cps3_set_strip_rows(4);
	debug_variant_index = 0;
	debug_resolve_variant = cps3_set_resolve_variant(worker_on ? debug_variants[0] : 0);
	memset(debug_cpu_emu, 0, sizeof(debug_cpu_emu));
	memset(debug_cpu_wait, 0, sizeof(debug_cpu_wait));
	memset(debug_cpu_draw, 0, sizeof(debug_cpu_draw));
	snprintf(path, sizeof(path), "%sdebug_dump.txt", launchDir);
	f = fopen(path, "r");
	if (!f)
		return;
	if (fscanf(f, "%d", &debug_dump_every) != 1 || debug_dump_every < 0)
		debug_dump_every = 0;
	if (fscanf(f, "%d", &debug_sample_us) != 1 || debug_sample_us < 0)
		debug_sample_us = DEBUG_SAMPLE_US;
	if (debug_sample_us > 0 && debug_sample_us < 100)
		debug_sample_us = 100;
	fclose(f);
	debug_enabled = 1;
	if (debug_dump_every) {
		snprintf(path, sizeof(path), "%sframes", launchDir);
		mkdir(path, 0777);
	}
	debug_set_clock(debug_clock_us);
	debug_log("cps3: ---- %s %s\n", APPNAME_STR, njemu_build_id);
	debug_device[0] = '\0';
	if (platform_driver->describeDevice &&
			platform_driver->describeDevice(platform_data, debug_device, sizeof(debug_device)))
		debug_log("cps3: device %s\n", debug_device);
	debug_log("cps3: game %s: %s, %s%s%s\n", game->name, game->fullname, game->year,
		game->parent ? ", clone of " : "", game->parent ? game->parent : "");
	{
		static const char *const vsync_names[] = { "off", "on", "adaptive", "triple buffer" };
#ifdef SH2_TRANSLATOR_O2
		const char *recompiler = "on (translator -O2)";
#else
		const char *recompiler = "on (translator -O3)";
#endif
		debug_log("cps3: recompiler %s, frame skip %s %d, frame limit %d, vsync %s\n",
			cps3_using_drc ? recompiler : "off", option_autoframeskip ? "auto" : "fixed",
			option_frameskip, option_speedlimit,
			option_vsync >= 0 && option_vsync < VSYNC_MODE_COUNT ? vsync_names[option_vsync] : "?");
	}
	debug_log("cps3: clocks as the system reports them: CPU %d MHz, bus %d MHz",
		(int)power_query_cpu_clock_mhz(), (int)power_query_bus_clock_mhz());
	if (power_query_firmware_cpu_clock_mhz() > 0)
		debug_log("; the custom firmware set CPU %d MHz", (int)power_query_firmware_cpu_clock_mhz());
	debug_log("\n");
	debug_log("cps3: frame dump every %d frames (0: none)%s\n", debug_dump_every,
		worker_on ? "; strips shared with the second processor (S)" : "");
	if (media_engine_mode())
		debug_log("cps3: second processor: %s\n", worker_state());
	{
		const cps3_flash_stats_t *fs = cps3_flash_stats();
		debug_log("cps3: graphics flash %u KB, %u KB held in memory%s\n",
			(unsigned)(fs->total_pages * 64), (unsigned)(fs->resident_pages * 64),
			!cps3_flash_is_paged() ? "" : flash_bg >= 0 ?
			" (paged from cache/, background reads)" : " (paged from cache/)");
	}
	{
		uint32_t c[TICKER_CPU_COUNTERS];

		debug_cpu_on = ticker_driver->readCpuCounters != NULL;
		debug_cpu_read(c);
		debug_log("cps3: hardware CPU counters %s\n", debug_cpu_on ? "on" :
			"unavailable (they need kubridge from ARK or PRO CFW; PPSSPP has none)");
	}
	debug_measure_clocks();
	debug_start_sampling();
	debug_writer_start();
	debug_log("cps3: debug files written %s\n", debug_writer ?
		"by a thread of their own" : "between frames");
	debug_log_flush();
	debug_last_us = ticker_driver->currentUs(ticker_data);
	debug_frame_us = debug_last_us;
}

static void debug_dump_frame(void)
{
	char path[PATH_MAX];
	FILE *f;
	int x, y;

	snprintf(path, sizeof(path), "%sframes/f%05u.ppm", launchDir, (unsigned)debug_frame);
	f = fopen(path, "wb");
	if (!f)
		return;
	fprintf(f, "P6\n%d %d\n255\n", frame_width, frame_height);
	for (y = 0; y < frame_height; y++) {
		uint8_t row[CPS3_SCREEN_WIDE_WIDTH * 3];
		for (x = 0; x < frame_width; x++) {
			uint16_t c = last_frame[y * last_frame_pitch + x];
			row[x * 3 + 0] = (c & 0x1f) << 3;
			row[x * 3 + 1] = ((c >> 5) & 0x1f) << 3;
			row[x * 3 + 2] = ((c >> 10) & 0x1f) << 3;
		}
		fwrite(row, 1, frame_width * 3, f);
	}
	fclose(f);
}

static void debug_frame_done(int rendered, uint64_t t0, uint64_t t1, uint64_t t2,
	debug_cost_t start)
{
	uint64_t now = ticker_driver->currentUs(ticker_data);
	uint64_t us = now - debug_frame_us;

	debug_render_us += now - t2;
	debug_frame_us = now;
	if (debug_sampling)
		ticker_driver->sampleFrame(ticker_data, (uint32_t)us, us > DEBUG_PAUSE_US);
	debug_frame++;
	debug_rendered += rendered;
	if (us > DEBUG_SLOW_FRAME_US && us <= DEBUG_PAUSE_US) {
		debug_cost_t cost = debug_cost();
		cost.dma -= start.dma;
		cost.flash -= start.flash;
		cost.drc -= start.drc;
		debug_slow.count++;
		debug_slow.with_dma += cost.dma >= 1000;
		debug_slow.with_flash += cost.flash >= 1000;
		debug_slow.with_drc += cost.drc >= 1000;
		if (us > debug_slow.total) {
			debug_slow.frame = debug_frame;
			debug_slow.total = (unsigned)us;
			debug_slow.emu = (unsigned)(t1 - t0);
			debug_slow.wait = (unsigned)(t2 - t1);
			debug_slow.render = (unsigned)(now - t2);
			debug_slow.cost = cost;
		}
	}
	if (debug_dump_every > 0 && (debug_frame % debug_dump_every) == 0) {
		if (!rendered) {
			uint16_t *fb = ensure_frame_buffer();
			if (fb) {
				cps3_render(fb, 512, &frame_width, &frame_height);
				last_frame = fb;
				last_frame_pitch = 512;
			}
		}
		debug_dump_frame();
	}
	if ((debug_frame % 60) == 0) {
		const cps3_flash_stats_t *fs = cps3_flash_stats();
		uint32_t reads = fs ? fs->page_reads : 0;
		uint32_t bg_reads = fs ? fs->bg_reads : 0, bg_used = fs ? fs->bg_used : 0;
		uint64_t now = ticker_driver->currentUs(ticker_data);

		debug_log("cps3: frame %u, 60 frames in %u ms (%u drawn): emu %u, render %u = draw %u + "
			"upload %u + gpu %u, wait %u, log write %u ms; flash %u page reads in %u ms, "
			"%u in background (%u used, waited %u ms)\n",
			(unsigned)debug_frame, (unsigned)((now - debug_last_us) / 1000),
			(unsigned)debug_rendered,
			(unsigned)(debug_emu_us / 1000), (unsigned)(debug_render_us / 1000),
			(unsigned)(debug_draw_us / 1000), (unsigned)(debug_upload_us / 1000),
			(unsigned)((debug_render_us - debug_draw_us - debug_upload_us) / 1000),
			(unsigned)(debug_wait_us / 1000), (unsigned)(debug_logio_us / 1000),
			(unsigned)(reads - debug_last_reads), (unsigned)(debug_flash_us / 1000),
			(unsigned)(bg_reads - debug_last_bg_reads), (unsigned)(bg_used - debug_last_bg_used),
			(unsigned)(debug_bg_wait_us / 1000));
		if (debug_slow.count) {
			debug_log("cps3:   slow %u (>=1 ms: chardma %u, flash %u, drc %u), worst frame %u: "
				"%u us, emu %u, wait %u, render %u, chardma %u, flash %u, drc %u us\n",
				debug_slow.count, debug_slow.with_dma, debug_slow.with_flash, debug_slow.with_drc,
				debug_slow.frame, debug_slow.total, debug_slow.emu, debug_slow.wait, debug_slow.render,
				debug_slow.cost.dma, debug_slow.cost.flash, debug_slow.cost.drc);
			memset(&debug_slow, 0, sizeof(debug_slow));
		}
		if (frames_late != debug_last_late) {
			debug_log("cps3:   shown late, after the refresh they were due for: %u frames\n",
				(unsigned)(frames_late - debug_last_late));
			debug_last_late = frames_late;
		}
		debug_log("cps3:   draw (strips of %d lines, resolve %c%s) = clear %u + tilemaps %u + "
			"sprites %u + resolve %u + text %u ms%s%s\n", debug_strip_rows,
			debug_resolve_variant >= 0 && debug_resolve_variant < 3 ? "AMS"[debug_resolve_variant] : '?',
			debug_split_note(),
			(unsigned)(cps3_profile.clear_us / 1000), (unsigned)(cps3_profile.tilemap_us / 1000),
			(unsigned)(cps3_profile.sprite_us / 1000), (unsigned)(cps3_profile.resolve_us / 1000),
			(unsigned)(cps3_profile.text_us / 1000), debug_text_note(), debug_zoom_note());
		debug_log("cps3:   emu = sh2 %u (chardma %u%s + paldma %u + sprdma %u) ms; sound thread %u ms\n",
			(unsigned)(cps3_profile.sh2_us / 1000), (unsigned)(cps3_profile.chardma_us / 1000),
			debug_dma_note(),
			(unsigned)(cps3_profile.paldma_us / 1000), (unsigned)(cps3_profile.sprdma_us / 1000),
			(unsigned)(debug_sound_us / 1000));
		if (cps3_profile.chardma_alt)
			debug_log("cps3:   8bpp DMA: %u bytes, worker decoded %u normal bytes in those lists\n",
				(unsigned)cps3_profile.chardma_alt, (unsigned)cps3_profile.chardma_mixed_worker);
#ifdef DRC_SH2
		/* part of sh2 above */
		if (sh2_drc_translate_blocks)
			debug_log("cps3:   recompiler: %u blocks translated in %u ms (%u us a block)\n",
				(unsigned)sh2_drc_translate_blocks, (unsigned)(sh2_drc_translate_us / 1000),
				(unsigned)(sh2_drc_translate_us / sh2_drc_translate_blocks));
		sh2_drc_translate_us = 0;
		sh2_drc_translate_blocks = 0;
		if (debug_ahead_blocks)
			debug_log("cps3:   recompiler ahead: %u blocks translated in %u ms of the wait, %u listed left\n",
				(unsigned)debug_ahead_blocks, (unsigned)(debug_ahead_us / 1000),
				(unsigned)cps3_drc_ahead_left());
		debug_ahead_blocks = 0;
		debug_ahead_us = 0;
#endif
		if (debug_cpu_on) {
			debug_cpu_log("emu", debug_cpu_emu);
			debug_cpu_log("draw", debug_cpu_draw);
			debug_cpu_log("wait", debug_cpu_wait);
		}
		memset(debug_cpu_emu, 0, sizeof(debug_cpu_emu));
		memset(debug_cpu_wait, 0, sizeof(debug_cpu_wait));
		memset(debug_cpu_draw, 0, sizeof(debug_cpu_draw));
		memset(&cps3_profile, 0, sizeof(cps3_profile));
		debug_sound_us = 0;
#ifdef DRC_SH2
		if ((debug_frame % 600) == 0) {
			int cu = 0, cs = 0, b = 0, bm = 0, e = 0, em = 0;
			sh2_drc_get_stats(0, &cu, &cs, &b, &bm, &e, &em);
			debug_log("cps3:   drc code %d/%d KB, blocks %d/%d, entries %d/%d\n",
				cu >> 10, cs >> 10, b, bm, e, em);
		}
#endif
		if ((debug_frame % 600) == 0 && cps3_flash_is_paged()) {
			const cps3_flash_stats_t *fs = cps3_flash_stats();
			debug_log("cps3:   graphics flash: %u of %u KB held for the sound chip, "
				"%u startup pages read (%u used), %u evictions\n",
				(unsigned)(fs->sound_locked * 64), (unsigned)(fs->resident_pages * 64),
				(unsigned)fs->planned_reads, (unsigned)fs->planned_used, (unsigned)fs->evictions);
		}
		debug_last_reads = reads;
		debug_last_bg_reads = bg_reads;
		debug_last_bg_used = bg_used;
		debug_bg_wait_us = 0;
		debug_emu_us = debug_render_us = debug_draw_us = debug_upload_us = debug_wait_us = debug_flash_us = 0;
		debug_logio_us = 0;
		debug_rendered = 0;
		if ((debug_frame % 600) == 0 && worker_on) {
			debug_variant_index = (debug_variant_index + 1) % DEBUG_VARIANTS;
			debug_resolve_variant = cps3_set_resolve_variant(debug_variants[debug_variant_index]);
		}
		if (worker_on && worker_state() != worker_logged) {
			worker_logged = worker_state();
			debug_log("cps3:   second processor: %s\n", worker_logged);
		}
		if ((debug_frame % 600) == 0) {
			/* counted in the next interval's "log write" */
			uint64_t t0 = ticker_driver->currentUs(ticker_data);
			debug_write_behind((debug_frame % 1800) == 0);
			debug_logio_us = ticker_driver->currentUs(ticker_data) - t0;
		}
		debug_last_us = ticker_driver->currentUs(ticker_data);
	}
}


/******************************************************************************
	Main loop
******************************************************************************/

/******************************************************************************
	Recompiler warm-up
******************************************************************************/

/* cache/<set>.drc: the blocks the recompiler translated in earlier sessions
   (cps3_drc_blocks()), translated again ahead of need after each start or
   reset, so that code the game ran before is not translated in the middle
   of a scene; saved when the session added to it. They are translated in
   the time a frame would wait for the display (drc_ahead()), not all before
   the first frame, which took about 2 s on a PSP-3000 at 454 MHz. Until a
   session saved one, the list made on a PC that ships as
   cache/<set>.seed.drc is used: copying a release over the folder then
   leaves the lists the PSP made alone. */
static uint32_t *drc_list;
static uint32_t drc_list_loaded;
static uint32_t drc_list_saved;         /* blocks in cache/<set>.drc */

static void drc_list_path(char *path, size_t size, const char *suffix)
{
	snprintf(path, size, "%scache/%s%s.drc", launchDir, game->name, suffix);
}

static void drc_list_load(void)
{
	char path[PATH_MAX];
	uint32_t seeded;

	drc_list_loaded = drc_list_saved = 0;
	if (!cps3_using_drc)
		return;
	if (!drc_list)
		drc_list = malloc(CPS3_DRC_LIST_MAX * sizeof(*drc_list));
	if (!drc_list)
		return;
	files_begin();
	drc_list_path(path, sizeof(path), "");
	drc_list_loaded = cps3_drc_list_load(path, game->name, drc_list, CPS3_DRC_LIST_MAX);
	drc_list_path(path, sizeof(path), ".seed");
	seeded = cps3_drc_list_seed(path, game->name, drc_list, CPS3_DRC_LIST_MAX, drc_list_loaded);
	files_end();
	if (seeded) {
		if (debug_enabled && drc_list_loaded)
			debug_log("cps3: recompiler: boot addresses differ, ignoring %u blocks in cache/%s.drc\n",
				(unsigned)drc_list_loaded, game->name);
		drc_list_loaded = seeded;
	} else
		drc_list_saved = drc_list_loaded;
	if (debug_enabled)
		debug_log("cps3: recompiler: %u blocks listed in cache/%s%s.drc\n",
			(unsigned)drc_list_loaded, game->name, seeded ? ".seed" : "");
}

/* Translating ahead after the next frame was emulated, until
   DRC_AHEAD_UNTIL_US after the last flip: a block takes 0.2 to 3.3 ms
   (PSP-3000, 454 MHz), so the frame still flips in time. The list starts
   with the code the game runs first, which is translated before the first
   frame for DRC_BOOT_US (left to the first frames, it made their second
   120-170 ms late). */
#define DRC_AHEAD_UNTIL_US 11000
#define DRC_BOOT_US        100000
static int drc_ahead_on;
static uint64_t frame_flip_us;          /* when update_screen() returned */
static uint32_t drc_ahead_total;
static uint64_t drc_ahead_total_us;

static void drc_warm_up(void)
{
	drc_ahead_on = 0;
	if (!drc_list_loaded)
		return;
	cps3_drc_ahead_begin(drc_list, drc_list_loaded);
	drc_ahead_on = 1;
	drc_ahead_total = 0;
	drc_ahead_total_us = 0;
	frame_flip_us = ticker_driver->currentUs(ticker_data);
	{
		uint64_t t0 = frame_flip_us, now = t0;
		uint32_t n = 0;

		while (now - t0 < DRC_BOOT_US) {
			if (!cps3_drc_ahead()) {
				drc_ahead_on = 0;
				break;
			}
			n++;
			now = ticker_driver->currentUs(ticker_data);
		}
		drc_ahead_total = n;
		drc_ahead_total_us = now - t0;
		if (debug_enabled) {
			debug_log("cps3: recompiler warm-up: %u blocks translated before the first frame in %u ms\n",
				(unsigned)n, (unsigned)((now - t0) / 1000));
			/* not part of the first second's timing */
			debug_last_us = ticker_driver->currentUs(ticker_data);
			debug_frame_us = debug_last_us;
#ifdef DRC_SH2
			sh2_drc_translate_us = 0;
			sh2_drc_translate_blocks = 0;
#endif
		}
		frame_flip_us = ticker_driver->currentUs(ticker_data);
	}
}

static void drc_ahead(void)
{
	uint64_t t0, now;
	uint32_t n = 0;
#ifdef DRC_SH2
	uint64_t us0 = sh2_drc_translate_us;
	uint32_t b0 = sh2_drc_translate_blocks;
#endif

	if (!drc_ahead_on)
		return;
	t0 = now = ticker_driver->currentUs(ticker_data);
	while (now - frame_flip_us < DRC_AHEAD_UNTIL_US) {
		if (!cps3_drc_ahead()) {
			drc_ahead_on = 0;
			break;
		}
		n++;
		now = ticker_driver->currentUs(ticker_data);
	}
#ifdef DRC_SH2
	/* not the emulation's translation time */
	sh2_drc_translate_us = us0;
	sh2_drc_translate_blocks = b0;
#endif
	drc_ahead_total += n;
	drc_ahead_total_us += now - t0;
	if (debug_enabled) {
		debug_ahead_blocks += n;
		debug_ahead_us += now - t0;
		if (!drc_ahead_on)
			debug_log("cps3: recompiler warm-up: %u of %u listed blocks translated ahead in %u ms, done in frame %u\n",
				(unsigned)drc_ahead_total, (unsigned)drc_list_loaded,
				(unsigned)(drc_ahead_total_us / 1000), (unsigned)debug_frame);
	}
}

/* cache/<set>.drc written if the session translated blocks it does not
   list yet: when the menu opens and when the game is left, also with
   HOME */
static void drc_list_store(void)
{
	char path[PATH_MAX];
	uint32_t count = 0;
	int ok;

	if (!cps3_using_drc || !game)
		return;
	cps3_drc_blocks(&count);
	if (count <= drc_list_saved)
		return;
	drc_list_path(path, sizeof(path), "");
	files_begin();
	ok = cps3_drc_list_save(path, game->name);
	if (ok)
		drc_list_saved = count;
	else
		remove(path);
	files_end();
	if (debug_enabled)
		debug_log("cps3: recompiler: %u blocks listed for the next session in cache/%s.drc%s\n",
			(unsigned)count, game->name, ok ? "" : " (could not write it)");
}

static void drc_list_free(void)
{
	drc_ahead_on = 0;
	free(drc_list);
	drc_list = NULL;
	drc_list_loaded = 0;
	drc_list_saved = 0;
}

/* The personal page order takes precedence over the optional seed. */
static void flash_plan_load(void)
{
	char path[PATH_MAX];
	uint32_t n;

	files_begin();
	snprintf(path, sizeof(path), "%scache/%s.pages", launchDir, game->name);
	n = cps3_flash_plan_load(path);
	if (!n) {
		snprintf(path, sizeof(path), "%scache/%s.seed.pages", launchDir, game->name);
		n = cps3_flash_plan_load(path);
	}
	files_end();
	if (debug_enabled)
		debug_log("cps3: graphics flash: %u startup page hints%s%s\n",
			(unsigned)n, n ? " in " : "", n ? path : "");
}

static void flash_plan_save(void)
{
	char path[PATH_MAX];
	int n;

	snprintf(path, sizeof(path), "%scache/%s.pages", launchDir, game->name);
	n = cps3_flash_plan_save(path);
	if (debug_enabled && n < 0)
		debug_log("cps3: could not write %s\n", path);
	if (debug_enabled && n > 0)
		debug_log("cps3: graphics flash: %d page hints saved in %s\n", n, path);
}

static int cps3_drv_init(void)
{
	cps3_config_t cfg;
	uint32_t user_size;
	void *reserve = NULL;
	int ok;

	msg_screen_clear();	/* a start that failed leaves its lines */
	loading_since = sleep_count;
	game = cps3_find_game(game_name);
	if (!game) {
		fatalerror("%s: not a supported CPS3 game", game_name);
		return 0;
	}
	strcpy(parent_name, game->parent ? game->parent : "");
	/* not without the Memory Stick: the game would begin with the default
	   settings, and keep them */
	ok = files_begin();
	if (ok)
		load_gamecfg(game_name);
	files_end();
	if (!ok) {
		fatalerror("CPS3: cannot read the Memory Stick");
		return 0;
	}

	memset(&cfg, 0, sizeof(cfg));
#if defined(NJEMU_CPS3_INTERPRETER)
	cfg.use_drc = 0;
#else
	cfg.use_drc = getenv("CPS3_INTERPRETER") == NULL;
#endif

	user_size = cps3_game_user_size(game);
	if (flash_should_page(user_size)) {
		if (!open_flash_image(user_size))
			return 0;
		cfg.user_paged = 1;
		cfg.user_pinned_bytes = 0;     /* sound pages are locked on demand */
		cfg.user_cache_bytes = flash_cache_budget(user_size);
		cfg.user_read = flash_read;
		if (flash_bg >= 0) {
			cfg.user_read_start = flash_read_start;
			cfg.user_read_finish = flash_read_finish;
		}
		reserve = malloc(CPS3_MEMORY_SLACK_BYTES);
	}
	ok = cps3_init(game, &cfg);
	cps3_using_drc = cfg.use_drc;
	free(reserve);
	if (!ok) {
		error_memory("CPS3");
		return 0;
	}
	cps3_set_color_converter(color_conv);

	msg_printf("Loading %s\n", game->fullname);
	if (!load_roms())
		return 0;
	if (!cps3_finish_load()) {
		fatalerror("CPS3: SH-2 initialisation failed");
		return 0;
	}
	nvram_load();
	/* (the Memory Stick was not back in time: the scores are not lost for
	   this game if it is loaded again) */
	if (nvram_unread && loading_interrupted())
		return 0;
	cps3_reset();
	start_worker();
	debug_init();
	drc_list_load();

	/* Only allocate the 256 KB fallback frame buffer when the backend cannot
	   render directly into its texture (on PSP lockDirectTexture is used, so
	   the saved 256 KB goes to the paged graphics flash pool below). */
	if (!video_driver->lockDirectTexture && !ensure_frame_buffer()) {
		error_memory("frame buffer");
		return 0;
	}
	/* the flash pool takes what loading needed and the rest of the
	   reserve, keeping what the front end may still allocate */
	if (debug_enabled)
		debug_log("cps3: program flash: %u KB held in memory\n",
			(unsigned)(cps3_program_held() >> 10));
	if (cps3_flash_is_paged()) {
		uint32_t added = cps3_flash_grow(CPS3_KEEP_FREE_BYTES);

		if (debug_enabled && added)
			debug_log("cps3: graphics flash: %u KB more held in memory once loaded\n",
				(unsigned)(added * 64));
		if (flash_bg >= 0)
			flash_plan_load();
	}
	if (debug_enabled)
		debug_log("cps3: memory: largest free block %u KB after loading\n",
			(unsigned)debug_largest_free_kb());
	msg_printf("Done.\n");
	video_driver->clearScreen(video_data);
	return 1;
}

static void cps3_drv_exit(int loaded)
{
	/* a sleep comes before all of the saves or after them, not in the middle
	   of a file */
	files_begin();
	/* game is selected before its ROMs and saved state are loaded. */
	if (loaded) {
		/* first: they matter most if there is hardly any room */
		save_scores_and_settings();
		drc_list_store();
	}
	drc_list_free();
	if (loaded && flash_bg >= 0)
		flash_plan_save();
	debug_sample_report(1);
	debug_log_flush();
	debug_writer_stop();
	debug_enabled = 0;
	debug_set_clock(NULL);
	video_driver->clearScreen(video_data);
	files_end();
	/* only now: the power switch is locked for as long as the second
	   processor is ours */
	if (worker_on)
		stop_worker();
	cps3_exit();
	close_flash_image();
	free(frame_buffer);
	frame_buffer = NULL;
	game = NULL;
}

static void cps3_run(void)
{
	while (Loop >= LOOP_RESET) {
		video_driver->clearScreen(video_data);
		Loop = LOOP_EXEC;
		autoframeskip_reset();
		cps3_reset();
		sound_reset();
		/* after the reset, which empties the recompiler's cache */
		drc_warm_up();

		while (Loop == LOOP_EXEC) {
			if (Sleep) {
				finish_pending_frame();
				wait_for_sleep();
				/* the first background read after a sleep may fail */
				flash_bg_failed = 0;
				autoframeskip_reset();
			}

			update_inputs();
			if (getenv("CPS3_TRACE_FRAMES"))
				fprintf(stderr, "frame %u pc %08x\n", (unsigned)cps3_stats.frames,
					(unsigned)cps3_debug_pc());
			if (debug_enabled) {
				uint32_t c[4][TICKER_CPU_COUNTERS] = {{0}};
				debug_cost_t start = debug_cost();
				int cpu = debug_cpu_read(c[0]);
				uint64_t t0 = ticker_driver->currentUs(ticker_data), t1, t2;
				int rendered;
				cps3_run_frame();
				t1 = ticker_driver->currentUs(ticker_data);
				if (cpu)
					debug_cpu_read(c[1]);
				drc_ahead();
				finish_pending_frame();
				if (cpu)
					debug_cpu_read(c[2]);
				t2 = ticker_driver->currentUs(ticker_data);
				frame_flip_us = t2;
				rendered = !skip_this_frame();
				if (rendered)
					present_frame();
				if (cpu && debug_cpu_read(c[3])) {
					debug_cpu_add(debug_cpu_emu, c[0], c[1]);
					debug_cpu_add(debug_cpu_wait, c[1], c[2]);
					debug_cpu_add(debug_cpu_draw, c[2], c[3]);
				}
				debug_emu_us += t1 - t0;
				debug_wait_us += t2 - t1;
				debug_frame_done(rendered, t0, t1, t2, start);
			} else {
				cps3_run_frame();
				drc_ahead();
				finish_pending_frame();
				if (drc_ahead_on)
					frame_flip_us = ticker_driver->currentUs(ticker_data);
				if (!skip_this_frame())
					present_frame();
			}
			frame_pending = 1;
			worker_frame();
		}

		/* a frame still pending here is dropped: the loop is being left */
		frame_pending = 0;
		video_driver->clearScreen(video_data);
		sound_mute(1);
	}
}

void cps3_main(void)
{
	Loop = LOOP_RESET;

	while (Loop >= LOOP_RESTART) {
		int loaded, chosen;

		Loop = LOOP_EXEC;
		fatal_error = 0;
		video_driver->clearScreen(video_data);

		loaded = cps3_drv_init();
		if (loaded) {
			if (sound_init()) {
				if (emu_test_exit_after_init())
					Loop = LOOP_EXIT;
				else
					cps3_run();
				sound_exit();
			}
		}
		chosen = Loop;
		cps3_drv_exit(loaded);
		show_fatal_error();
		/* a message that something could not be saved does not change what
		   the player chose, only HOME does */
		if (Loop != LOOP_EXIT)
			Loop = chosen;
	}
}
