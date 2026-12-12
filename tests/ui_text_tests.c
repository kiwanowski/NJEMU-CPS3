#include <assert.h>
#include <string.h>

#include "common/ui_text.h"

int main(void)
{
	int i;

	/* every ID has text, END_OF_TEXT being the one list end */
	for (i = 0; i < UI_TEXT_MAX; i++)
		assert((ui_text_table[i] == NULL) == (i == END_OF_TEXT));
	assert(EOM == 0);
	assert(strcmp(TEXT(PLEASE_WAIT), "Please wait...") == 0);
	assert(strcmp(TEXT(EOM), "") == 0);
	/* past the table: empty text, as an ID plus an index may be */
	assert(strcmp(TEXT(UI_TEXT_MAX), "") == 0);
	assert(strcmp(TEXT(-1), "") == 0);
	/* a PSP button symbol: U+E004 (circle) in UTF-8 */
	assert(strncmp(TEXT(LAUNCH_OR_CANCEL), "\356\200\204", 3) == 0);
	/* groups the menus step through by index stay in order */
	assert(INPUT_BUTTON_NAME1 + 1 == INPUT_BUTTON_NAME2);
	assert(CONTROLLER1 + 1 == CONTROLLER2);
	return 0;
}
