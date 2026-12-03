/*
 * SPDX-FileCopyrightText: 2026 frapank
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * commit-timing-v1, content shown as close as it can be to the time asked for
 */
#include <stdint.h>
#include <stdlib.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/addon.h>
#include <wlr/util/log.h>

#include "commit-timing-v1-protocol.h"
#include "core/g0wm.h"
#include "core/util.h"
#include "output/monitor.h"
#include "output/timing.h"

constexpr uint64_t TIMING_SECOND = 1'000'000'000;
/* a monitor woken this long after a vblank is past it for sure */
constexpr uint64_t TIMING_WAKE_SLACK = 100'000;
/* the clocks of the monitor and of the system drift apart, and a suspend
 * moves the vblanks, so they are guessed only this close to the last one seen */
constexpr uint64_t TIMING_GRID_SPAN = 500'000'000;

/* a commit held back until its time */
typedef struct {
    struct wl_list link;
    uint32_t seq;
    uint64_t target;
    uint64_t deadline;
} TimedCommit;

typedef struct {
    struct wl_resource* resource;
    struct wlr_surface* surface;
    struct wlr_addon addon;
    struct wl_list commits;
    struct wl_list link;
    bool has_timestamp;
    uint64_t timestamp;
    bool shown;
    struct wl_listener client_commit;
} CommitTimer;

/* a surface looked up in the scene */
typedef struct {
    struct wlr_surface* surface;
    Monitor* monitor;
} TimingSearch;

/* function declarations */
static void timing_bind(struct wl_client* client, void*, uint32_t version, uint32_t id);
static CommitTimer* timing_create(struct wlr_surface* surface);
static void timing_find_monitor(struct wlr_scene_buffer* buffer, int, int, void* data);
static CommitTimer* timing_from_resource(struct wl_resource* resource);
static void timing_handle_addon_destroy(struct wlr_addon* addon);
static void timing_handle_client_commit(struct wl_listener* listener, void*);
static void timing_handle_destroy(struct wl_client*, struct wl_resource* resource);
static void timing_handle_get_timer(struct wl_client* client,
                                    struct wl_resource* manager_resource,
                                    uint32_t id,
                                    struct wl_resource* surface_resource);
static void timing_handle_resource_destroy(struct wl_resource* resource);
static void timing_handle_set_timestamp(struct wl_client*,
                                        struct wl_resource* resource,
                                        uint32_t sec_hi,
                                        uint32_t sec_lo,
                                        uint32_t nsec);
static int timing_handle_timer(int fd, uint32_t, void*);
static void timing_mark_shown(struct wlr_scene_buffer* buffer, int, int, void* data);
static Monitor* timing_monitor(struct wlr_surface* surface);
static uint64_t timing_next_vblank(const Monitor* monitor, uint64_t after);
static uint64_t timing_now(clockid_t clock);
static void timing_release(TimedCommit* commit, struct wlr_surface* surface);
static void timing_schedule(void);

/* variables */
static struct wl_list timing_timers;
static struct wl_event_source* timing_source;
static int timing_fd = -1;
static const struct wlr_addon_interface timing_addon_impl = {
    .name = "wp_commit_timer_v1",
    .destroy = timing_handle_addon_destroy,
};
static const struct wp_commit_timer_v1_interface timing_impl = {
    .set_timestamp = timing_handle_set_timestamp,
    .destroy = timing_handle_destroy,
};
static const struct wp_commit_timing_manager_v1_interface timing_manager_impl = {
    .destroy = timing_handle_destroy,
    .get_timer = timing_handle_get_timer,
};

/* function implementations */

/* the frame monitor is about to draw takes the commits it shows on time */
void timing_before_frame(Monitor* monitor)
{
    const uint64_t now = timing_now(CLOCK_MONOTONIC);
    const uint64_t vblank = timing_next_vblank(monitor, now);
    /* with no steady pace a frame is shown as soon as it is drawn */
    const uint64_t shown = vblank ? vblank : now;
    bool released = false;
    bool held = false;
    CommitTimer* timer;
    TimedCommit* commit;
    TimedCommit* next;

    wl_list_for_each(timer, &timing_timers, link)
        held |= !wl_list_empty(&timer->commits);
    if (!held)
        return;
    /* marked first, a commit let through can change the scene */
    wlr_scene_output_for_each_buffer(monitor->scene_output, timing_mark_shown, monitor);
    wl_list_for_each(timer, &timing_timers, link) {
        if (!timer->shown)
            continue;
        timer->shown = false;
        wl_list_for_each_safe(commit, next, &timer->commits, link) {
            if (commit->target <= shown) {
                timing_release(commit, timer->surface);
                released = true;
            }
        }
    }
    if (released)
        timing_schedule();
}

static void timing_bind(struct wl_client* client, void*, uint32_t version, uint32_t id)
{
    struct wl_resource* resource =
        wl_resource_create(client, &wp_commit_timing_manager_v1_interface, (int)version, id);

    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &timing_manager_impl, nullptr, nullptr);
}

