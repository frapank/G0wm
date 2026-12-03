/*
 * SPDX-FileCopyrightText: 2026 frapank
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef G0WM_FIFO_H
#define G0WM_FIFO_H

#include <wayland-server-core.h>

#include "core/g0wm.h"

void fifo_after_frame(Monitor* monitor);
void fifo_finish(void);
void fifo_init(struct wl_display* display);

#endif
