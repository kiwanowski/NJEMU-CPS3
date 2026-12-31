/******************************************************************************

	cps3_headless.c

	Desktop test harness for the CPS-3 core: loads a ROM set from extracted
	directories, runs frames with the interpreter or the recompiler, dumps
	frames (PPM), audio (WAV) and timing statistics.

	usage: cps3_headless [options] <game> <romdir> [romdir...]
	  -f N        frames to run (default 600)
	  -i          interpreter (default: recompiler)
	  -d K        dump every K-th frame as PPM into -o directory
	  -o DIR      output directory (default .)
	  -w FILE     write audio to a WAV file (48 kHz)
	  -p SCRIPT   input script "frame:word:hexmask[,...]" setting cps3_input[word]
	              (word 1 bit 8 = P1 coin, bit 12 = P1 start; word 0 bit 4 = LP)
	  -c HASH     print a per-frame hash of the frame buffer
	  -P PIN:POOL page the graphics/sound flash: PIN MB resident from 0,
	              POOL MB LRU cache (exercises the PSP memory path); background
	              reads are simulated unless CPS3_NO_BG_READS is set
	  -v          verbose core logging

******************************************************************************/

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "cps3/cps3.h"
#include "cpu/sh2/compiler.h"

extern uint32_t cps3_sound_addr_min, cps3_sound_addr_max;

static uint8_t *flash_image;

static int image_read(void *ctx, uint32_t offset, void *dst, uint32_t size)
{
	(void)ctx;
	memcpy(dst, flash_image + offset, size);
	return 1;
}

/* background reads for -P, deterministic: a read completes on the second
   poll (or at once when waited for), and the data only lands then, so a
   page used before its read was collected would show up as wrong pixels */
static struct {
	uint32_t offset, size;
	void *dst;
	int pending, polls;
} bg_read;

static int image_read_start(void *ctx, uint32_t offset, void *dst, uint32_t size)
{
	(void)ctx;
	if (bg_read.pending)
		return 0;
	bg_read.offset = offset;
	bg_read.size = size;
	bg_read.dst = dst;
	bg_read.pending = 1;
	bg_read.polls = 0;
	memset(dst, 0xa5, size);   /* garbage until the read completes */
	return 1;
}

static int image_read_finish(void *ctx, int wait)
{
	(void)ctx;
	if (!bg_read.pending)
		return -1;
	if (!wait && ++bg_read.polls < 2)
		return 0;
	memcpy(bg_read.dst, flash_image + bg_read.offset, bg_read.size);
	bg_read.pending = 0;
	return 1;
}

static double now_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static uint8_t *load_file(const char *path, uint32_t *size)
{
	FILE *f = fopen(path, "rb");
	uint8_t *buf;
	long len;

	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	len = ftell(f);
	fseek(f, 0, SEEK_SET);
	buf = malloc(len ? len : 1);
	if (buf && fread(buf, 1, len, f) != (size_t)len) {
		free(buf);
		buf = NULL;
	}
	fclose(f);
	*size = (uint32_t)len;
	return buf;
}

/* search name in dir and its immediate subdirectories */
static uint8_t *find_rom(char **dirs, int ndirs, const char *name, uint32_t *size)
{
	char path[1024];
	int d;

	for (d = 0; d < ndirs; d++) {
		DIR *dir;
		struct dirent *e;
		uint8_t *p;

		snprintf(path, sizeof(path), "%s/%s", dirs[d], name);
		if ((p = load_file(path, size)) != NULL)
			return p;
		dir = opendir(dirs[d]);
		if (!dir)
			continue;
		while ((e = readdir(dir)) != NULL) {
			if (e->d_name[0] == '.')
				continue;
			snprintf(path, sizeof(path), "%s/%s/%s", dirs[d], e->d_name, name);
			if ((p = load_file(path, size)) != NULL) {
				closedir(dir);
				return p;
			}
		}
		closedir(dir);
	}
	return NULL;
}

/* as in the set's table */
static uint32_t crc32_of(const uint8_t *p, uint32_t size)
{
	static uint32_t table[256];
	uint32_t c, i, k;

	for (i = 0; i < 256; i++) {
		for (c = i, k = 0; k < 8; k++)
			c = c & 1 ? c >> 1 ^ 0xedb88320 : c >> 1;
		table[i] = c;
	}
	for (c = 0xffffffff, i = 0; i < size; i++)
		c = table[(c ^ p[i]) & 0xff] ^ c >> 8;
	return ~c;
}

