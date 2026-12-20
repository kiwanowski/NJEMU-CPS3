/******************************************************************************

	cps3_flash.c

	Graphics/sound flash ("user" region) access with optional paging.

	The CPS-3 graphics SIMMs hold 32-64 MB that the SH-2 never reads
	directly: they are only accessed by the character DMA (decompression into
	character RAM, mostly at scene changes), the palette DMA and the sound
	chip.  On hosts without enough memory the region is paged in 64 KB units
	from an uncompressed backing image:

	  - pages below 'pinned_bytes' (where the sound samples live) are loaded
	    once and never evicted;
	  - other pages share an LRU pool of 'cache_bytes';
	  - only the emulation thread starts I/O.  The sound thread uses
	    cps3_flash_sound_page(), which never blocks: a missing page is
	    requested, loaded and pinned at the start of a later frame, and the
	    voice plays silence meanwhile.

	When the front end can read in the background (user_read_start and
	user_read_finish), a page the emulation thread had to wait for is
	followed by background reads of the next PREFETCH_AHEAD pages, and the
	first use of such a page queues the one after them: character data is
	mostly read in increasing order.  The sound chip's pages are loaded the
	same way, ahead of the prefetches.  One read runs at a time into a spare
	page buffer; the emulation thread installs it (swapping the buffer with
	the evicted slot's) at the start of a frame or when it next waits for
	a page, so no page it is using can be replaced under it.

******************************************************************************/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cps3/cps3_int.h"

/* background reads queued after a page the emulation thread waited for */
#define PREFETCH_AHEAD  3
#define PREFETCH_QUEUE  8

/* A 64 MB SIMM image has 1,024 pages. Keep the two small lists off the
   worker's stack. They are only touched by the emulation thread. */
#define PLAN_MAX 256
#define PLAN_PAGES 1024
/* After the initial batch, keep at most 2 MiB of unused hints in flight
   or resident, less on a small pool. */
#define PLAN_AHEAD 32
enum { PREFETCH_NONE, PREFETCH_NEXT, PREFETCH_PLAN };

/* the sound chip's pages: kept when a voice is keyed on (at most this many
   of its sample; the mixer asks for later ones as it gets there). Once
   they are more than a quarter of the pool, those no voice has read for
   SOUND_IDLE_FRAMES go back to it, the longest unheard first (a page let
   go is read again when a voice needs it, and the voice is silent until
   then); checked every SOUND_CHECK_FRAMES */
#define SOUND_KEEP_PAGES   8
#define SOUND_CHECK_FRAMES 30
#define SOUND_IDLE_FRAMES  600

/* blocks cps3_flash_grow() may add, and the least pages of each after the
   first (smaller free blocks are left to the front end) */
#define GROW_BLOCKS     4
#define GROW_LEAST      8

/* sound request states (fl.requested) */
enum { REQ_NONE, REQ_ASKED, REQ_PINNED, REQ_LOADING };

typedef struct {
	uint8_t *mem;        /* the slot's page buffer */
	int32_t page;        /* page held by the slot, -1 if free */
	uint32_t stamp;      /* LRU timestamp */
	volatile uint8_t locked;  /* used by the sound chip: never evicted */
	uint8_t prefetched;  /* read ahead, not used yet */
	uint8_t held;        /* read by the second processor: not evicted until released */
	uint32_t heard;      /* locked: the frame a voice was last found to read it */
} flash_slot_t;

static struct {
	int paged;
	uint8_t **pages;               /* page table */
	uint8_t *pinned;               /* contiguous pinned area for the low pages */
	uint32_t pinned_pages;
	void *pool_alloc;              /* LRU pool (and the spare buffer) */
	void *grow_alloc[GROW_BLOCKS]; /* pages added once the game loaded */
	flash_slot_t *slots;
	int32_t *page_slot;            /* page -> slot index, -1 if not in pool */
	uint32_t slot_count;
	uint32_t page_count;
	uint32_t clock;
	volatile uint8_t *requested;   /* pages requested by the sound thread */
	volatile int any_request;
	uint32_t locked_slots;
	uint32_t held_slots;
	uint32_t sound_check;          /* frames since the sound chip's pages were checked */
	uint32_t frames;               /* cps3_flash_service() calls */
	cps3_user_reader_t read;
	void *ctx;
	cps3_flash_stats_t stats;

