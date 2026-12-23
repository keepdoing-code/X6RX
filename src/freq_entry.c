/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Xiegu X6100 LVGL GUI - frequency entry: F-INP on the hand mic or 'f' on a keyboard
 *
 *  Copyright (c) 2026 Giovanni Ricciardi IU1WXY
 */

#include "freq_entry.h"

#include "gui_events.h"
#include "key_input.h"
#include "screen_main.h"
#include "msg_box.h"
#include "radio.h"
#include "gui_styles.h"
#include "theme.h"

#include <stdlib.h>
#include <string.h>

static lv_obj_t *entry;
static double   unit = 1.0;       /* typed number is MHz by default */

static void open_cb(lv_obj_t *parent);
static void entry_key_cb(lv_event_t *e);
static void pad_cb(lv_event_t *e);

static dialog_t dialog = { .construct_cb = open_cb, .key_cb = entry_key_cb };

dialog_t *dialog_freq = &dialog;

/* MHz as typed, "7.074" or ".5"; nothing typed changes nothing */
static void tune_to_entry(void) {
    const char  *mhz = lv_textarea_get_text(entry);
    int32_t     hz;

    if (!*mhz) return;
    hz = atof(mhz) * unit;
    if (radio_check_freq(hz))
        main_screen_set_freq(hz);
    else
        msg_update_text_fmt("Incorrect freq");
}

/* F-INP again or ENTER tunes, ESC leaves it, VOL keeps the volume */
static void entry_key_cb(lv_event_t *e) {
    uint32_t key = *(uint32_t *)lv_event_get_param(e);

    if (key == HKEY_FINP || key == LV_KEY_ENTER) {
        tune_to_entry();
        dialog_destruct();
    } else if (key == LV_KEY_ESC) {
        dialog_destruct();
    } else if (key == KEY_VOL_LEFT_EDIT || key == KEY_VOL_LEFT_SELECT) {
        radio_change_vol(-1);
    } else if (key == KEY_VOL_RIGHT_EDIT || key == KEY_VOL_RIGHT_SELECT) {
        radio_change_vol(1);
    }
}

/* The small message box with one line of big digits across it */
static void open_cb(lv_obj_t *parent) {
    lv_obj_t *box = lv_obj_create(parent);

    lv_obj_remove_style_all(box);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_size(box, LV_PCT(100), LV_PCT(100));
    lv_obj_set_pos(box, 0, 0);
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(box, pad_cb, LV_EVENT_CLICKED, (void *)"Cancel");
    lv_obj_t *panel = lv_obj_create(box);
    lv_obj_remove_style_all(panel);
    lv_obj_add_style(panel, &msg_tiny_style, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    dialog.obj = box;
    unit = 1000000.0;
    lv_obj_set_size(panel, 430, 330);
    lv_obj_center(panel);

    entry = lv_textarea_create(panel);
    lv_obj_remove_style(entry, NULL, LV_STATE_ANY | LV_PART_MAIN);
    lv_obj_set_style_text_color(entry, TC(text), 0);
    lv_obj_set_style_bg_color(entry, TC(text), LV_PART_CURSOR);
    lv_obj_set_style_bg_opa(entry, LV_OPA_COVER, LV_PART_CURSOR);

    lv_textarea_set_one_line(entry, true);
    lv_textarea_set_accepted_chars(entry, "0123456789.");
    lv_textarea_set_max_length(entry, 9);
    lv_textarea_set_placeholder_text(entry, "Freq in MHz");
    lv_obj_clear_flag(entry, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_text_font(entry, &sony_44, 0);

    lv_group_add_obj(keyboard_group, entry);
    lv_obj_add_event_cb(entry, entry_key_cb, LV_EVENT_KEY, NULL);

    lv_obj_set_style_text_align(entry, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_size(entry, lv_pct(100), lv_font_get_line_height(&sony_44));
    lv_obj_align(entry, LV_ALIGN_TOP_MID, 0, 8);

    static const char *keys[] = {
        "7", "8", "9", "MHz",
        "4", "5", "6", "kHz",
        "1", "2", "3", ".",
        "0", "<-", "", ""
    };
    lv_obj_t *pad = lv_obj_create(panel);
    lv_obj_remove_style_all(pad);
    lv_obj_set_size(pad, lv_pct(100), 235);
    lv_obj_align(pad, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_set_layout(pad, LV_LAYOUT_GRID);
    static lv_coord_t cols[] = {LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};
    static lv_coord_t rows[] = {LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};
    lv_obj_set_grid_dsc_array(pad, cols, rows);
    for (int i = 0; i < 16; i++) {
        if (i == 14 || i == 15)
            continue;
        lv_obj_t *b = lv_btn_create(pad);
        lv_obj_set_style_bg_color(b, TC(btn), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_border_color(b, TC(text), 0);
        lv_obj_set_style_radius(b, theme_shape.vision ? 2 : 5, 0);
        int col = i == 13 ? 1 : i % 4;
        int span = i == 13 ? 3 : 1;
        lv_obj_set_grid_cell(b, LV_GRID_ALIGN_STRETCH, col, span,
                             LV_GRID_ALIGN_STRETCH, i / 4, 1);
        if (!keys[i][0]) {
            lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_add_event_cb(b, pad_cb, LV_EVENT_CLICKED, (void *)keys[i]);
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, keys[i]);
        lv_obj_center(l);
    }
    lv_obj_set_style_pad_column(pad, 4, 0);
    lv_obj_set_style_pad_row(pad, 4, 0);
}

static void pad_cb(lv_event_t *e) {
    const char *key = lv_event_get_user_data(e);
    if (!strcmp(key, "MHz")) {
        unit = 1000000.0;
        tune_to_entry();
        dialog_destruct();
    } else if (!strcmp(key, "kHz")) {
        unit = 1000.0;
        tune_to_entry();
        dialog_destruct();
    } else if (!strcmp(key, "Cancel")) {
        if (lv_event_get_target(e) == lv_event_get_current_target(e))
            dialog_destruct();
    } else if (!strcmp(key, "<-")) {
        lv_textarea_del_char(entry);
    } else {
        lv_textarea_add_text(entry, key);
    }
}
