/* One-level category settings, compiled in the shared menu translation unit.
 * Platform and core-specific settings remain provided by the existing tables. */
#define MENU_SETTING_MAX (GAMECFG_MAX_ITEMS + MAX_DIPSWITCHS)

enum menu_setting_kind {
    SETTING_GAME,
    SETTING_TOGGLE,
    SETTING_OFFSET,
    SETTING_VIDEO_BACKEND,
    SETTING_VIDEO_FILTER,
    SETTING_VIDEO_OUTPUT,
    SETTING_AUDIO_PROCESSOR,
    SETTING_CACHE_SIZE,
    SETTING_DIP
};

typedef struct menu_setting_row {
    const char *label;
    int label_id;
    int kind;
    int *value;
    int initial;
    int min_value;
    int max_value;
    int enabled;
    int restart;
    const gamecfg2_t *game;
    dipswitch_t *dip;
} menu_setting_row_t;

static void menu_setting_add(menu_setting_row_t *rows, int *count, int kind,
                             int label, int *value, int min, int max)
{
    menu_setting_row_t *row = &rows[(*count)++];
    memset(row, 0, sizeof(*row));
    row->label = TEXT(label);
    row->label_id = label;
    row->kind = kind;
    row->value = value;
    row->initial = value ? *value : 0;
    row->min_value = min;
    row->max_value = max;
    row->enabled = 1;
}

static int menu_setting_value(const menu_setting_row_t *row)
{
    if (row->kind == SETTING_DIP)
        return row->dip->value;
    if (row->kind == SETTING_VIDEO_BACKEND) {
        int count = video_backend_choice_count();
        for (int i = 0; i < count; ++i)
            if (video_backend_choice_at(i).id == *row->value)
                return i;
        return 0;
    }
    return row->value ? *row->value : 0;
}

static void menu_setting_assign(menu_setting_row_t *row, int value)
{
    if (row->kind == SETTING_DIP)
        row->dip->value = (uint8_t)value;
    else if (row->kind == SETTING_VIDEO_BACKEND)
        *row->value = video_backend_choice_at(value).id;
    else if (row->value)
        *row->value = value;
}

static const char *menu_setting_text(const menu_setting_row_t *row,
                                     char *buffer, size_t size)
{
    static const int modes[] = {
        VIDEO_OUTPUT_240P_LABEL, VIDEO_OUTPUT_480I_LABEL, VIDEO_OUTPUT_480P_LABEL
    };
    int value = menu_setting_value(row);
    switch (row->kind) {
    case SETTING_GAME:
        return TEXT(row->game->values_label[value]);
    case SETTING_TOGGLE:
        return TEXT(value ? ON : OFF);
    case SETTING_OFFSET:
        snprintf(buffer, size, "%+d px", value);
        return buffer;
    case SETTING_VIDEO_BACKEND:
        return video_backend_choice_at(value).name;
    case SETTING_VIDEO_FILTER: {
        static const char *const filters[VIDEO_FILTER_COUNT] = {
            NULL, "CRT", "CRT Bleeding", "CRT Bleeding Flat"
        };
        return value == VIDEO_FILTER_NONE ? TEXT(OFF) : filters[value];
    }
    case SETTING_VIDEO_OUTPUT:
        return TEXT(modes[value]);
    case SETTING_AUDIO_PROCESSOR:
        return "";
    case SETTING_CACHE_SIZE:
        return "";
    case SETTING_DIP:
        return row->dip->values_label[value];
    }
    return "";
}