	/* background loading */
	cps3_user_read_start_t read_start;
	cps3_user_read_finish_t read_finish;
	uint8_t *spare;                /* buffer for the next background read */
	int32_t io_page;               /* page being read, -1 if none */
	uint32_t io_size;
	uint8_t io_sound;              /* the read is for the sound chip */
	uint32_t sound_loading;        /* pages in REQ_LOADING */
	uint32_t queue[PREFETCH_QUEUE];
	uint32_t queue_len;
	uint16_t plan[PLAN_MAX], accessed[PLAN_MAX];
	uint32_t plan_count, plan_next, access_count;
	uint8_t seen[PLAN_PAGES / 8];
	int io_plan;
} fl;

uint8_t **cps3_flash_pages;
uint32_t cps3_flash_last_page = 0xffffffff;
const uint8_t *cps3_flash_last_ptr;

/* a block of 'pages' pages (64-byte aligned by the caller) if malloc()
   gives one, else NULL */
static void *alloc_pages(uint32_t pages)
{
	return malloc(((size_t)pages << CPS3_FLASH_PAGE_SHIFT) + 63);
}

/* The most pages, up to 'want', that can be allocated as one block now,
   found by halving the range. The trial blocks are written to: GCC drops
   a malloc() whose block is only freed, and takes it to have succeeded. */
static uint32_t pages_available(uint32_t want)
{
	uint32_t lo = 0, hi = want + 1;   /* hi pages fail, lo do (or 0) */

	while (hi - lo > 1) {
		uint32_t mid = lo + (hi - lo) / 2;
		void *p = alloc_pages(mid);

		if (p) {
			*(volatile char *)p = 0;
			free(p);
			lo = mid;
		} else {
			hi = mid;
		}
	}
	return lo;
}

/* The most pages, from 'pages' down to 'least', allocated as one block
   (*got: how many; NULL if not even 'least'). Once a trial block is freed,
   malloc() may give its memory back and need a little more to take it again
   (newlib on the PSP), so this may be a page or two less than the search
   found. */
static void *alloc_most_pages(uint32_t pages, uint32_t least, uint32_t *got)
{
	void *p = NULL;

	for (; pages >= least && pages; pages--) {
		p = alloc_pages(pages);
		if (p)
			break;
	}
	*got = p ? pages : 0;
	return p;
}

static uint32_t page_bytes(uint32_t page)
{
	uint32_t offs = page << CPS3_FLASH_PAGE_SHIFT;

	return offs + CPS3_FLASH_PAGE_SIZE > cps3.user_size ? cps3.user_size - offs
		: CPS3_FLASH_PAGE_SIZE;
}

static int read_page(uint32_t page, uint8_t *dst)
{
	uint32_t offs = page << CPS3_FLASH_PAGE_SHIFT;
	uint32_t size = page_bytes(page);

	fl.stats.page_reads++;
	fl.stats.bytes_read += size;
	if (!fl.read || !fl.read(fl.ctx, offs, dst, size)) {
		memset(dst, 0, size);
		return 0;
	}
	if (size < CPS3_FLASH_PAGE_SIZE)
		memset(dst + size, 0, CPS3_FLASH_PAGE_SIZE - size);
	return 1;
}

