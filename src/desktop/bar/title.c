/*
 * SPDX-FileCopyrightText: dwl-patches contributors
 * SPDX-FileCopyrightText: 2026 frapank
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * the title bar of each window, with its window buttons
 */

#include <drwl.h>
#include <math.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

#include "core/g0wm.h"
#include "core/settings.h"
#include "desktop/bar/bar.h"
#include "desktop/bar/title.h"
#include "desktop/traypopup.h"
#include "input/pointer.h"
#include "internal.h"
#include "output/lock.h"
#include "output/monitor.h"
#include "output/privacy.h"
#include "render/buffer.h"
#include "render/opacity.h"
#include "window/client.h"
#include "window/layout.h"

enum TitleButton { TITLE_BUTTON_CLOSE, TITLE_BUTTON_FULLSCREEN, TITLE_BUTTON_COUNT };

/* variables */
static WindowClient* bar_buttons_visible;
static struct wl_event_source* bar_buttons_timer;

/* function implementations */
/* the top tab, or the focused client */
static int bar_title_selected(WindowClient* client)
{
    Monitor* monitor = client->monitor;

    return client == (monitor->layouts[monitor->selected_layout_index]->arrange == layout_tabbed &&
                              !client->is_floating
                          ? layout_tab_top(monitor)
                          : client_top(monitor));
}

static int bar_title_button_size(Monitor* monitor, int height)
{
    const int font_height = monitor->draw_context->font->height;
    const int size = settings->windows.title_button_size;

    return size ? (int)fmin(height, fmax(1, round((double)size * monitor->wlr_output->scale)))
                : MIN(MAX(font_height * 3 / 5, 4), height);
}

static double bar_title_button_gap(Monitor* monitor)
{
    const int gap = settings->windows.title_button_gap;
    return gap < 0 ? MAX(2, monitor->draw_context->font->height / 4)
                   : round((double)gap * monitor->wlr_output->scale);
}

/* space taken up by the buttons, including the inset from the edge */
static int bar_title_buttons(WindowClient* client,
                             int width,
                             int height,
                             struct wlr_box buttons[TITLE_BUTTON_COUNT])
{
    const int font_height = client->monitor->draw_context->font->height;
    const int size = bar_title_button_size(client->monitor, height);
    const int gap = (int)fmin(width, bar_title_button_gap(client->monitor));
    const bool enabled[] = { settings->windows.title_close, settings->windows.title_maximize };
    const bool on_left = settings->windows.title_button_side == TITLE_BUTTON_LEFT;
    const int available = client->is_fullscreen ? width : (width - 1) / 2;
    int reserved = 0;
    int64_t inset = font_height / 2;
    for (int i = 0; i < TITLE_BUTTON_COUNT; i++) {
        const int64_t inner = inset + size;
        if (!enabled[i] || inner > available) {
            buttons[i] = (struct wlr_box){};
            continue;
        }
        reserved = (int)inner;
        buttons[i] = (struct wlr_box){ on_left ? (int)inset : width - reserved, (height - size) / 2,
                                       size, size };
        inset = inner + gap;
    }
    return reserved;
}

static void bar_paint_title_buttons(Monitor* monitor,
                                    const struct wlr_box buttons[TITLE_BUTTON_COUNT])
{
    const double radius = settings->windows.title_close_radius < 0
                              ? (double)settings->windows.corner_radius
                              : settings->windows.title_close_radius;
    const uint32_t colors[] = { settings->windows.title_close_color,
                                settings->windows.title_maximize_color };
    for (int i = 0; i < TITLE_BUTTON_COUNT; i++) {
        if (buttons[i].width)
            bar_draw_rounded_rect(monitor, buttons[i], radius * monitor->wlr_output->scale, false,
                                  settings->windows.corner_style == CORNER_STYLE_SQUIRCLE,
                                  colors[i]);
    }
}