static int menu_settings_page(int section, int title, int icon)
{
    /* Only Emulation can contain the potentially large DIP list. */
    const int capacity = section == MENU_CFG_EMULATION ?
        MENU_SETTING_MAX : GAMECFG_MAX_ITEMS + 8;
    int selected = 0, top = 0, update = 1;
    int rows_visible = ui_layout_visible_rows(40, 17);
    int count = 0;
    int restart_needed = 0;
    int output_x_before = option_video_offset_x;
    int output_y_before = option_video_offset_y;
    int fps_x_before = option_fps_offset_x;
    int fps_y_before = option_fps_offset_y;
    int backend_before = option_video_backend;
    int filter_before = option_video_filter;
    int processor_before = option_audio_processor;
    int cache_before = option_cache_read_size;
    int output_mode_before = option_video_output_mode;
    gamecfg_t gamecfg[GAMECFG_MAX_ITEMS];
    gamecfg2_t *gamecfg2 = NULL;
    menu_setting_row_t *items = calloc((size_t)capacity, sizeof(*items));

    if (!items) {
        ui_popup(TEXT(COULD_NOT_ALLOCATE_MEMORY));
        return 0;
    }
    memset(gamecfg, 0, sizeof(gamecfg));
    for (int i = 0; i < GAMECFG_MAX_ITEMS; ++i)
        gamecfg[i].enable = 1;

#define INCLUDE_GAMECFG_MENU
#include "common/menu/cps3.c"
#undef INCLUDE_GAMECFG_MENU

    for (int source = 0; gamecfg2[source].label; ++source) {
        gamecfg2_t *game = &gamecfg2[source];
        menu_setting_row_t *row;
        if (menu_setting_group_for_label(game->label) != section ||
            (game->required_power_capabilities &&
             !power_has_capability(game->required_power_capabilities)))
            continue;
        menu_setting_add(items, &count, SETTING_GAME, game->label,
                         game->value, 0, game->value_max);
        row = &items[count - 1];
        row->game = game;
        row->enabled = gamecfg[source].enable;
        row->restart = game->flag == CFG_RESTART;
        if (row->value && (*row->value < 0 || *row->value > row->max_value))
            *row->value = 0;
        row->initial = row->value ? *row->value : 0;
    }

    if (section == MENU_CFG_VIDEO) {
        menu_setting_add(items, &count, SETTING_OFFSET, FPS_X_OFFSET,
                         &option_fps_offset_x, 0, FPS_OVERLAY_OFFSET_MAX);
        menu_setting_add(items, &count, SETTING_OFFSET, FPS_Y_OFFSET,
                         &option_fps_offset_y, 0, FPS_OVERLAY_OFFSET_MAX);
        if (video_backend_choice_count() > 1) {
            menu_setting_add(items, &count, SETTING_VIDEO_BACKEND, VIDEO_BACKEND,
                             &option_video_backend, 0, video_backend_choice_count() - 1);
        }
        if (video_filter_count() > 1) {
            menu_setting_add(items, &count, SETTING_VIDEO_FILTER, VIDEO_FILTER,
                             &option_video_filter, VIDEO_FILTER_NONE, video_filter_count() - 1);
        }
    } else if (section == MENU_CFG_AUDIO) {
    }

    /* Visual grouping requires no extra selectable navigation levels. */
    if (section == MENU_CFG_VIDEO || section == MENU_CFG_AUDIO) {
        for (int i = 1; i < count; ++i) {
            menu_setting_row_t row = items[i];
            int position = i;
            int rank = menu_setting_order(section, row.label_id);
            while (position > 0 &&
                   menu_setting_order(section, items[position - 1].label_id) > rank) {
                items[position] = items[position - 1];
                position--;
            }
            items[position] = row;
        }
    }

    pad_wait_clear();
    load_background(WP_GAMECFG);
    ui_popup_reset();
    do {
        if (section == MENU_CFG_VIDEO) {
            for (int i = 0; i < count; ++i)
                if (items[i].label_id == FRAMESKIP)
                    items[i].enabled = !option_autoframeskip;
        }

        if (update) {
            video_driver->beginFrame(video_data);
            show_background();
            small_icon_shadow(8, 3, UI_COLOR(UI_PAL_TITLE), icon);
            uifont_print_shadow(36, 5, UI_COLOR(UI_PAL_TITLE), TEXT(title));
            draw_scrollbar(ui_layout_right(10), 26, ui_layout_right(0),
                           ui_layout_bottom(1), rows_visible, count + 1, selected);
            for (int i = 0; i < rows_visible && top + i <= count; ++i) {
                int index = top + i;
                int y = 40 + i * 17;
                menu_setting_row_t *row = &items[index];
                int active = selected == index;
                int enabled = index == count || row->enabled;
                char value_buffer[48];
                const char *label = index == count ? TEXT(RETURN_TO_MAIN_MENU) : row->label;
                const char *value = index == count ? "" :
                    menu_setting_text(row, value_buffer, sizeof(value_buffer));
                int current = index == count ? 0 : menu_setting_value(row);
                int left = index != count && enabled && current > row->min_value;
                int right = index != count && enabled && current < row->max_value;
                if (active) {
                    if (enabled)
                        uifont_print_shadow(16, y, UI_COLOR(UI_PAL_SELECT), label);
                    else
                        uifont_print_shadow(16, y, COLOR_GRAY, label);
                    if (left)
                        uifont_print_shadow(190, y, UI_COLOR(UI_PAL_SELECT), FONT_LEFTTRIANGLE);
                    if (index != count) {
                        if (enabled)
                            uifont_print_shadow(210, y, UI_COLOR(UI_PAL_SELECT), value);
                        else
                            uifont_print_shadow(210, y, COLOR_GRAY, value);
                    }
                    if (right)
                        uifont_print_shadow(214 + uifont_get_string_width(value), y,
                                            UI_COLOR(UI_PAL_SELECT), FONT_RIGHTTRIANGLE);
                } else {
                    if (enabled) {
                        uifont_print(16, y, UI_COLOR(UI_PAL_NORMAL), label);
                        if (index != count)
                            uifont_print(210, y, UI_COLOR(UI_PAL_NORMAL), value);
                    } else {
                        uifont_print(16, y, COLOR_DARKGRAY, label);
                        if (index != count)
                            uifont_print(210, y, COLOR_DARKGRAY, value);
                    }
                }
            }
            update = draw_battery_status(1) | ui_show_popup(1);
            video_driver->endFrame(video_data);
            video_driver->flipScreen(video_data, 1);
        } else {
            update = draw_battery_status(0) | ui_show_popup(0);
            video_driver->waitVsync(video_data);
        }
        pad_update();
        int previous = selected;
        if (pad_pressed(PLATFORM_PAD_UP))
            selected = (selected + count) % (count + 1);
        else if (pad_pressed(PLATFORM_PAD_DOWN))
            selected = (selected + 1) % (count + 1);
        else if (pad_pressed(PLATFORM_PAD_L))
            selected = selected > rows_visible ? selected - rows_visible : 0;
        else if (pad_pressed(PLATFORM_PAD_R))
            selected = selected + rows_visible <= count ? selected + rows_visible : count;
        else if (selected == count && pad_pressed(PLATFORM_PAD_B1))
            break;
        else if (pad_pressed(PLATFORM_PAD_SELECT)) {
            help(HELP_GAMECONFIG);
            update = 1;
        }
        else if (selected < count && (pad_pressed(PLATFORM_PAD_LEFT) || pad_pressed(PLATFORM_PAD_RIGHT))) {
            menu_setting_row_t *row = &items[selected];
            int direction = pad_pressed(PLATFORM_PAD_LEFT) ? -1 : 1;
            int current = menu_setting_value(row);
            int next = current + direction;
            if (row->enabled && next >= row->min_value && next <= row->max_value) {
                menu_setting_assign(row, next);
                update = 1;
            }
        }
        if (selected != previous)
            update = 1;
        if (selected < top) top = selected;
        if (selected >= top + rows_visible) top = selected - rows_visible + 1;
        if (Loop == LOOP_EXIT) break;
    } while (!pad_pressed(PLATFORM_PAD_B2));

    /* A full emulator restart takes precedence over a DIP-only reset when
     * both kinds of change are made on the same Emulation settings page. */
    for (int i = 0; i < count; ++i) {
        const menu_setting_row_t *row = &items[i];
        if (row->restart && row->value && row->initial != *row->value)
            restart_needed = 1;
    }

    if (fps_x_before != option_fps_offset_x || fps_y_before != option_fps_offset_y ||
        output_x_before != option_video_offset_x || output_y_before != option_video_offset_y ||
        output_mode_before != option_video_output_mode ||
        backend_before != option_video_backend || processor_before != option_audio_processor ||
        cache_before != option_cache_read_size || filter_before != option_video_filter
        )
        save_settings();
    if (backend_before != option_video_backend || processor_before != option_audio_processor ||
        cache_before != option_cache_read_size)
        restart_needed = 1;

    free(items);
    if (restart_needed && Loop == LOOP_EXEC)
        return menu_restart();
    return Loop != LOOP_EXEC;
}