int cps3_flash_init(const cps3_config_t *cfg)
{
	uint32_t i, blocks = 0;
	uint8_t *pool = NULL;

	cps3_flash_exit();
	fl.page_count = (cps3.user_size + CPS3_FLASH_PAGE_SIZE - 1) >> CPS3_FLASH_PAGE_SHIFT;
	fl.io_page = -1;

	fl.stats.total_pages = fl.stats.resident_pages = fl.page_count;
	if (!cfg || !cfg->user_paged) {
		cps3.user = calloc(1, cps3.user_size ? cps3.user_size : 1);
		return cps3.user != NULL;
	}

	fl.paged = 1;
	fl.read = cfg->user_read;
	fl.ctx = cfg->user_read_ctx;
	if (cfg->user_read_start && cfg->user_read_finish) {
		fl.read_start = cfg->user_read_start;
		fl.read_finish = cfg->user_read_finish;
	}
	fl.pinned_pages = (cfg->user_pinned_bytes + CPS3_FLASH_PAGE_SIZE - 1) >> CPS3_FLASH_PAGE_SHIFT;
	if (fl.pinned_pages > fl.page_count)
		fl.pinned_pages = fl.page_count;
	fl.slot_count = cfg->user_cache_bytes >> CPS3_FLASH_PAGE_SHIFT;
	if (fl.pinned_pages + fl.slot_count > fl.page_count)
		fl.slot_count = fl.page_count - fl.pinned_pages;
	if (fl.slot_count < 4 && fl.pinned_pages < fl.page_count)
		fl.slot_count = 4;

	fl.pages = calloc(fl.page_count, sizeof(*fl.pages));
	fl.page_slot = malloc(fl.page_count * sizeof(*fl.page_slot));
	fl.requested = calloc(fl.page_count, 1);
	fl.slots = calloc(fl.slot_count ? fl.slot_count : 1, sizeof(*fl.slots));
	if (fl.pinned_pages)
		fl.pinned = malloc((size_t)fl.pinned_pages << CPS3_FLASH_PAGE_SHIFT);
	/* the pool takes what it can get, at least 8 pages (or none);
	   cps3_flash_grow() adds what is left once the game is loaded. Buffers
	   are 64-byte aligned (cache lines; the Memory Stick driver can
	   transfer straight into them). */
	blocks = fl.slot_count;
	if (blocks) {
		fl.pool_alloc = alloc_pages(blocks);
		if (!fl.pool_alloc) {
			fl.pool_alloc = alloc_most_pages(pages_available(blocks), 8, &blocks);
			if (!fl.pool_alloc)
				blocks = 8;
		}
	}
	if (!fl.pages || !fl.page_slot || !fl.requested || !fl.slots ||
	    (fl.pinned_pages && !fl.pinned) || (blocks && !fl.pool_alloc)) {
		cps3_flash_exit();
		return 0;
	}
	pool = (uint8_t *)(((uintptr_t)fl.pool_alloc + 63) & ~(uintptr_t)63);
	/* background loading needs one spare buffer besides a usable pool */
	if (fl.read_start && blocks > 16) {
		blocks--;
		fl.spare = pool + ((size_t)blocks << CPS3_FLASH_PAGE_SHIFT);
	} else {
		fl.read_start = NULL;
		fl.read_finish = NULL;
	}
	fl.slot_count = blocks;
	for (i = 0; i < fl.page_count; i++)
		fl.page_slot[i] = -1;
	for (i = 0; i < fl.slot_count; i++) {
		fl.slots[i].page = -1;
		fl.slots[i].mem = pool + ((size_t)i << CPS3_FLASH_PAGE_SHIFT);
	}
	fl.stats.resident_pages = fl.pinned_pages + fl.slot_count;

	cps3_flash_pages = fl.pages;
	cps3.user = NULL;
	return 1;
}

/* load the pinned area; called once the backing image is available */
int cps3_flash_preload(void)
{
	uint32_t i;
	int ok = 1;

	if (!fl.paged)
		return 1;
	for (i = 0; i < fl.pinned_pages; i++) {
		uint8_t *dst = fl.pinned + ((size_t)i << CPS3_FLASH_PAGE_SHIFT);
		ok &= read_page(i, dst);
		fl.pages[i] = dst;
	}
	return ok;
}

