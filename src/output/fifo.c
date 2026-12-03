/*
 * SPDX-FileCopyrightText: 2026 frapank
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * fifo-v1, the vsync of games that keeps going when their window is hidden
 */
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/util/addon.h>
#include <wlr/util/log.h>

#include "core/g0wm.h"
#include "core/settings.h"
#include "core/util.h"
#include "fifo-v1-protocol.h"
#include "output/fifo.h"
#include "output/monitor.h"

typedef struct {
    bool set_barrier;
    bool wait_barrier;
} FifoState;

/* a commit held back by the barrier */
typedef struct {
    struct wl_list link;
    uint32_t seq;
} FifoCommit;

typedef struct {
    struct wl_resource* resource;
    struct wlr_surface* surface;
    struct wlr_addon addon;
    struct wlr_surface_synced synced;
    FifoState pending;
    FifoState current;
    struct wl_list commits;
    struct wl_list link;
    bool barrier;
    bool due;
    uint64_t deadline;
    int frame_ms;
    struct wl_listener client_commit;
    struct wl_listener commit;
} Fifo;

/* function declarations */
static void fifo_advance(Fifo* fifo);
static void fifo_bind(struct wl_client* client, void*, uint32_t version, uint32_t id);
static void fifo_clear_due(void);
static Fifo* fifo_create(struct wlr_surface* surface);
static Fifo* fifo_from_resource(struct wl_resource* resource);
static void fifo_handle_addon_destroy(struct wlr_addon* addon);
static void fifo_handle_client_commit(struct wl_listener* listener, void*);
static void fifo_handle_commit(struct wl_listener* listener, void*);
static void fifo_handle_destroy(struct wl_client*, struct wl_resource* resource);
static void fifo_handle_get_fifo(struct wl_client* client,
                                 struct wl_resource* manager_resource,
                                 uint32_t id,
                                 struct wl_resource* surface_resource);
static void fifo_handle_resource_destroy(struct wl_resource* resource);
static void fifo_handle_set_barrier(struct wl_client*, struct wl_resource* resource);
static void fifo_handle_synced_commit(struct wlr_surface_synced* synced);
static int fifo_handle_timer(void*);
static void fifo_handle_wait_barrier(struct wl_client*, struct wl_resource* resource);
static void fifo_mark_drawn(struct wlr_scene_buffer* buffer, int, int, void* data);
static void fifo_move_state(void* destination, void* source);
static uint64_t fifo_now(void);
static void fifo_schedule(void);
static bool fifo_synchronized(struct wlr_surface* surface);

/* variables */
static struct wl_list fifo_surfaces;
static struct wl_event_source* fifo_timer;
static const struct wlr_addon_interface fifo_addon_impl = {
    .name = "wp_fifo_v1",
    .destroy = fifo_handle_addon_destroy,
};
static const struct wlr_surface_synced_impl fifo_synced_impl = {
    .state_size = sizeof(FifoState),
    .move_state = fifo_move_state,
    .commit = fifo_handle_synced_commit,
};
static const struct wp_fifo_v1_interface fifo_impl = {
    .set_barrier = fifo_handle_set_barrier,
    .wait_barrier = fifo_handle_wait_barrier,
    .destroy = fifo_handle_destroy,
};
static const struct wp_fifo_manager_v1_interface fifo_manager_impl = {
    .destroy = fifo_handle_destroy,
    .get_fifo = fifo_handle_get_fifo,
};

/* function implementations */

/* let held commits land, oldest first, until one raises the barrier again.
 * Only the next one in line may go, a commit before it still waiting on
 * something else can raise the barrier when it lands */
static void fifo_advance(Fifo* fifo)
{
    while (!fifo->barrier && !wl_list_empty(&fifo->commits)) {
        FifoCommit* commit = wl_container_of(fifo->commits.next, commit, link);
        const uint32_t seq = commit->seq;

        if (seq != (uint32_t)(fifo->surface->current.seq + 1))
            return;
        wl_list_remove(&commit->link);
        free(commit);
        wlr_surface_unlock_cached(fifo->surface, seq);
    }
}

/* the frame of monitor is out, so the surfaces it shows the most may go on */
void fifo_after_frame(Monitor* monitor)
{
    Fifo* fifo;

    wl_list_for_each(fifo, &fifo_surfaces, link) {
        if (fifo->barrier) {
            wlr_scene_output_for_each_buffer(monitor->scene_output, fifo_mark_drawn, monitor);
            fifo_clear_due();
            return;
        }
    }
}

static void fifo_bind(struct wl_client* client, void*, uint32_t version, uint32_t id)
{
    struct wl_resource* resource =
        wl_resource_create(client, &wp_fifo_manager_v1_interface, (int)version, id);

    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &fifo_manager_impl, nullptr, nullptr);
}

