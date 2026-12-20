/* Warm-up list selection and cleanup, using synthetic addresses and no ROMs. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cps3/cps3.h"
#include "cpu/sh2/compiler.h"

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "line %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

int main(void)
{
	static const cps3_game_t a = { .name = "first" }, b = { .name = "second" };
	static const char path[] = "cps3_drc_tests.seed.drc";
	cps3_config_t cfg = { .use_drc = 1 };
	uint32_t boot[256], pcs[512], count, i;
	int cu, cs, blocks, bm, entries, em;
	FILE *f;

	CHECK(cps3_init(&a, &cfg) && cps3_finish_load());
	sh2_drc_get_stats(0, &cu, &cs, &blocks, &bm, &entries, &em);
	CHECK(bm == 5120 && em == 31232);
	for (i = 0; i < 256; i++)
		boot[i] = 0x06000000 + 4 * i;
	cps3_drc_ahead_begin(boot, 256);
	CHECK(cps3_drc_list_save(path, a.name));
	CHECK(!cps3_drc_list_save(path, b.name));
	CHECK(!cps3_drc_list_load(path, b.name, pcs, 512));
	CHECK(cps3_drc_list_seed(path, a.name, pcs, 512, 0) == 256);
	CHECK(!memcmp(boot, pcs, sizeof(boot)));

	/* A healthy list can have a different order and extra addresses. */
	for (i = 0; i < 128; i++)
		pcs[i] = boot[127 - i];
	pcs[256] = 0x06002000;
	CHECK(!cps3_drc_list_seed(path, a.name, pcs, 512, 257));
	CHECK(pcs[0] == boot[127] && pcs[256] == 0x06002000);
	/* A list from the previous game can have a valid header and a
	   correct tail appended by a later session. Check the start. */
	for (i = 18; i < 256; i++)
		pcs[i] = 0x06100000 + 4 * i;
	memcpy(pcs + 256, boot, sizeof(boot));
	CHECK(!cps3_drc_list_seed(path, a.name, pcs, 512, 64));
	CHECK(!cps3_drc_list_seed(path, b.name, pcs, 512, 512));
	CHECK(cps3_drc_list_seed(path, a.name, pcs, 512, 512) == 256);
	CHECK(!memcmp(boot, pcs, sizeof(boot)));

	/* A failed load must not write an empty or previous list, even
	   when the caller tries the current game's name. */
	cps3_exit();
	cps3_drc_blocks(&count);
	CHECK(!count && !cps3_drc_ahead_left());
	CHECK(cps3_init(&b, &cfg));
	CHECK(!cps3_drc_list_save(path, b.name));
	cps3_exit();
	CHECK(cps3_drc_list_load(path, a.name, pcs, 512) == 256);
	CHECK(!memcmp(boot, pcs, sizeof(boot)));

	/* A damaged seed cannot displace a personal list. */
	f = fopen(path, "wb");
	CHECK(f && fputs("NJDRC", f) >= 0 && !fclose(f));
	CHECK(!cps3_drc_list_seed(path, a.name, pcs, 512, 256));
	CHECK(!memcmp(boot, pcs, sizeof(boot)));
	CHECK(!remove(path));
	return 0;
}