/* draws the title bar of client into buffer */
static void bar_paint_title_bar(WindowClient* client, RenderBuffer* buffer, int for_sharing)
{
    Monitor* monitor = client->monitor;
    const int buffer_width = buffer->base.width;
    const int buffer_height = buffer->base.height;

    const int is_selected = bar_title_selected(client);
    const int scheme_index = client->is_urgent ? COLOR_SCHEME_TITLE_URGENT
                             : is_selected     ? COLOR_SCHEME_TITLE_SELECTED
                                               : COLOR_SCHEME_TITLE;
    const int is_tab = monitor->layouts[monitor->selected_layout_index]->arrange == layout_tabbed &&
                       !client->is_floating &&
                       client->title_width < client->geometry.width - 2 * (int)client->border_width;
    const uint32_t foreground = settings_scheme(scheme_index)[ColFg];
    const char* title = for_sharing ? privacy_share_title(client) : client_get_title(client);
    struct wlr_box buttons[TITLE_BUTTON_COUNT];
    const int reserved = bar_title_buttons(client, buffer_width, buffer_height, buttons);
    const bool on_left = settings->windows.title_button_side == TITLE_BUTTON_LEFT;
    const int text_left = on_left ? reserved : 0;
    const int text_end = on_left ? buffer_width : buffer_width - reserved;
    const int dot_size = MAX(monitor->draw_context->font->height / 3, 3);

    uint32_t private_dot_color;
    const int has_private_dot = bar_private_dot(client, &private_dot_color);
    const int dot_count = !!client->is_floating + has_private_dot;
    int text_start = text_left + monitor->draw_context->font->height / 2 +
                     dot_count * (dot_size + monitor->draw_context->font->height / 3);
    if (settings->windows.title_center) {
        const int text_width = (int)drwl_font_getwidth(monitor->draw_context, title);
        text_start = MAX(MIN((buffer_width - text_width) / 2,
                             text_end - monitor->draw_context->font->height / 2 - text_width),
                         text_start);
    }

    drwl_setimage(monitor->draw_context, buffer->image);
    drwl_setscheme(monitor->draw_context,
                   for_sharing ? bar_opaque_scheme(scheme_index) : settings_scheme(scheme_index));
    if (text_end > text_start) {
        drwl_text(monitor->draw_context, text_left, 0, text_end - text_left, buffer_height,
                  text_start - text_left, title, 0);
        if (reserved)
            drwl_rect(monitor->draw_context, on_left ? 0 : text_end, 0, reserved, buffer_height, 1,
                      1);
    } else {
        drwl_rect(monitor->draw_context, 0, 0, buffer_width, buffer_height, 1, 1);
    }

    if (has_private_dot)
        bar_draw_pill(monitor, text_start - dot_size - monitor->draw_context->font->height / 3,
                      (buffer_height - dot_size) / 2, dot_size, dot_size,
                      bar_private_radius(dot_size), 0, private_dot_color);
    if (client->is_floating)
        bar_draw_pill(
            monitor, text_start - dot_count * (dot_size + monitor->draw_context->font->height / 3),
            (buffer_height - dot_size) / 2, dot_size, dot_size, dot_size / 2.0, 0, foreground);
    if (is_tab && client->title_x)
        bar_draw_pill(monitor, 0, buffer_height / 4, (int)MAX(monitor->wlr_output->scale, 1),
                      buffer_height - buffer_height / 2, 0, 0,
                      bar_fade(settings->look.colors[COLOR_SCHEME_TITLE][ColFg]));
    if (settings->windows.title_buttons_always_visible || client == bar_buttons_visible)
        bar_paint_title_buttons(monitor, buttons);
}

static void bar_paint_fullscreen_buttons(WindowClient* client, RenderBuffer* buffer)
{
    const int width = buffer->base.width;
    const int height = buffer->base.height;
    const pixman_box32_t box = { 0, 0, width, height };
    const pixman_color_t clear = {};
    struct wlr_box buttons[TITLE_BUTTON_COUNT];

    pixman_image_fill_boxes(PIXMAN_OP_SRC, buffer->image, &clear, 1, &box);
    drwl_setimage(client->monitor->draw_context, buffer->image);
    bar_title_buttons(client, width, height, buttons);
    bar_paint_title_buttons(client->monitor, buttons);
}

static bool bar_title_allowed(WindowClient* client)
{
    return client->is_fullscreen
               ? settings->windows.title_buttons_fullscreen &&
                     (settings->windows.title_close || settings->windows.title_maximize)
               : settings->windows.title_bar;
}

static int bar_title_buffer_width(WindowClient* client)
{
    return (int)((double)client->title_width * client->monitor->wlr_output->scale);
}

/* Renders the client's own title bar. In the tabbed layout every client of the
 * group shares one row, so these end up drawn side by side as tabs. */
