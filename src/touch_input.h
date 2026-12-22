/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  OpenX6X00 - the touch screen of the board (touch_input.c)
 *
 *  Called once at the start, after the display is registered: the panel found among the
 *  /dev/input devices becomes an LVGL pointer. Without one, nothing happens.
 */
#pragma once

void touch_input_init(void);
