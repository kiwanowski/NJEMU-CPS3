/* Simulate delayed 64 KB reads. An uncollected page contains garbage. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cps3/cps3_int.h"

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "line %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

cps3_state_t cps3;
int cps3_sound_mixing(void) { return 0; }
int cps3_sound_uses(uint32_t lo, uint32_t hi) { (void)lo; (void)hi; return 0; }

static void *pending;
static unsigned page, polls, fail, started;
static const char path[] = "cps3_flash_tests.pages";

static int read_page(void *ctx, uint32_t offset, void *dst, uint32_t size)
{
	(void)ctx;
	CHECK(size == CPS3_FLASH_PAGE_SIZE && offset < cps3.user_size);
	memset(dst, offset >> CPS3_FLASH_PAGE_SHIFT, size);
	return 1;
}

static int start(void *ctx, uint32_t offset, void *dst, uint32_t size)
{
	(void)ctx;
	CHECK(!pending && size == CPS3_FLASH_PAGE_SIZE && offset < cps3.user_size);
	started++;
	polls = 0;
	pending = dst;
	page = offset >> CPS3_FLASH_PAGE_SHIFT;
	memset(dst, 0xee, size);
	return 1;
}

static int finish(void *ctx, int wait)
{
	(void)ctx;
	CHECK(pending);
	if (!wait && !polls++)
		return 0;
	if (!fail)
		memset(pending, page, CPS3_FLASH_PAGE_SIZE);
	pending = NULL;
	return fail ? -1 : 1;
}

static void init(unsigned slots, const char *list)
{
	cps3_config_t cfg = {0};
	FILE *f = fopen(path, "w");

	CHECK(f && fputs(list, f) >= 0 && fclose(f) == 0);
	started = fail = 0;
	cfg.user_paged = 1;
	cfg.user_cache_bytes = slots * CPS3_FLASH_PAGE_SIZE;
	cfg.user_read = read_page;
	cfg.user_read_start = start;
	cfg.user_read_finish = finish;
	cps3.user_size = 256 * CPS3_FLASH_PAGE_SIZE;
	CHECK(cps3_flash_init(&cfg) && cps3_flash_preload());
}

static void check_lookahead(unsigned slots, unsigned ahead)
{
	unsigned initial = slots * 2 / 3, i;
	const cps3_flash_stats_t *stats = cps3_flash_stats();
	FILE *f;

	init(slots + 1, "");  /* includes the spare */
	f = fopen(path, "w");
	CHECK(f);
	for (i = 0; i < slots; i++)
		CHECK(fprintf(f, "%u\n", i) > 0);
	CHECK(!fclose(f) && cps3_flash_plan_load(path) == slots);
	for (i = 0; i < slots * 2; i++)
		cps3_flash_service();
	CHECK(!pending && stats->planned_reads == initial);

	/* Repeated hits do not advance the window. */
	for (i = 0; i < initial - ahead; i++)
		CHECK(*cps3_flash_fault(i) == i);
	CHECK(*cps3_flash_fault(0) == 0);
	cps3_flash_service();
	CHECK(!pending && stats->planned_used == initial - ahead);

	/* A worker hit permits one more hint. Sound still goes first. */
	CHECK(cps3_flash_hold(i) && !cps3_flash_sound_page(255));
	cps3_flash_release();
	cps3_flash_service();
	CHECK(pending && page == 255);
	cps3_flash_service();
	cps3_flash_service();
	CHECK(*cps3_flash_sound_page(255) == 255 && pending && page == initial);
	cps3_flash_service();
	cps3_flash_service();
	CHECK(!pending && stats->planned_reads == initial + 1);
	/* Even a perfect match cannot spend the eight-slot reserve. */
	for (i = 0; i < slots - 9; i++) {
		CHECK(*cps3_flash_fault(i) == i);
		cps3_flash_service();
		cps3_flash_service();
	}
	CHECK(!pending && stats->planned_reads == slots - 9);
	CHECK(!stats->faults && !stats->evictions);
	cps3_flash_exit();
}

int main(void)
{
	const cps3_flash_stats_t *stats = cps3_flash_stats();
	unsigned i;
	char line[32];
	FILE *f;

	check_lookahead(48, 9);
	check_lookahead(192, 32);
	init(32, "256\nbad\n-1\n30\n30\n40\n");
	CHECK(cps3_flash_plan_load(path) == 3);
	/* Sound before startup. Do not expose a page still in flight. */
	CHECK(!cps3_flash_sound_page(4));
	cps3_flash_service();
	CHECK(pending && page == 4);
	cps3_flash_service();
	cps3_flash_service();
	CHECK(*cps3_flash_sound_page(4) == 4 && pending && page == 30);
	CHECK(!cps3_flash_hold(30));
	CHECK(*cps3_flash_fault(30) == 30 && stats->bg_waits == 1);
	CHECK(stats->planned_reads == 1 && stats->planned_used == 1);
	cps3_flash_service();
	CHECK(page == 40 && started == 3);
	cps3_flash_service();
	cps3_flash_service();
	CHECK(*cps3_flash_hold(40) == 40 && stats->planned_used == 2);
	cps3_flash_release();
	CHECK(!stats->faults && !pending);
	CHECK(*cps3_flash_fault(1) == 1 && stats->faults == 1);
	CHECK(cps3_flash_plan_save(path) == 3);
	f = fopen(path, "r");
	CHECK(f && fgets(line, sizeof(line), f) && atoi(line) == 30);
	CHECK(fgets(line, sizeof(line), f) && atoi(line) == 40);
	CHECK(fgets(line, sizeof(line), f) && atoi(line) == 1);
	CHECK(fclose(f) == 0);
	cps3_flash_exit();
	CHECK(!pending);

	/* With 18 slots plus a spare, at most ten hints leave eight free.
	   Demand reads must displace unused hints before a recently used one. */
	init(19, "0\n1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n11\n12\n");
	CHECK(cps3_flash_plan_load(path) == 13);
	for (i = 0; i < 50; i++)
		cps3_flash_service();
	CHECK(stats->planned_reads == 10 && !stats->evictions);
	CHECK(*cps3_flash_fault(0) == 0);
	for (i = 63; i >= 55; i--)
		CHECK(*cps3_flash_fault(i) == i);
	CHECK(stats->evictions && cps3_flash_hold(0) && !cps3_flash_hold(1));
	cps3_flash_exit();

	init(32, "42\n");
	CHECK(cps3_flash_plan_load(path) == 1);
	cps3_flash_service();
	fail = 1;
	CHECK(*cps3_flash_fault(42) == 42 && stats->bg_failures == 1);
	CHECK(!stats->planned_reads && stats->faults == 1);
	cps3_flash_exit();

	init(8, "42\n");
	CHECK(!cps3_flash_plan_load(path));
	cps3_flash_service();
	CHECK(!started && *cps3_flash_fault(42) == 42);
	cps3_flash_exit();
	CHECK(remove(path) == 0);
	return 0;
}