static CommitTimer* timing_create(struct wlr_surface* surface)
{
    CommitTimer* timer = util_calloc(1, sizeof(*timer));

    timer->surface = surface;
    wl_list_init(&timer->commits);
    wl_list_insert(&timing_timers, &timer->link);
    wlr_addon_init(&timer->addon, &surface->addons, nullptr, &timing_addon_impl);
    LISTEN(&surface->events.client_commit, &timer->client_commit, timing_handle_client_commit);
    return timer;
}

static void timing_find_monitor(struct wlr_scene_buffer* buffer, int, int, void* data)
{
    TimingSearch* search = data;
    struct wlr_scene_surface* scene_surface;
    Monitor* monitor;

    if (search->monitor || !buffer->primary_output ||
        !(scene_surface = wlr_scene_surface_try_from_buffer(buffer)) ||
        scene_surface->surface != search->surface)
        return;
    wl_list_for_each(monitor, &monitors, link)
        if (monitor->scene_output == buffer->primary_output)
            search->monitor = monitor;
}

void timing_finish(void)
{
    if (timing_source)
        wl_event_source_remove(timing_source);
    if (timing_fd >= 0)
        close(timing_fd);
    timing_source = nullptr;
    timing_fd = -1;
}

/* nullptr once the surface is gone, which the client is told about */
static CommitTimer* timing_from_resource(struct wl_resource* resource)
{
    CommitTimer* timer = wl_resource_get_user_data(resource);

    if (!timer)
        wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_SURFACE_DESTROYED,
                               "the wl_surface was destroyed");
    return timer;
}

/* the held commits go away with the surface, they are not let through */
static void timing_handle_addon_destroy(struct wlr_addon* addon)
{
    CommitTimer* timer = wl_container_of(addon, timer, addon);
    TimedCommit* commit;
    TimedCommit* next;

    wl_list_remove(&timer->client_commit.link);
    wl_list_remove(&timer->link);
    wlr_addon_finish(&timer->addon);
    if (timer->resource)
        wl_resource_set_user_data(timer->resource, nullptr);
    wl_list_for_each_safe(commit, next, &timer->commits, link)
        free(commit);
    free(timer);
    timing_schedule();
}

/* hold back a commit until its time comes, one already due goes on */
static void timing_handle_client_commit(struct wl_listener* listener, void*)
{
    CommitTimer* timer = wl_container_of(listener, timer, client_commit);
    const uint64_t now = timing_now(CLOCK_MONOTONIC);

    if (!timer->has_timestamp)
        return;
    timer->has_timestamp = false;
    if (timer->timestamp <= now)
        return;

    TimedCommit* commit = util_calloc(1, sizeof(*commit));
    commit->seq = wlr_surface_lock_pending(timer->surface);
    commit->target = commit->deadline = timer->timestamp;
    /* the frame after the vblank before the target shows it on time, so an
     * idle monitor is woken then */
    Monitor* monitor = timing_monitor(timer->surface);
    const uint64_t vblank = monitor ? timing_next_vblank(monitor, commit->target - 1) : 0;
    if (vblank)
        commit->deadline =
            MIN(commit->target, vblank - monitor->vblank_period_ns +
                                    MIN(TIMING_WAKE_SLACK, monitor->vblank_period_ns));
    wl_list_insert(timer->commits.prev, &commit->link);
    timing_schedule();
}

static void timing_handle_destroy(struct wl_client*, struct wl_resource* resource)
{
    wl_resource_destroy(resource);
}

static void timing_handle_get_timer(struct wl_client* client,
                                    struct wl_resource* manager_resource,
                                    uint32_t id,
                                    struct wl_resource* surface_resource)
{
    struct wlr_surface* surface = wlr_surface_from_resource(surface_resource);
    struct wlr_addon* addon = wlr_addon_find(&surface->addons, nullptr, &timing_addon_impl);
    CommitTimer* timer = addon ? wl_container_of(addon, timer, addon) : nullptr;
    struct wl_resource* resource;

    if (timer && timer->resource) {
        wl_resource_post_error(manager_resource,
                               WP_COMMIT_TIMING_MANAGER_V1_ERROR_COMMIT_TIMER_EXISTS,
                               "the wl_surface has a commit timer already");
        return;
    }
    if (!(resource = wl_resource_create(client, &wp_commit_timer_v1_interface,
                                        wl_resource_get_version(manager_resource), id))) {
        wl_client_post_no_memory(client);
        return;
    }
    /* the state is the surface's, a new timer finds it as the last one left it */
    if (!timer)
        timer = timing_create(surface);
    timer->resource = resource;
    wl_resource_set_implementation(resource, &timing_impl, timer, timing_handle_resource_destroy);
}

/* the timestamp and the held commits stay, they belong to the surface */
static void timing_handle_resource_destroy(struct wl_resource* resource)
{
    CommitTimer* timer = wl_resource_get_user_data(resource);

    if (timer)
        timer->resource = nullptr;
}