void cps3_flash_exit(void)
{
	uint32_t i;

	/* the buffer of a running background read must outlive it */
	if (fl.io_page >= 0 && fl.read_finish)
		fl.read_finish(fl.ctx, 1);
	free(fl.pages);
	free(fl.page_slot);
	free((void *)fl.requested);
	free(fl.slots);
	free(fl.pinned);
	free(fl.pool_alloc);
	for (i = 0; i < GROW_BLOCKS; i++)
		free(fl.grow_alloc[i]);
	memset(&fl, 0, sizeof(fl));
	fl.io_page = -1;
	cps3_flash_pages = NULL;
	cps3_flash_last_page = 0xffffffff;
	cps3_flash_last_ptr = NULL;
}

/* the pages of a block allocated by cps3_flash_grow() become pool slots */
static int add_slots(void *block, uint32_t pages)
{
	flash_slot_t *slots = realloc(fl.slots, (fl.slot_count + pages) * sizeof(*fl.slots));
	uint8_t *mem = (uint8_t *)(((uintptr_t)block + 63) & ~(uintptr_t)63);
	uint32_t i;

	if (!slots)
		return 0;
	fl.slots = slots;
	for (i = 0; i < pages; i++) {
		flash_slot_t *s = &fl.slots[fl.slot_count + i];

		memset(s, 0, sizeof(*s));
		s->page = -1;
		s->mem = mem + ((size_t)i << CPS3_FLASH_PAGE_SHIFT);
	}
	fl.slot_count += pages;
	fl.stats.resident_pages += pages;
	return 1;
}

/* Once the game is loaded (the ROM buffers freed, the program flash
   packed), more pool pages from the free blocks, largest first, as long as
   a block of keep_free bytes stays free; at most the pages not yet
   resident. Called before emulation starts (no background read running);
   returns the pages added. */
uint32_t cps3_flash_grow(uint32_t keep_free)
{
	uint32_t keep, added = 0, b;

	if (!fl.paged || fl.grow_alloc[0] || fl.io_page >= 0 || !fl.pool_alloc)
		return 0;
	keep = (keep_free + CPS3_FLASH_PAGE_SIZE - 1) >> CPS3_FLASH_PAGE_SHIFT;
	for (b = 0; b < GROW_BLOCKS; b++) {
		uint32_t want, have, got;
		void *p;

		if (fl.pinned_pages + fl.slot_count >= fl.page_count)
			break;
		want = fl.page_count - fl.pinned_pages - fl.slot_count;
		have = pages_available(want);
		if (!have || (b && have < GROW_LEAST))
			break;
		p = alloc_most_pages(have, 1, &got);
		if (!p)
			break;
		if (pages_available(keep) < keep) {
			/* that was the block the front end's share has to come from */
			free(p);
			p = got > keep ? alloc_most_pages(got - keep, 1, &got) : NULL;
			if (p && !add_slots(p, got)) {
				free(p);
				p = NULL;
			}
			if (p) {
				fl.grow_alloc[b] = p;
				added += got;
			}
			break;
		}
		if (!add_slots(p, got)) {
			free(p);
			break;
		}
		fl.grow_alloc[b] = p;
		added += got;
	}
	return added;
}

int cps3_flash_is_paged(void)
{
	return fl.paged;
}

/* One decimal 64 KB page number per line. A hint can only change when a
   real page is read. Missing, stale or invalid lists need no recovery. */
uint32_t cps3_flash_plan_load(const char *path)
{
	char line[16];
	FILE *f;
	unsigned i;

	if (!fl.read_start || fl.frames || fl.plan_count)
		return 0;
	f = fopen(path, "r");
	if (!f)
		return 0;
	for (i = 0; i < PLAN_MAX && fgets(line, sizeof(line), f); i++) {
		char *end;
		unsigned long page = strtoul(line, &end, 10);

		if (end == line || (*end && *end != '\r' && *end != '\n') ||
		    page < fl.pinned_pages || page >= fl.page_count || page >= PLAN_PAGES)
			continue;
		fl.plan[fl.plan_count++] = (uint16_t)page;
	}
	fclose(f);
	return fl.plan_count;
}