static void write_ppm(const char *path, const uint16_t *fb, int pitch, int w, int h)
{
	FILE *f = fopen(path, "wb");
	int x, y;

	if (!f)
		return;
	fprintf(f, "P6\n%d %d\n255\n", w, h);
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			uint16_t c = fb[y * pitch + x];
			uint8_t rgb[3];
			rgb[0] = (c & 0x1f) << 3;
			rgb[1] = ((c >> 5) & 0x1f) << 3;
			rgb[2] = ((c >> 10) & 0x1f) << 3;
			fwrite(rgb, 1, 3, f);
		}
	}
	fclose(f);
}

static void wav_header(FILE *f, uint32_t samples, int rate)
{
	uint32_t data = samples * 4, v;
	uint16_t s;

	fwrite("RIFF", 1, 4, f); v = 36 + data; fwrite(&v, 4, 1, f);
	fwrite("WAVEfmt ", 1, 8, f); v = 16; fwrite(&v, 4, 1, f);
	s = 1; fwrite(&s, 2, 1, f); s = 2; fwrite(&s, 2, 1, f);
	v = rate; fwrite(&v, 4, 1, f); v = rate * 4; fwrite(&v, 4, 1, f);
	s = 4; fwrite(&s, 2, 1, f); s = 16; fwrite(&s, 2, 1, f);
	fwrite("data", 1, 4, f); fwrite(&data, 4, 1, f);
}

