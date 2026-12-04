/*
 * SPDX-FileCopyrightText: dwl-patches contributors
 * SPDX-FileCopyrightText: 2026 frapank
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef G0WM_DESKTOP_BAR_BAR_H
#define G0WM_DESKTOP_BAR_BAR_H

#include <drwl.h>
#include <stdint.h>
#include <wlr/types/wlr_scene.h>

#include "core/g0wm.h"
#include "desktop/bar/status.h"

#define TEXTW(monitor, text)                                                                       \
    (drwl_font_getwidth(monitor->draw_context, text) + monitor->horizontal_padding)

/* the status box: bar_draw() and input_handle_button() agree on it to the pixel
 */
#define STATUSW(monitor) (bar_draw_status((monitor), bar_status_text, 0, 0, 0) + 2)

extern char bar_status_text[STATUS_MAX];

bool bar_accepts_input(struct wlr_scene_buffer*, double*, double*);
void bar_finish(void);
void bar_destroy_monitor(Monitor* monitor);
void bar_draw(Monitor* monitor);
void bar_schedule_title_update(Monitor* monitor);
void bar_flush_title_updates(Monitor* monitor);
Monitor* bar_monitor(void);
void bar_draw_all(void);
void bar_draw_selected(void);
int bar_tag_width(Monitor* monitor, Monitor* target, uint32_t tag);
int bar_margin_x(const Monitor* monitor);
int bar_margin_y(const Monitor* monitor);
int bar_section_gap(const Monitor* monitor);
int bar_status_x(const Monitor* monitor, int status_width, int tray_width);
void bar_toggle(const ActionArg*);
void bar_update(Monitor* monitor);

#endif