static void note_page(uint32_t page)
{
	uint8_t bit = 1u << (page & 7);

	if (page >= PLAN_PAGES || fl.access_count == PLAN_MAX || !fl.read_start ||
	    page < fl.pinned_pages || (fl.seen[page >> 3] & bit))
		return;
	fl.seen[page >> 3] |= bit;
	fl.accessed[fl.access_count++] = (uint16_t)page;
}

int cps3_flash_plan_save(const char *path)
{
	uint32_t i;
	FILE *f;
	int ok = 1;

	if (!fl.read_start || !fl.access_count)
		return 0;
	/* Keep the unused tail of the previous list after a short session. */
	for (i = 0; i < fl.plan_count; i++)
		note_page(fl.plan[i]);
	if (fl.plan_count == fl.access_count &&
	    !memcmp(fl.plan, fl.accessed, fl.access_count * sizeof(fl.accessed[0])))
		return 0;
	f = fopen(path, "w");
	if (!f)
		return -1;
	for (i = 0; ok && i < fl.access_count; i++)
		ok = fprintf(f, "%u\n", (unsigned)fl.accessed[i]) > 0;
	if (fclose(f) != 0)
		ok = 0;
	return ok ? (int)fl.access_count : -1;
}

/* least recently used slot that the sound chip does not hold */
static uint32_t pick_victim(void)
{
	uint32_t i, victim = 0, oldest = 0xffffffff;

	for (i = 0; i < fl.slot_count; i++) {
		if (fl.slots[i].locked || fl.slots[i].held)
			continue;
		if (fl.slots[i].page < 0)
			return i;
		if (fl.slots[i].stamp < oldest) {
			oldest = fl.slots[i].stamp;
			victim = i;
		}
	}
	return victim;
}

static void evict(uint32_t slot)
{
	int32_t old = fl.slots[slot].page;

	if (old >= 0) {
		fl.pages[old] = NULL;
		fl.page_slot[old] = -1;
		fl.stats.evictions++;
	}
	fl.slots[slot].page = -1;
	fl.slots[slot].prefetched = 0;
	cps3_flash_last_page = 0xffffffff;
}

/* sound pages: lock a resident page so that the mixer may read it */
static void pin_slot(uint32_t page, int32_t s)
{
	__sync_synchronize();
	fl.slots[s].locked = 1;
	fl.slots[s].heard = fl.frames;
	fl.locked_slots++;
	fl.requested[page] = REQ_PINNED;
	fl.stats.sound_pins++;
	fl.stats.sound_locked = fl.locked_slots;
}

/* put a page read in the background into the pool: the spare buffer
   becomes the victim slot's, and the victim's buffer the next spare */
static void install_spare(uint32_t page, int sound)
{
	uint32_t s = pick_victim();
	uint8_t *mem;

	evict(s);
	if (fl.io_size < CPS3_FLASH_PAGE_SIZE)
		memset(fl.spare + fl.io_size, 0, CPS3_FLASH_PAGE_SIZE - fl.io_size);
	mem = fl.slots[s].mem;
	fl.slots[s].mem = fl.spare;
	fl.spare = mem;
	fl.slots[s].page = (int32_t)page;
	/* An unused speculative page is the first eviction candidate. */
	fl.slots[s].stamp = fl.io_plan ? 0 : ++fl.clock;
	fl.slots[s].prefetched = sound ? PREFETCH_NONE :
		fl.io_plan ? PREFETCH_PLAN : PREFETCH_NEXT;
	fl.page_slot[page] = (int32_t)s;
	if (sound) {
		fl.sound_loading--;
		pin_slot(page, (int32_t)s);
	}
	__sync_synchronize();
	fl.pages[page] = fl.slots[s].mem;
}

/* a background read failed: use blocking reads from now on, and hand the
   sound pages still waiting back to cps3_flash_service() */