static void timing_handle_set_timestamp(struct wl_client*,
                                        struct wl_resource* resource,
                                        uint32_t sec_hi,
                                        uint32_t sec_lo,
                                        uint32_t nsec)
{
    CommitTimer* timer = timing_from_resource(resource);
    const uint64_t sec = (uint64_t)sec_hi << 32 | sec_lo;

    if (!timer)
        return;
    if (timer->has_timestamp) {
        wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_TIMESTAMP_EXISTS,
                               "the commit has a timestamp already");
        return;
    }
    if (nsec >= TIMING_SECOND || sec > (UINT64_MAX - nsec) / TIMING_SECOND) {
        wl_resource_post_error(resource, WP_COMMIT_TIMER_V1_ERROR_INVALID_TIMESTAMP,
                               "the timestamp is not a valid time");
        return;
    }
    timer->has_timestamp = true;
    timer->timestamp = sec * TIMING_SECOND + nsec;
}

/* commits due by the clock go, the others wake the monitor that shows them */
static int timing_handle_timer(int fd, uint32_t, void*)
{
    uint64_t expirations;
    CommitTimer* timer;
    TimedCommit* commit;
    TimedCommit* next;

    if (read(fd, &expirations, sizeof(expirations)) != sizeof(expirations))
        return 0;
    const uint64_t now = timing_now(CLOCK_MONOTONIC);
    wl_list_for_each(timer, &timing_timers, link) {
        wl_list_for_each_safe(commit, next, &timer->commits, link) {
            if (commit->target <= now) {
                timing_release(commit, timer->surface);
            } else if (commit->deadline <= now) {
                Monitor* monitor = timing_monitor(timer->surface);
                commit->deadline = commit->target;
                if (monitor)
                    wlr_output_schedule_frame(monitor->wlr_output);
            }
        }
    }
    timing_schedule();
    return 0;
}

static void timing_mark_shown(struct wlr_scene_buffer* buffer, int, int, void* data)
{
    Monitor* monitor = data;
    struct wlr_scene_surface* scene_surface;
    struct wlr_addon* addon;

    if (buffer->primary_output != monitor->scene_output ||
        !(scene_surface = wlr_scene_surface_try_from_buffer(buffer)) ||
        !(addon = wlr_addon_find(&scene_surface->surface->addons, nullptr, &timing_addon_impl)))
        return;
    CommitTimer* timer = wl_container_of(addon, timer, addon);
    timer->shown = true;
}

void timing_init(struct wl_display* display)
{
    wl_list_init(&timing_timers);
    if ((timing_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK)) < 0 ||
        !(timing_source = wl_event_loop_add_fd(event_loop, timing_fd, WL_EVENT_READABLE,
                                               timing_handle_timer, nullptr)) ||
        !wl_global_create(display, &wp_commit_timing_manager_v1_interface, 1, nullptr, timing_bind))
        wlr_log(WLR_ERROR, "commit-timing-v1 is not available");
}

/* the monitor that shows the surface the most, as for fifo. nullptr when it
 * is hidden, its commits then wait for the clock and wake no monitor */
static Monitor* timing_monitor(struct wlr_surface* surface)
{
    TimingSearch search = { .surface = surface };

    wlr_scene_node_for_each_buffer(&scene->tree.node, timing_find_monitor, &search);
    return search.monitor;
}

/* the vblank a frame latched at the time shows at, 0 when the monitor keeps
 * no steady pace. A vblank is stamped when its frame starts to show, after
 * the flip event, so the one stamped last is flipped already */
static uint64_t timing_next_vblank(const Monitor* monitor, uint64_t after)
{
    const uint64_t period = monitor->vblank_period_ns;
    const uint64_t last = monitor->last_vblank_ns;

    if (!period || monitor->wlr_output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED ||
        timing_now(CLOCK_BOOTTIME) - monitor->vblank_seen_ns > TIMING_GRID_SPAN)
        return 0;
    if (after < last)
        return last + period;
    if (after - last > TIMING_GRID_SPAN)
        return 0;
    return last + ((after - last) / period + 1) * period;
}

static uint64_t timing_now(clockid_t clock)
{
    struct timespec now;

    clock_gettime(clock, &now);
    return (uint64_t)now.tv_sec * TIMING_SECOND + (uint64_t)now.tv_nsec;
}

static void timing_release(TimedCommit* commit, struct wlr_surface* surface)
{
    const uint32_t seq = commit->seq;

    wl_list_remove(&commit->link);
    free(commit);
    wlr_surface_unlock_cached(surface, seq);
}

/* the timer is set for the first commit to look at again */
static void timing_schedule(void)
{
    uint64_t first = UINT64_MAX;
    struct itimerspec spec = {};
    CommitTimer* timer;
    TimedCommit* commit;

    wl_list_for_each(timer, &timing_timers, link)
        wl_list_for_each(commit, &timer->commits, link)
            first = MIN(first, commit->deadline);
    if (first != UINT64_MAX) {
        spec.it_value.tv_sec = (time_t)(first / TIMING_SECOND);
        spec.it_value.tv_nsec = (long)(first % TIMING_SECOND);
    }
    timerfd_settime(timing_fd, TFD_TIMER_ABSTIME, &spec, nullptr);
}