/* not while walking the scene, a commit let through can change it */
static void fifo_clear_due(void)
{
    Fifo* fifo;
    Fifo* next;

    wl_list_for_each_safe(fifo, next, &fifo_surfaces, link) {
        if (!fifo->due)
            continue;
        fifo->due = false;
        fifo->barrier = false;
        fifo_advance(fifo);
    }
    fifo_schedule();
}

static Fifo* fifo_create(struct wlr_surface* surface)
{
    Fifo* fifo = util_calloc(1, sizeof(*fifo));

    if (!wlr_surface_synced_init(&fifo->synced, surface, &fifo_synced_impl, &fifo->pending,
                                 &fifo->current)) {
        free(fifo);
        return nullptr;
    }
    fifo->surface = surface;
    wl_list_init(&fifo->commits);
    wl_list_insert(&fifo_surfaces, &fifo->link);
    wlr_addon_init(&fifo->addon, &surface->addons, nullptr, &fifo_addon_impl);
    LISTEN(&surface->events.client_commit, &fifo->client_commit, fifo_handle_client_commit);
    LISTEN(&surface->events.commit, &fifo->commit, fifo_handle_commit);
    return fifo;
}

void fifo_finish(void)
{
    if (fifo_timer)
        wl_event_source_remove(fifo_timer);
    fifo_timer = nullptr;
}

/* nullptr once the surface is gone, which the client is told about */
static Fifo* fifo_from_resource(struct wl_resource* resource)
{
    Fifo* fifo = wl_resource_get_user_data(resource);

    if (!fifo)
        wl_resource_post_error(resource, WP_FIFO_V1_ERROR_SURFACE_DESTROYED,
                               "the wl_surface was destroyed");
    return fifo;
}

/* the held commits go away with the surface, they are not let through */
static void fifo_handle_addon_destroy(struct wlr_addon* addon)
{
    Fifo* fifo = wl_container_of(addon, fifo, addon);
    FifoCommit* commit;
    FifoCommit* next;

    wl_list_remove(&fifo->client_commit.link);
    wl_list_remove(&fifo->commit.link);
    wl_list_remove(&fifo->link);
    wlr_surface_synced_finish(&fifo->synced);
    wlr_addon_finish(&fifo->addon);
    if (fifo->resource)
        wl_resource_set_user_data(fifo->resource, nullptr);
    wl_list_for_each_safe(commit, next, &fifo->commits, link)
        free(commit);
    free(fifo);
    fifo_schedule();
}

/* hold back a commit that waits while the barrier is up, or while a commit
 * before it, still to land, may raise it */
static void fifo_handle_client_commit(struct wl_listener* listener, void*)
{
    Fifo* fifo = wl_container_of(listener, fifo, client_commit);

    if (!fifo->pending.wait_barrier || fifo_synchronized(fifo->surface) ||
        (!fifo->barrier && wl_list_empty(&fifo->surface->cached)))
        return;
    FifoCommit* commit = util_calloc(1, sizeof(*commit));
    commit->seq = wlr_surface_lock_pending(fifo->surface);
    wl_list_insert(fifo->commits.prev, &commit->link);
}

/* a commit that lands can make a held one the next in line */
static void fifo_handle_commit(struct wl_listener* listener, void*)
{
    Fifo* fifo = wl_container_of(listener, fifo, commit);

    fifo_advance(fifo);
}

static void fifo_handle_destroy(struct wl_client*, struct wl_resource* resource)
{
    wl_resource_destroy(resource);
}

static void fifo_handle_get_fifo(struct wl_client* client,
                                 struct wl_resource* manager_resource,
                                 uint32_t id,
                                 struct wl_resource* surface_resource)
{
    struct wlr_surface* surface = wlr_surface_from_resource(surface_resource);
    struct wlr_addon* addon = wlr_addon_find(&surface->addons, nullptr, &fifo_addon_impl);
    Fifo* fifo = addon ? wl_container_of(addon, fifo, addon) : nullptr;
    struct wl_resource* resource;

    if (fifo && fifo->resource) {
        wl_resource_post_error(manager_resource, WP_FIFO_MANAGER_V1_ERROR_ALREADY_EXISTS,
                               "the wl_surface has a fifo already");
        return;
    }
    if (!(resource = wl_resource_create(client, &wp_fifo_v1_interface,
                                        wl_resource_get_version(manager_resource), id))) {
        wl_client_post_no_memory(client);
        return;
    }
    /* the state is the surface's, a new fifo finds it as the last one left it */
    if (!fifo && !(fifo = fifo_create(surface))) {
        wl_resource_destroy(resource);
        wl_client_post_no_memory(client);
        return;
    }
    fifo->resource = resource;
    wl_resource_set_implementation(resource, &fifo_impl, fifo, fifo_handle_resource_destroy);
}

