/******************************************************************************

	ui_text.h

	The user interface's text, in English (ui_text.def).

******************************************************************************/

#ifndef UI_TEXT_H
#define UI_TEXT_H

typedef enum ui_text_id
{
#define UI_TEXT(name, text) name,
#include "ui_text.def"
#undef UI_TEXT
	UI_TEXT_MAX
} ui_text_id_t;

extern const char *const ui_text_table[UI_TEXT_MAX];

/* the text of an ID; "" past the table, as an ID plus an index may be */
static inline const char *ui_text_get(int id)
{
	return (unsigned)id < UI_TEXT_MAX ? ui_text_table[id] : "";
}

#define TEXT(s)		ui_text_get(s)

#endif /* UI_TEXT_H */