static void async_off(void)
{
	uint32_t i;

	fl.stats.bg_failures++;
	fl.read_start = NULL;
	fl.queue_len = 0;
	for (i = 0; i < fl.page_count; i++)
		if (fl.requested[i] == REQ_LOADING)
			fl.requested[i] = REQ_ASKED;
	fl.sound_loading = 0;
	fl.any_request = 1;
}

/* collect the running background read (waiting for it if 'wait') */
static void io_finish(int wait)
{
	uint32_t page;
	int r;

	if (fl.io_page < 0)
		return;
	r = fl.read_finish(fl.ctx, wait);
	if (r == 0)
		return;
	page = (uint32_t)fl.io_page;
	fl.io_page = -1;
	if (r > 0 && !fl.pages[page]) {
		if (fl.io_plan) {
			/* Demand reads may have filled the pool while this ran. */
			if (fl.stats.faults + fl.stats.bg_reads >= fl.slot_count)
				return;
			fl.stats.planned_reads++;
		}
		fl.stats.bg_reads++;
		install_spare(page, fl.io_sound);
		return;
	}
	if (fl.io_sound) {
		fl.sound_loading--;
		fl.requested[page] = REQ_NONE;   /* asked for again by the mixer */
	}
	if (r < 0)
		async_off();
}

static void queue_prefetch(uint32_t page)
{
	uint32_t i;

	if (page >= fl.page_count || fl.pages[page] || (int32_t)page == fl.io_page)
		return;
	for (i = 0; i < fl.queue_len; i++)
		if (fl.queue[i] == page)
			return;
	if (fl.queue_len == PREFETCH_QUEUE) {
		/* the oldest hint is the least likely to be needed soon */
		memmove(fl.queue, fl.queue + 1, (PREFETCH_QUEUE - 1) * sizeof(fl.queue[0]));
		fl.queue_len--;
	}
	fl.queue[fl.queue_len++] = page;
}

/* Start with the first two thirds of a pool's worth of hints. Only
   extend this prefix when the game actually uses the planned pages.
   Keep eight slots free for sound and unexpected graphics requests. */
static int plan_ready(void)
{
	uint32_t unused = fl.stats.planned_reads - fl.stats.planned_used;

	if (fl.plan_next >= fl.plan_count ||
	    fl.stats.faults + fl.stats.bg_reads + 8 >= fl.slot_count)
		return 0;
	return fl.plan_next < fl.slot_count * 2 / 3 ||
		(unused < PLAN_AHEAD && unused < fl.slot_count / 5);
}

/* start the next background read if none is running: sound pages first */
static void io_start(int allow_plan)
{
	uint32_t i;

	if (!fl.read_start || fl.io_page >= 0)
		return;
	for (;;) {
		uint32_t page = 0;
		int sound = 0, found = 0;

		if (fl.sound_loading) {
			for (i = 0; i < fl.page_count; i++) {
				if (fl.requested[i] == REQ_LOADING) {
					page = i;
					sound = found = 1;
					break;
				}
			}
			if (found && fl.pages[page]) {
				/* became resident meanwhile: pin it as it is */
				fl.sound_loading--;
				pin_slot(page, fl.page_slot[page]);
				continue;
			}
		}
		fl.io_plan = 0;
		if (!found && fl.queue_len) {
			page = fl.queue[0];
			memmove(fl.queue, fl.queue + 1, (fl.queue_len - 1) * sizeof(fl.queue[0]));
			fl.queue_len--;
			if (fl.pages[page])
				continue;
		} else if (!found) {
			/* At most one planned read per frame, behind sound and
			   sequential reads. */
			if (!allow_plan || !plan_ready())
				return;
			page = fl.plan[fl.plan_next++];
			if (fl.pages[page])
				continue;
			fl.io_plan = 1;
		}
		fl.io_size = page_bytes(page);
		if (!fl.read_start(fl.ctx, page << CPS3_FLASH_PAGE_SHIFT, fl.spare, fl.io_size)) {
			async_off();
			return;
		}
		fl.io_page = (int32_t)page;
		fl.io_sound = (uint8_t)sound;
		return;
	}
}