void bar_draw_title_bar(WindowClient* client)
{
    if (client->monitor && client->monitor->layout_pending)
        return;
    client->title_update_pending = false;
    if (!client->title_scene_buffer)
        return;
    Monitor* monitor = client->monitor;

    bar_place_title_bar(client);
    if (!monitor || !bar_title_allowed(client) || client->title_width <= 0 ||
        !client->scene->node.enabled) {
        bar_title_forget(client);
        wlr_scene_node_set_enabled(&client->title_scene_buffer->node, 0);
        return;
    }

    if (client->is_fullscreen && client != bar_buttons_visible) {
        wlr_scene_node_set_enabled(&client->title_scene_buffer->node, 0);
        return;
    }
    const int buffer_width = bar_title_buffer_width(client);
    const int buffer_height = monitor->titlebar_metrics.height_px;
    if (buffer_width != client->title_buffer_width_px) {
        buffer_pool_drop(client->title_buffer_pool, LENGTH(client->title_buffer_pool));
        client->title_buffer_width_px = buffer_width;
    }
    RenderBuffer* buffer = buffer_get(client->title_buffer_pool, LENGTH(client->title_buffer_pool),
                                      buffer_width, buffer_height);
    if (!buffer)
        return;
    if (client->is_fullscreen) {
        bar_paint_fullscreen_buttons(client, buffer);
    } else {
        bar_paint_title_bar(client, buffer, 0);
        if (client->is_private) {
            RenderBuffer* shared =
                bar_share_buffer(client->capture_buffer_pool, buffer_width, buffer_height);
            if (shared) {
                bar_paint_title_bar(client, shared, 1);
                wlr_buffer_unlock(&shared->base);
            }
        }
    }

    wlr_scene_node_set_enabled(&client->title_scene_buffer->node, 1);
    wlr_scene_buffer_set_opacity(client->title_scene_buffer,
                                 opacity_part_current(settings->opacity.title));
    buffer_apply(client->title_scene_buffer, buffer);
    wlr_buffer_unlock(&buffer->base);
}

static bool bar_title_local_position(WindowClient* client, double* x, double* y, bool outside)
{
    struct wlr_scene_buffer* title = client->title_scene_buffer;
    int title_x, title_y;

    if (!client->monitor || !title || !bar_title_allowed(client))
        return false;
    if (client->is_fullscreen) {
        if (!wlr_scene_node_coords(&client->scene->node, &title_x, &title_y))
            return false;
        title_x += title->node.x;
        title_y += title->node.y;
    } else if (!wlr_scene_node_coords(&title->node, &title_x, &title_y)) {
        return false;
    }
    *x -= title_x;
    *y -= title_y;
    return outside || (*x >= 0 && *x < title->dst_width && *y >= 0 && *y < title->dst_height);
}

static enum TitleButton bar_title_local_button_at(WindowClient* client,
                                                  double x,
                                                  double y,
                                                  double proximity)
{
    const int width = bar_title_buffer_width(client);
    const int height = client->monitor->titlebar_metrics.height_px;
    if (width <= 0 || height <= 0)
        return TITLE_BUTTON_COUNT;
    struct wlr_box buttons[TITLE_BUTTON_COUNT];
    bar_title_buttons(client, width, height, buttons);

    const double scale_x = (double)client->title_scene_buffer->dst_width / width;
    const double scale_y = (double)client->title_scene_buffer->dst_height / height;
    for (int i = 0; i < TITLE_BUTTON_COUNT; i++) {
        const struct wlr_box box = buttons[i];
        if (!box.width)
            continue;
        const double dx = fmax(fmax(box.x * scale_x - x, x - (box.x + box.width) * scale_x), 0);
        const double dy = fmax(fmax(box.y * scale_y - y, y - (box.y + box.height) * scale_y), 0);
        if (dx * dx + dy * dy <= proximity * proximity)
            return i;
    }
    return TITLE_BUTTON_COUNT;
}

static enum TitleButton bar_title_button_at(WindowClient* client,
                                            double x,
                                            double y,
                                            double proximity,
                                            bool outside)
{
    if (!bar_title_local_position(client, &x, &y, outside))
        return TITLE_BUTTON_COUNT;
    return bar_title_local_button_at(client, x, y, proximity);
}

