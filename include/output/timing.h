/*
 * SPDX-FileCopyrightText: 2026 frapank
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef G0WM_TIMING_H
#define G0WM_TIMING_H

#include <wayland-server-core.h>

#include "core/g0wm.h"

void timing_before_frame(Monitor* monitor);
void timing_finish(void);
void timing_init(struct wl_display* display);

#endif