/* a page read ahead is used for the first time: keep reading ahead */
static void prefetch_used(uint32_t page, int32_t s)
{
	if (fl.slots[s].prefetched == PREFETCH_PLAN)
		fl.stats.planned_used++;
	else
		queue_prefetch(page + PREFETCH_AHEAD);
	fl.slots[s].prefetched = PREFETCH_NONE;
	fl.stats.bg_used++;
	/* 'page' was just stamped, so collecting a finished read cannot evict it */
	io_finish(0);
	io_start(0);
}

/* emulation thread: make 'page' resident and return it */
const uint8_t *cps3_flash_fault(uint32_t page)
{
	uint32_t s, k;
	uint8_t *dst;

	if (page >= fl.page_count)
		return NULL;
	note_page(page);
	if (fl.pages[page]) {
		int32_t hit = fl.page_slot[page];
		if (hit >= 0) {
			fl.slots[hit].stamp = ++fl.clock;
			if (fl.slots[hit].prefetched)
				prefetch_used(page, hit);
		}
		return fl.pages[page];
	}

	if (fl.io_page >= 0) {
		int wanted = fl.io_page == (int32_t)page;

		/* being read: wait for it instead of reading it again */
		io_finish(wanted);
		if (wanted && fl.pages[page]) {
			int32_t got = fl.page_slot[page];
			fl.stats.bg_waits++;
			fl.slots[got].stamp = ++fl.clock;
			prefetch_used(page, got);
			return fl.pages[page];
		}
	}

	fl.stats.faults++;
	s = pick_victim();
	evict(s);
	dst = fl.slots[s].mem;
	read_page(page, dst);
	fl.slots[s].page = (int32_t)page;
	fl.slots[s].stamp = ++fl.clock;
	fl.page_slot[page] = (int32_t)s;
	fl.pages[page] = dst;
	cps3_flash_last_page = 0xffffffff;

	if (fl.read_start) {
		for (k = 1; k <= PREFETCH_AHEAD; k++)
			queue_prefetch(page + k);
		io_start(0);
	}
	return dst;
}

const uint8_t *cps3_flash_hold(uint32_t page)
{
	int32_t s;

	if (!fl.paged || page >= fl.page_count || !fl.pages[page])
		return NULL;
	note_page(page);
	s = fl.page_slot[page];
	if (s < 0)
		return fl.pages[page];          /* pinned: always resident */
	if (!fl.slots[s].held) {
		/* leave slots for the main CPU's own reads */
		if (fl.locked_slots + fl.held_slots + 16 >= fl.slot_count)
			return NULL;
		fl.slots[s].held = 1;
		fl.held_slots++;
	}
	fl.slots[s].stamp = ++fl.clock;
	if (fl.slots[s].prefetched)
		prefetch_used(page, s);
	return fl.pages[page];
}

void cps3_flash_release(void)
{
	uint32_t i;

	if (!fl.held_slots)
		return;
	for (i = 0; i < fl.slot_count; i++)
		fl.slots[i].held = 0;
	fl.held_slots = 0;
}

/* sound thread: never blocks */
const uint8_t *cps3_flash_sound_page(uint32_t page)
{
	const uint8_t *p;

	if (page >= fl.page_count)
		return NULL;
	p = fl.pages[page];
	/* only pinned/locked pages are safe from eviction while the mixer reads */
	if (p) {
		int32_t s = fl.page_slot[page];
		if (page < fl.pinned_pages || (s >= 0 && fl.slots[s].locked))
			return p;
	}
	if (!fl.requested[page]) {
		fl.requested[page] = REQ_ASKED;
		fl.any_request = 1;
	}
	return NULL;
}