static bool bar_title_accepts_input(struct wlr_scene_buffer* buffer, double* x, double* y)
{
    WindowClient* client = buffer->node.data;

    return !client->is_fullscreen ||
           bar_title_local_button_at(client, *x, *y, 0) != TITLE_BUTTON_COUNT;
}

int bar_on_title_bar(WindowClient* client, double pointer_x, double pointer_y)
{
    return !client->is_fullscreen &&
           bar_title_local_position(client, &pointer_x, &pointer_y, false);
}

int bar_title_click(WindowClient* client, double pointer_x, double pointer_y)
{
    if (!client->title_scene_buffer || !client->title_scene_buffer->node.enabled)
        return 0;
    switch (bar_title_button_at(client, pointer_x, pointer_y, 0, false)) {
        case TITLE_BUTTON_CLOSE:
            client_send_close(client);
            return 1;
        case TITLE_BUTTON_FULLSCREEN:
            client_set_fullscreen(client, !client->is_fullscreen);
            return 1;
        case TITLE_BUTTON_COUNT:
            if (!bar_on_title_bar(client, pointer_x, pointer_y))
                return 0;
            input_title_grab(client);
            return 1;
    }
    return 0;
}

void bar_title_reset(void)
{
    if (bar_buttons_timer)
        wl_event_source_remove(bar_buttons_timer);
    bar_buttons_timer = nullptr;
    bar_buttons_visible = nullptr;
}

void bar_title_forget(WindowClient* client)
{
    if (client == bar_buttons_visible)
        bar_title_reset();
}

static void bar_title_show_buttons(WindowClient* client)
{
    WindowClient* previous = bar_buttons_visible;

    bar_title_reset();
    bar_buttons_visible = client;
    if (previous == client)
        return;
    if (previous)
        bar_draw_title_bar(previous);
    if (client)
        bar_draw_title_bar(client);
}

static int bar_title_hide_buttons(void*)
{
    bar_title_show_buttons(nullptr);
    return 0;
}

/* A nearby window can reveal its buttons only if the button itself is exposed. */
static bool bar_title_button_exposed(WindowClient* client, enum TitleButton button)
{
    struct wlr_scene_buffer* title = client->title_scene_buffer;
    const int width = bar_title_buffer_width(client);
    const int height = client->monitor->titlebar_metrics.height_px;
    struct wlr_box buttons[TITLE_BUTTON_COUNT];
    int x, y;
    if (!wlr_scene_node_coords(&title->node, &x, &y))
        return false;
    bar_title_buttons(client, width, height, buttons);
    const struct wlr_box box = buttons[button];
    const double center_x = x + (box.x + box.width / 2.0) * title->dst_width / width;
    const double center_y = y + (box.y + box.height / 2.0) * title->dst_height / height;
    WindowClient* owner;
    input_node_at(center_x, center_y, nullptr, &owner, nullptr, nullptr, nullptr);
    return owner == client;
}

static WindowClient* bar_title_hovered_client(WindowClient* client, double x, double y)
{
    if (lock_active || traypopup_active())
        return nullptr;
    const double proximity = settings->windows.title_close_proximity;
    const bool outside = settings->windows.title_buttons_outside;
    const bool always = settings->windows.title_buttons_always_visible;
    if (client && (client->is_fullscreen || !always) &&
        bar_title_button_at(client, x, y, proximity, client->is_fullscreen || outside) !=
            TITLE_BUTTON_COUNT)
        return client;

    const bool nearby = outside && !always && proximity > 0;
    if (!nearby && (client || !settings->windows.title_buttons_fullscreen))
        return nullptr;
    Monitor* monitor = monitor_at(x, y);
    if (!monitor)
        return nullptr;
    if (!client) {
        LayerSurface* layer;
        input_node_at(x, y, nullptr, nullptr, &layer, nullptr, nullptr);
        if (layer)
            return nullptr;
        /* There may be no surface under the pointer in a fullscreen margin. */
        WindowClient* top = client_top(monitor);
        if (top && top->is_fullscreen &&
            bar_title_button_at(top, x, y, proximity, true) != TITLE_BUTTON_COUNT)
            return top;
    }
    if (!nearby || (client && client_is_unmanaged(client)))
        return nullptr;

    WindowClient* other;
    wl_list_for_each(other, &focus_stack, focus_link) {
        if (other == client || other->monitor != monitor || other->is_fullscreen)
            continue;
        const enum TitleButton button = bar_title_button_at(other, x, y, proximity, true);
        if (button != TITLE_BUTTON_COUNT && bar_title_button_exposed(other, button))
            return other;
    }
    return nullptr;
}

