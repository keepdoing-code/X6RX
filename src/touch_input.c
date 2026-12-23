/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  OpenX6X00 - the touch screen of the board: its taps and holds as an LVGL pointer
 *
 *  The panel found at start among the /dev/input/eventN: the one that reports absolute axes
 *  (a capacitive touch of the USB2IIC_CTP_CONTROL kind). Its coordinates, mapped from the
 *  panel's own range onto the display, go to LVGL as LV_INDEV_TYPE_POINTER: the buttons, the
 *  menus and the dialogs take them as they take a mouse. The screensaver's press wakes the
 *  screen through LVGL itself (screen_saver.c's press_cb).
 *
 *  The axes' min and max are asked of the device (EVIOCGABS) at its opening, so any panel's
 *  range maps onto the screen; the last point and the button state are kept between reads.
 */

#include "touch_input.h"

#include "gui_wake.h"

#include "lvgl/lvgl.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <math.h>

#define EVBITS 64            /* the event-type bitmap of EVIOCGBIT(0, ...) covers this many types */

static int             fd = -1;
static lv_indev_drv_t  drv;
static int16_t         last_x, last_y;      /* the display's own pixels */
static lv_indev_state_t state = LV_INDEV_STATE_REL;

/* The panel's axes as it reports them, for the mapping below */
static struct {
    int32_t min, max;
    int     code;
} axes[2];
static int n_axes;
static int mt_slot;
static int mt_id[2] = {-1, -1};
static int mt_x[2], mt_y[2];
static float pinch_distance;
extern void waterfall_touch_pinch(float distance);

static int axis_read(int fd, int code, int32_t *min, int32_t *max) {
    struct input_absinfo ai;

    if (ioctl(fd, EVIOCGABS(code), &ai) < 0) {
        return -1;
    }
    *min = ai.minimum;
    *max = ai.maximum;
    return 0;
}

/* One axis of the panel: the multitouch position first (the panels of this kind report it), the plain one after */
static int axis_try(int fd, const int want[2], int codes[2], int32_t ranges[2][2]) {
    int found = 0;

    for (int i = 0; i < 2; i++) {
        int32_t lo, hi;
        if (axis_read(fd, want[i], &lo, &hi) == 0 && hi > lo) {
                codes[found]  = want[i];
                ranges[found][0] = lo;
                ranges[found][1] = hi;
                found++;
        }
    }
    return found >= 2 ? 2 : -1;
}

static int axis_find(int fd, int codes[2], int32_t ranges[2][2]) {
    static const int mt[2]    = { ABS_MT_POSITION_X, ABS_MT_POSITION_Y };
    static const int plain[2] = { ABS_X, ABS_Y };
    return axis_try(fd, mt, codes, ranges) == 2 ? 2 : axis_try(fd, plain, codes, ranges);
}

static void touch_read(lv_indev_drv_t *drv, lv_indev_data_t *data) {
    struct input_event ev;
    int w = lv_disp_get_hor_res(NULL), h = lv_disp_get_ver_res(NULL);

    while (read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type == EV_ABS && ev.code == ABS_MT_SLOT) {
            mt_slot = ev.value < 2 ? ev.value : 0;
            continue;
        }
        if (ev.type == EV_ABS && ev.code == ABS_MT_TRACKING_ID) {
            mt_id[mt_slot] = ev.value;
            continue;
        }
        if (ev.type == EV_ABS && ev.code == ABS_MT_POSITION_X && mt_slot < 2) {
            mt_x[mt_slot] = ev.value;
        }
        if (ev.type == EV_ABS && ev.code == ABS_MT_POSITION_Y && mt_slot < 2) {
            mt_y[mt_slot] = ev.value;
        }
        if (ev.type == EV_SYN && ev.code == SYN_REPORT &&
            mt_id[0] >= 0 && mt_id[1] >= 0) {
            float dx = (float)(mt_x[0] - mt_x[1]);
            float dy = (float)(mt_y[0] - mt_y[1]);
            float distance = sqrtf(dx * dx + dy * dy);
            if (pinch_distance > 0.0f)
                waterfall_touch_pinch(distance / pinch_distance);
            pinch_distance = distance;
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            pinch_distance = 0.0f;
        }
        if (ev.type == EV_ABS) {
            for (int i = 0; i < n_axes; i++) {
                if (ev.code == axes[i].code) {
                    int32_t v = ev.value - axes[i].min;
                    int32_t span = axes[i].max - axes[i].min;

                    if (i == 0) {
                        last_x = (int16_t)((int64_t)v * w / span);
                    } else {
                        last_y = (int16_t)((int64_t)v * h / span);
                    }
                    if (last_x < 0) last_x = 0;
                    if (last_y < 0) last_y = 0;
                    if (last_x >= w) last_x = w - 1;
                    if (last_y >= h) last_y = h - 1;
                }
            }
        } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
            state = ev.value ? LV_INDEV_STATE_PR : LV_INDEV_STATE_REL;
        }
    }

    data->point.x = last_x;
    data->point.y = last_y;
    data->state   = state;
}

/* The panel: the first /dev/input/eventN with absolute axes and no keys of its own. NULL when there is none */
static int touch_open(void) {
    glob_t g;
    int    found = -1;

    if (glob("/dev/input/event*", 0, NULL, &g) != 0) {
        return -1;
    }
    for (size_t i = 0; i < g.gl_pathc && found < 0; i++) {
        int    fd  = open(g.gl_pathv[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        char   name[64];
        int    codes[2];
        int32_t ranges[2][2];

        if (fd < 0) {
            continue;
        }
        if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) < 0) {
            close(fd);
            continue;
        }
        /* A keyboard or a knob is not a panel, whatever its name */
        unsigned long evbits[EVBITS / (8 * sizeof(long))] = {0};

        /* EVIOCGBIT returns how many bytes it filled, not 0 */
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) > 0 &&
            (evbits[0] & (1UL << EV_ABS))) {
            if (axis_find(fd, codes, ranges) == 2) {
                axes[0].code = codes[0]; axes[0].min = ranges[0][0]; axes[0].max = ranges[0][1];
                axes[1].code = codes[1]; axes[1].min = ranges[1][0]; axes[1].max = ranges[1][1];
                n_axes = 2;
                found  = fd;
                LV_LOG_USER("touch: %s (%s), x %d..%d, y %d..%d", g.gl_pathv[i], name,
                            axes[0].min, axes[0].max, axes[1].min, axes[1].max);
                continue;
            }
        }
        close(fd);
    }
    globfree(&g);
    return found;
}

void touch_input_init(void) {
    fd = touch_open();
    if (fd < 0) {
        LV_LOG_USER("touch: no panel among the input devices");
        return;
    }

    lv_indev_drv_init(&drv);
    drv.type    = LV_INDEV_TYPE_POINTER;
    drv.read_cb = touch_read;
    lv_indev_drv_register(&drv);

    gui_wake_add_fd(fd);   /* a tap wakes the GUI loop at once */
}