/* emulation thread: see cps3_int.h */
void cps3_flash_sound_keep(uint32_t lo, uint32_t hi)
{
	uint32_t page, last;

	if (!fl.paged || hi <= lo)
		return;
	page = lo >> CPS3_FLASH_PAGE_SHIFT;
	last = (hi - 1) >> CPS3_FLASH_PAGE_SHIFT;
	if (last >= fl.page_count)
		last = fl.page_count - 1;
	if (last > page + SOUND_KEEP_PAGES - 1)
		last = page + SOUND_KEEP_PAGES - 1;
	for (; page <= last; page++) {
		int32_t s;

		if (page < fl.pinned_pages || fl.requested[page] == REQ_PINNED ||
		    fl.requested[page] == REQ_LOADING)
			continue;
		s = fl.page_slot[page];
		if (fl.pages[page] && s >= 0) {
			/* a few slots stay for the character DMA, as in cps3_flash_service() */
			if (fl.locked_slots + fl.sound_loading + 8 <= fl.slot_count)
				pin_slot(page, s);
		} else if (!fl.requested[page]) {
			fl.requested[page] = REQ_ASKED;
			fl.any_request = 1;
		}
	}
}

/* The sound chip's pages it has not read for a while go back to the pool
   (at the top of it, as just used) while it holds more than a quarter of
   it. Only between two mixes: the emulation thread runs above the sound
   thread, which cannot start one meanwhile and asks for the pages again on
   its next (cps3_flash_sound_page()), while in the middle of one it may
   still hold one of them. */
static void sound_let_go(void)
{
	uint32_t i;

	if (!fl.locked_slots || ++fl.sound_check < SOUND_CHECK_FRAMES || cps3_sound_mixing())
		return;
	fl.sound_check = 0;
	for (i = 0; i < fl.slot_count; i++) {
		flash_slot_t *sl = &fl.slots[i];
		uint32_t lo = (uint32_t)sl->page << CPS3_FLASH_PAGE_SHIFT;

		if (sl->locked && cps3_sound_uses(lo, lo + CPS3_FLASH_PAGE_SIZE))
			sl->heard = fl.frames;
	}
	while (fl.locked_slots > fl.slot_count / 4) {
		uint32_t oldest = fl.slot_count;

		for (i = 0; i < fl.slot_count; i++)
			if (fl.slots[i].locked && fl.frames - fl.slots[i].heard >= SOUND_IDLE_FRAMES &&
			    (oldest == fl.slot_count || fl.slots[i].heard < fl.slots[oldest].heard))
				oldest = i;
		if (oldest == fl.slot_count)
			break;
		fl.slots[oldest].locked = 0;
		fl.slots[oldest].stamp = ++fl.clock;
		fl.requested[fl.slots[oldest].page] = REQ_NONE;
		fl.locked_slots--;
	}
	fl.stats.sound_locked = fl.locked_slots;
}

/* emulation thread, once per frame: pin pages the sound chip asked for,
   let go of those it no longer needs, collect and start background reads */
void cps3_flash_service(void)
{
	uint32_t i;

	if (!fl.paged)
		return;
	fl.frames++;
	io_finish(0);
	sound_let_go();
	if (fl.any_request) {
		fl.any_request = 0;
		for (i = 0; i < fl.page_count; i++) {
			int32_t s;
			if (fl.requested[i] != REQ_ASKED || i < fl.pinned_pages)
				continue;
			/* keep a few slots for the character DMA; extra samples stay silent */
			if (fl.locked_slots + fl.sound_loading + 8 > fl.slot_count)
				break;
			if (!fl.pages[i] && fl.read_start) {
				fl.requested[i] = REQ_LOADING;
				fl.sound_loading++;
				continue;
			}
			cps3_flash_fault(i);
			s = fl.page_slot[i];
			if (s < 0)
				continue;
			pin_slot(i, s);
		}
	}
	io_start(1);
	cps3_flash_last_page = 0xffffffff;
}

const cps3_flash_stats_t *cps3_flash_stats(void)
{
	return &fl.stats;
}
