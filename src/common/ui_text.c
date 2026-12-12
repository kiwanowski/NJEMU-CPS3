/******************************************************************************

	ui_text.c

	The user interface's text, in English (ui_text.def).

******************************************************************************/

#include <stddef.h>

#include "common/ui_text.h"

const char *const ui_text_table[UI_TEXT_MAX] = {
#define UI_TEXT(name, text) text,
#include "ui_text.def"
#undef UI_TEXT
};