void bar_title_hover(WindowClient* client, double pointer_x, double pointer_y)
{
    WindowClient* hovered = bar_title_hovered_client(client, pointer_x, pointer_y);

    if (hovered) {
        bar_title_show_buttons(hovered);
    } else if (bar_buttons_visible) {
        if (!lock_active && settings->windows.title_close_timeout) {
            if (bar_buttons_timer)
                return;
            bar_buttons_timer =
                wl_event_loop_add_timer(event_loop, bar_title_hide_buttons, nullptr);
            if (bar_buttons_timer &&
                wl_event_source_timer_update(bar_buttons_timer,
                                             settings->windows.title_close_timeout) == 0)
                return;
        }
        bar_title_show_buttons(nullptr);
    }
}

/* Sizes and places the client's title bar. It spans the whole window, except
 * in the tabbed layout where each client of the group only gets its own slice
 * of the shared row - which is what turns the title bars into tabs. */
void bar_place_title_bar(WindowClient* client)
{
    Monitor* monitor = client->monitor;

    if (!client->title_scene_buffer || !monitor || monitor->layout_pending)
        return;

    int slice_x = 0;
    int slice_width = client->geometry.width - 2 * (int)client->border_width;
    int height = bar_title_height(client);
    if (client->is_fullscreen) {
        /* if both buttons do not fit, leave room for the first one */
        const int font_height = monitor->draw_context->font->height;
        const int size = bar_title_button_size(monitor, monitor->titlebar_metrics.height_px);
        const double scale = monitor->wlr_output->scale;
        const double first_px = (double)size + font_height / 2;
        double strip_width = ceil(first_px / scale);
        if (settings->windows.title_close && settings->windows.title_maximize) {
            const double both_px = first_px + size + bar_title_button_gap(monitor);
            const double both_width = ceil(both_px / scale);
            if (both_width <= slice_width)
                strip_width = both_width;
        }
        slice_width = (int)fmin(slice_width, strip_width);
        if (settings->windows.title_button_side == TITLE_BUTTON_RIGHT)
            slice_x = client->geometry.width - slice_width;
        height = monitor->titlebar_metrics.logical_height;
    } else if (monitor->layouts[monitor->selected_layout_index]->arrange == layout_tabbed &&
               !client->is_floating) {
        int tab_index = 0;
        int tab_count = 0;
        WindowClient* other_client;

        wl_list_for_each(other_client, &clients, link) {
            if (!VISIBLEON(other_client, monitor) || other_client->is_floating ||
                other_client->is_fullscreen)
                continue;
            if (other_client == client)
                tab_index = tab_count;
            tab_count++;
        }
        if (tab_count) {
            slice_x = slice_width * tab_index / tab_count;
            slice_width = slice_width * (tab_index + 1) / tab_count - slice_x;
        }
    }

    client->title_x = slice_x;
    client->title_width = slice_width;
    wlr_scene_node_set_position(&client->title_scene_buffer->node,
                                (int)client->border_width + slice_x, (int)client->border_width);
    client->title_scene_buffer->point_accepts_input = bar_title_accepts_input;
    wlr_scene_buffer_set_dest_size(client->title_scene_buffer, MAX(slice_width, 1), height);
}

int bar_title_height(WindowClient* client)
{
    return settings->windows.title_bar && client->monitor && !client->is_fullscreen
               ? client->monitor->titlebar_metrics.logical_height
               : 0;
}

/* layout_arrange() leaves floating clients alone, and no client redraws a title
 * bar, so both are done by hand here */
void bar_toggle_title_bars(const ActionArg*)
{

    settings->windows.title_bar = !settings->windows.title_bar;
    if (!settings->windows.title_bar)
        bar_title_reset();

    Monitor* monitor;
    wl_list_for_each(monitor, &monitors, link)
        layout_arrange(monitor);
    WindowClient* client;
    wl_list_for_each(client, &clients, link) {
        if (client->monitor && client->is_floating && !client->is_fullscreen)
            client_resize(client, client->geometry, 1);
    }
    bar_draw_all();

    wl_list_for_each(monitor, &monitors, link) {
        if (monitor->wlr_output->enabled)
            wlr_output_schedule_frame(monitor->wlr_output);
    }
}
