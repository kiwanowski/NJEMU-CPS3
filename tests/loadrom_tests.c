/******************************************************************************

	loadrom_tests.c

	Where a set gets its files from: its own ZIP, its parent's next to it, or
	its parent's in the program's roms folder. Clone sets used to stop with
	"File not found" at files that only the parent's ZIP has.

******************************************************************************/

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "common/loadrom.h"
#include "common/runtime_paths.h"
#include "common/zip_archive.h"

/******************************************************************************
	The ZIP files
******************************************************************************/

#define CLONE	"ms0:/ROMS/clone.zip"
#define PARENT	"ms0:/ROMS/parent.zip"
#define IN_ROMS	"ms0:/PSP/GAME/CPS3/roms/parent.zip"

typedef struct zip_file_t
{
	const char *zip;
	const char *name;
	uint32_t crc;
} zip_file_t;

static char long_name[301];

static zip_file_t files[] =
{
	{ CLONE, "game-simm1.0", 1 },
	{ PARENT, "game-simm1.0", 2 },	/* the same name with other contents */
	{ PARENT, "30/game-simm3.0", 3 },
	{ PARENT, long_name, 4 },
	{ IN_ROMS, "game-simm1.0", 5 },
	{ IN_ROMS, "game-simm4.0", 6 },
	{ NULL, NULL, 0 }
};

bool zip_archive_open(zip_archive_t *archive, const char *path)
{
	zip_file_t *f;

	assert(!archive->state);
	for (f = files; f->zip; f++)
		if (!strcmp(f->zip, path))
		{
			archive->state = f;
			return true;
		}
	return false;
}

void zip_archive_close(zip_archive_t *archive) { archive->state = NULL; }

static zip_file_t *find(zip_archive_t *archive, const char *name, uint32_t crc)
{
	const char *zip = ((zip_file_t *)archive->state)->zip;
	zip_file_t *f;

	for (f = files; f->zip; f++)
		if (!strcmp(f->zip, zip) && (name ? !strcmp(f->name, name) : f->crc == crc))
			return f;
	return NULL;
}

bool zip_archive_find_crc(zip_archive_t *archive, uint32_t crc, zip_entry_info_t *info)
{
	zip_file_t *f = find(archive, NULL, crc);

	if (f)
		strcpy(info->name, f->name);
	return f != NULL;
}

bool zip_entry_open(zip_archive_t *archive, const char *name, zip_entry_t *entry)
{
	assert(!entry->state);
	entry->state = find(archive, name, 0);
	return entry->state != NULL;
}

/* (a file contains its own row) */
size_t zip_entry_read(zip_entry_t *entry, void *dst, size_t size)
{
	assert(size == sizeof(zip_file_t));
	memcpy(dst, entry->state, size);
	return size;
}

int zip_entry_getc(zip_entry_t *entry) { (void)entry; return EOF; }
bool zip_entry_is_open(const zip_entry_t *entry) { return entry->state != NULL; }
bool zip_entry_close(zip_entry_t *entry) { entry->state = NULL; return true; }

/******************************************************************************
	The rest of the program
******************************************************************************/

char launchDir[PATH_MAX] = "ms0:/PSP/GAME/CPS3/", game_dir[PATH_MAX] = "ms0:/ROMS";
volatile int Loop;

void msg_printf(const char *text, ...) { (void)text; }
void pad_wait_press(int msec) { (void)msec; }

/******************************************************************************
	Tests
******************************************************************************/

/* the ZIP that a set gets a file from */
static const char *source(const char *set, const char *parent, uint32_t crc)
{
	zip_file_t f;

	if (file_open(set, parent, crc) != ROM_FILE_OPEN_OK)
		return "not found";
	assert(file_read(&f, sizeof(f)) == sizeof(f) && f.crc == crc);
	return f.zip;
}

int main(void)
{
	memset(long_name, 'x', sizeof(long_name) - 1);

	/* all files of a clone, one after the other */
	assert(!strcmp(source("clone", "parent", 1), CLONE));
	assert(!strcmp(source("clone", "parent", 2), PARENT));
	assert(!strcmp(source("clone", "parent", 3), PARENT));
	assert(!strcmp(source("clone", "parent", 4), PARENT));
	assert(!strcmp(source("clone", "parent", 5), IN_ROMS));
	assert(!strcmp(source("clone", "parent", 6), IN_ROMS));

	/* a file that is nowhere, and the next one after it */
	assert(!strcmp(source("clone", "parent", 7), "not found"));
	assert(!strcmp(source("clone", "parent", 3), PARENT));

	/* a clone without a ZIP of its own, and the parent itself */
	assert(!strcmp(source("another", "parent", 3), PARENT));
	assert(!strcmp(source("parent", "parent", 3), PARENT));
	assert(!strcmp(source("parent", "parent", 1), "not found"));

	/* no parent next to the clone, only in the roms folder */
	strcpy(game_dir, "ms0:/CLONES");
	assert(!strcmp(source("clone", "parent", 5), IN_ROMS));

	file_close();
	return 0;
}