int main(int argc, char **argv)
{
	int frames = 600, use_drc = 1, dump_every = 0, hash = 0, i, arg = 1;
	const char *outdir = ".", *wavpath = NULL, *script = NULL;
	const cps3_game_t *game;
	cps3_config_t cfg;
	static uint16_t fb[512 * 256];
	static int16_t audio[2048 * 2];
	FILE *wav = NULL;
	uint32_t wav_samples = 0;
	double t0, t_emu = 0, t_render = 0, t_sound = 0;
	int rate = 48000, drc_ahead_per_frame = 0;
	uint32_t drc_ahead_done = 0;
	int pin_mb = -1, pool_mb = 0;
	double sample_acc = 0;

	while (arg < argc && argv[arg][0] == '-') {
		const char *o = argv[arg++];
		if (!strcmp(o, "-f") && arg < argc) frames = atoi(argv[arg++]);
		else if (!strcmp(o, "-i")) use_drc = 0;
		else if (!strcmp(o, "-d") && arg < argc) dump_every = atoi(argv[arg++]);
		else if (!strcmp(o, "-o") && arg < argc) outdir = argv[arg++];
		else if (!strcmp(o, "-w") && arg < argc) wavpath = argv[arg++];
		else if (!strcmp(o, "-p") && arg < argc) script = argv[arg++];
		else if (!strcmp(o, "-c")) hash = 1;
		else if (!strcmp(o, "-v")) cps3_log_level = 2;
		else if (!strcmp(o, "-P") && arg < argc) { sscanf(argv[arg++], "%d:%d", &pin_mb, &pool_mb); }
		else { fprintf(stderr, "unknown option %s\n", o); return 1; }
	}
	if (argc - arg < 2) {
		fprintf(stderr, "usage: %s [options] <game> <romdir> [romdir...]\n", argv[0]);
		return 1;
	}

	game = cps3_find_game(argv[arg]);
	if (!game) {
		fprintf(stderr, "unknown game %s\n", argv[arg]);
		return 1;
	}

	memset(&cfg, 0, sizeof(cfg));
	cfg.use_drc = use_drc;
	if (pin_mb >= 0) {
		cfg.user_paged = 1;
		cfg.user_pinned_bytes = (uint32_t)pin_mb << 20;
		cfg.user_cache_bytes = (uint32_t)pool_mb << 20;
		cfg.user_read = image_read;
		if (!getenv("CPS3_NO_BG_READS")) {
			cfg.user_read_start = image_read_start;
			cfg.user_read_finish = image_read_finish;
		}
	}
	if (!cps3_init(game, &cfg)) {
		fprintf(stderr, "cps3_init failed\n");
		return 1;
	}

	t0 = now_sec();
	for (i = 0; i < game->rom_count; i++) {
		uint32_t size;
		uint8_t *data = find_rom(argv + arg + 1, argc - arg - 1, game->roms[i].name, &size);
		if (!data) {
			fprintf(stderr, "missing ROM %s\n", game->roms[i].name);
			return 1;
		}
		if (size != game->roms[i].size)
			fprintf(stderr, "warning: %s size %u, expected %u\n", game->roms[i].name, size, game->roms[i].size);
		else if (crc32_of(data, size) != game->roms[i].crc)	/* sets share names */
			fprintf(stderr, "warning: %s is another set's file\n", game->roms[i].name);
		if (size > game->roms[i].size)
			size = game->roms[i].size;
		if (pin_mb >= 0 && game->roms[i].type == CPS3_ROM_GFX) {
			cps3_rom_layout_t l;
			uint32_t k;
			if (!flash_image)
				flash_image = calloc(1, cps3_user_size());
			cps3_rom_layout(i, &l);
			for (k = 0; k < size; k++)
				flash_image[l.offset + k * l.stride] = data[k];
		} else {
			cps3_rom_place(i, data, size);
		}
		free(data);
	}
	if (!cps3_finish_load()) {
		fprintf(stderr, "cps3_finish_load failed\n");
		return 1;
	}
	printf("%s: loaded in %.2fs, %s\n", game->name, now_sec() - t0, use_drc ? "recompiler" : "interpreter");
	/* CPS3_FLASH_GROW=1: the flash pool grown once loaded, as the PSP
	   front end does (on the host: to every page) */
	if (getenv("CPS3_FLASH_GROW") && cps3_flash_is_paged())
		fprintf(stderr, "flash pool: %u pages added\n", (unsigned)cps3_flash_grow(1u << 20));
	if (getenv("CPS3_FLASH_PLAN"))
		fprintf(stderr, "flash hints: %u loaded\n",
			(unsigned)cps3_flash_plan_load(getenv("CPS3_FLASH_PLAN")));
	/* CPS3_DRC_LIST=file: blocks translated before the first frame from
	   it, and this run's list saved to it at the end (recompiler warm-up);
	   with CPS3_DRC_AHEAD=n, n of them after each frame instead (as the
	   PSP translates them in the time it waits for the display) */
	if (getenv("CPS3_DRC_LIST")) {
		static uint32_t pcs[CPS3_DRC_LIST_MAX];
		uint32_t n = cps3_drc_list_load(getenv("CPS3_DRC_LIST"), game->name, pcs, CPS3_DRC_LIST_MAX);

		if (getenv("CPS3_DRC_SEED")) {
			uint32_t seeded = cps3_drc_list_seed(getenv("CPS3_DRC_SEED"), game->name,
				pcs, CPS3_DRC_LIST_MAX, n);
			if (seeded) {
				fprintf(stderr, "drc list: using seed instead of %u saved blocks\n", (unsigned)n);
				n = seeded;
			}
		}
		if (getenv("CPS3_DRC_AHEAD")) {
			drc_ahead_per_frame = atoi(getenv("CPS3_DRC_AHEAD"));
			cps3_drc_ahead_begin(pcs, n);
			fprintf(stderr, "drc list: %u blocks, %d a frame translated ahead\n",
				(unsigned)n, drc_ahead_per_frame);
		} else {
			uint32_t done = cps3_drc_pretranslate(pcs, n);
			fprintf(stderr, "drc list: %u blocks, %u translated ahead\n", (unsigned)n, (unsigned)done);
		}
	}

	if (wavpath) {
		wav = fopen(wavpath, "wb");
		if (wav)
			wav_header(wav, 0, rate);
	}

	for (i = 0; i < frames; i++) {
		int w = 0, h = 0, n;
		double t;

		if (script) {
			const char *p = script;
			/* entries: frame:word:hexmask */
			while (*p) {
				int fr = atoi(p), word;
				const char *c = strchr(p, ':'), *c2;
				if (!c) break;
				word = atoi(c + 1) & 3;
				c2 = strchr(c + 1, ':');
				if (!c2) break;
				if (fr == i)
					cps3_input[word] = (uint16_t)strtoul(c2 + 1, NULL, 16);
				p = strchr(c2, ',');
				if (!p) break;
				p++;
			}
		}

		t = now_sec();
		cps3_run_frame();
		t_emu += now_sec() - t;
		for (n = 0; n < drc_ahead_per_frame && cps3_drc_ahead(); n++)
			drc_ahead_done++;

		t = now_sec();
		cps3_render(fb, 512, &w, &h);
		t_render += now_sec() - t;

		sample_acc += rate / CPS3_FPS;
		n = (int)sample_acc;
		sample_acc -= n;
		t = now_sec();
		cps3_sound_render(audio, n, rate);
		t_sound += now_sec() - t;
		if (wav) {
			fwrite(audio, 4, n, wav);
			wav_samples += n;
		}

		if (hash) {
			uint32_t hv = 2166136261u;
			int k;
			for (k = 0; k < 512 * h; k++)
				hv = (hv ^ fb[k]) * 16777619u;
			printf("frame %d hash %08x\n", i, hv);
		}
		if (dump_every && (i % dump_every) == dump_every - 1) {
			char path[1024];
			snprintf(path, sizeof(path), "%s/f%05d.ppm", outdir, i + 1);
			write_ppm(path, fb, 512, w, h);
		}
		if ((i % 60) == 59) {
			printf("frame %5d: run %7u idle %7u cyc, chardma %u pal %u | emu %.2fms render %.2fms snd %.2fms /frame\n",
				i + 1, cps3_stats.sh2_cycles_run, cps3_stats.sh2_cycles_idle,
				cps3_stats.char_dma_bytes, cps3_stats.pal_dma_count,
				t_emu * 1000 / (i + 1), t_render * 1000 / (i + 1), t_sound * 1000 / (i + 1));
			fflush(stdout);
		}
	}

	if (wav) {
		fseek(wav, 0, SEEK_SET);
		wav_header(wav, wav_samples, rate);
		fclose(wav);
	}
	printf("total: emu %.3fs render %.3fs sound %.3fs for %d frames (%.1f fps emu-only)\n",
		t_emu, t_render, t_sound, frames, frames / (t_emu > 0 ? t_emu : 1));
	printf("sound sample range: %08x-%08x\n", cps3_sound_addr_min, cps3_sound_addr_max);
	printf("program flash: %u KB held\n", (unsigned)(cps3_program_held() >> 10));
	if (cps3_flash_is_paged()) {
		const cps3_flash_stats_t *fs = cps3_flash_stats();
		printf("flash paging: %u faults, %u evictions, %u page reads (%.1f MB), %u sound pins\n",
			fs->faults, fs->evictions, fs->page_reads, fs->bytes_read / 1048576.0, fs->sound_pins);
		printf("background reads: %u done, %u used, %u waited for, %u failures\n",
			fs->bg_reads, fs->bg_used, fs->bg_waits, fs->bg_failures);
		printf("startup pages: %u read, %u used\n", fs->planned_reads, fs->planned_used);
		if (getenv("CPS3_FLASH_RECORD"))
			fprintf(stderr, "flash hints: %d saved\n",
				cps3_flash_plan_save(getenv("CPS3_FLASH_RECORD")));
	}
	printf("renderer: text after the resolve in %u frames, zoomed frames %u in strips and %u full-screen; "
		"character DMA %u KB decoded (%u KB by the second processor), %u KB already in place\n",
		(unsigned)cps3_profile.text_over_frames, (unsigned)cps3_profile.zoom_strip_frames,
		(unsigned)cps3_profile.zoom_full_frames, (unsigned)(cps3_profile.chardma_decoded >> 10),
		(unsigned)(cps3_profile.chardma_worker >> 10), (unsigned)(cps3_profile.chardma_skipped >> 10));
	if (cps3_profile.chardma_alt)
		printf("8bpp DMA: %u bytes, worker decoded %u normal bytes in those lists\n",
			(unsigned)cps3_profile.chardma_alt, (unsigned)cps3_profile.chardma_mixed_worker);
	if (use_drc) {
		int t;
		for (t = 0; t < 2; t++) {
			int cu, cs, b, bm, e, em;
			sh2_drc_get_stats(t, &cu, &cs, &b, &bm, &e, &em);
			printf("drc tcache %d: code %d/%d bytes, blocks %d/%d, entries %d/%d\n",
				t, cu, cs, b, bm, e, em);
		}
	}
	if (getenv("CPS3_DRC_LIST")) {
		uint32_t n;
		if (drc_ahead_per_frame)
			fprintf(stderr, "drc list: %u translated ahead, %u left\n",
				(unsigned)drc_ahead_done, (unsigned)cps3_drc_ahead_left());
		cps3_drc_blocks(&n);
		if (!cps3_drc_list_save(getenv("CPS3_DRC_LIST"), game->name))
			fprintf(stderr, "drc list: could not save %s\n", getenv("CPS3_DRC_LIST"));
		else
			fprintf(stderr, "drc list: %u blocks saved\n", (unsigned)n);
	}
	cps3_exit();
	return 0;
}