/* the barrier and the held commits stay, they belong to the surface */
static void fifo_handle_resource_destroy(struct wl_resource* resource)
{
    Fifo* fifo = wl_resource_get_user_data(resource);

    if (fifo)
        fifo->resource = nullptr;
}

static void fifo_handle_set_barrier(struct wl_client*, struct wl_resource* resource)
{
    Fifo* fifo = fifo_from_resource(resource);

    if (fifo)
        fifo->pending.set_barrier = true;
}

/* the barrier goes down after the next frame of the monitor showing the
 * surface, or at hidden_fps when none comes. Never before two frames of the
 * last such monitor, so a late frame is not taken for a hidden window */
static void fifo_handle_synced_commit(struct wlr_surface_synced* synced)
{
    Fifo* fifo = wl_container_of(synced, fifo, synced);

    if (!fifo->current.set_barrier)
        return;
    fifo->due = false;
    if (fifo->barrier)
        return;
    fifo->barrier = true;
    fifo->deadline =
        fifo_now() + (uint64_t)MAX(1000 / settings->misc.hidden_frame_rate, 2 * fifo->frame_ms);
    fifo_schedule();
}

/* no monitor took the barrier down in time, the surface is hidden */
static int fifo_handle_timer(void*)
{
    const uint64_t now = fifo_now();
    Fifo* fifo;

    wl_list_for_each(fifo, &fifo_surfaces, link) {
        if (fifo->barrier && fifo->deadline <= now) {
            fifo->due = true;
            fifo->frame_ms = 0;
        }
    }
    fifo_clear_due();
    return 0;
}

static void fifo_handle_wait_barrier(struct wl_client*, struct wl_resource* resource)
{
    Fifo* fifo = fifo_from_resource(resource);

    if (fifo)
        fifo->pending.wait_barrier = true;
}

void fifo_init(struct wl_display* display)
{
    wl_list_init(&fifo_surfaces);
    if (!(fifo_timer = wl_event_loop_add_timer(event_loop, fifo_handle_timer, nullptr)) ||
        !wl_global_create(display, &wp_fifo_manager_v1_interface, 1, nullptr, fifo_bind))
        wlr_log(WLR_ERROR, "fifo-v1 is not available");
}

static void fifo_mark_drawn(struct wlr_scene_buffer* buffer, int, int, void* data)
{
    Monitor* monitor = data;
    struct wlr_scene_surface* scene_surface = wlr_scene_surface_try_from_buffer(buffer);
    struct wlr_addon* addon;

    if (buffer->primary_output != monitor->scene_output || !scene_surface ||
        !(addon = wlr_addon_find(&scene_surface->surface->addons, nullptr, &fifo_addon_impl)))
        return;
    Fifo* fifo = wl_container_of(addon, fifo, addon);
    /* an output with no refresh, nested or headless, runs at about 60 Hz */
    const uint64_t refresh =
        monitor->wlr_output->refresh > 0 ? (uint64_t)monitor->wlr_output->refresh : 60'000;
    fifo->due = true;
    fifo->frame_ms = (int)((1'000'000 + refresh - 1) / refresh);
}

/* each commit asks for its own barrier */
static void fifo_move_state(void* destination, void* source)
{
    FifoState* from = source;

    *(FifoState*)destination = *from;
    *from = (FifoState){};
}

static uint64_t fifo_now(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1'000'000;
}

/* wake up for the first barrier that no monitor took down */
static void fifo_schedule(void)
{
    uint64_t first = UINT64_MAX;
    Fifo* fifo;

    /* gone after fifo_finish() */
    if (!fifo_timer)
        return;
    wl_list_for_each(fifo, &fifo_surfaces, link)
        if (fifo->barrier)
            first = MIN(first, fifo->deadline);
    if (first == UINT64_MAX) {
        wl_event_source_timer_update(fifo_timer, 0);
        return;
    }
    const uint64_t now = fifo_now();
    wl_event_source_timer_update(fifo_timer, first > now ? (int)(first - now) : 1);
}

/* a synchronized subsurface lands with its parent, the barrier is ignored */
static bool fifo_synchronized(struct wlr_surface* surface)
{
    struct wlr_subsurface* subsurface;

    while ((subsurface = wlr_subsurface_try_from_wlr_surface(surface))) {
        if (subsurface->synchronized)
            return true;
        surface = subsurface->parent;
    }
    return false;
}
