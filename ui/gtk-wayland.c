/*
 * GTK UI -- grabbing a relative mouse on Wayland
 *
 * gd_motion_event() keeps a grabbed pointer going by moving it away from the
 * edges of the screen.  Wayland lets no client do that, and the guest's pointer
 * would stop as if at a wall.  So lock the pointer in place, and take the
 * mouse's movements from the compositor instead (the pointer-constraints and
 * relative-pointer protocols).
 *
 * A mouse that reports positions, such as a virtual machine's tablet, gives no
 * movements, and a lock would only stop it.  The pointer is therefore locked
 * only once a motion has come with a movement.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"

#include "ui/gtk.h"
#include "ui/input.h"

#include "ui/pointer-constraints-unstable-v1-client-protocol.h"
#include "ui/relative-pointer-unstable-v1-client-protocol.h"

struct GdWayland {
    GtkDisplayState *s;
    bool ready;
    struct wl_seat *seat;
    bool has_pointer;
    struct wl_pointer *pointer;
    struct zwp_relative_pointer_manager_v1 *relative_manager;
    struct zwp_relative_pointer_v1 *relative;
    struct zwp_pointer_constraints_v1 *constraints;
    bool had_movement; /* since the last motion */
    bool moves;        /* the last motion came with a movement */

    struct zwp_locked_pointer_v1 *lock;
    VirtualConsole *lock_vc;
    bool locked;       /* the compositor has the lock in effect */
    double dx, dy;     /* movement that did not make a pixel of the guest's */
};

/* The lock */

static void gd_wayland_lock_ended(GdWayland *w)
{
    w->locked = false;
    /* The next motion is no movement from where the pointer was before */
    w->s->last_set = FALSE;
}

static void gd_wayland_handle_locked(void *opaque,
                                     struct zwp_locked_pointer_v1 *lock)
{
    GdWayland *w = opaque;

    w->locked = true;
    w->dx = w->dy = 0;
}

static void gd_wayland_handle_unlocked(void *opaque,
                                       struct zwp_locked_pointer_v1 *lock)
{
    gd_wayland_lock_ended(opaque);
}

static const struct zwp_locked_pointer_v1_listener lock_listener = {
    .locked = gd_wayland_handle_locked,
    .unlocked = gd_wayland_handle_unlocked,
};

void gd_wayland_update_lock(GtkDisplayState *s)
{
    GdWayland *w = s->wayland;
    VirtualConsole *vc = s->ptr_owner;
    struct wl_surface *surface;

    if (!w) {
        return;
    }
    if (vc && (!w->pointer || s->menu_open ||
               qemu_input_is_absolute(vc->gfx.dcl.con))) {
        vc = NULL;
    }

    if (w->lock && w->lock_vc != vc) {
        g_clear_pointer(&w->lock, zwp_locked_pointer_v1_destroy);
        w->lock_vc = NULL;
        gd_wayland_lock_ended(w);
    }
    if (w->lock || !vc || !w->moves) {
        return;
    }

    surface = gdk_wayland_window_get_wl_surface(
        gdk_window_get_toplevel(gtk_widget_get_window(vc->gfx.drawing_area)));
    if (!surface) {
        return;
    }
    w->lock = zwp_pointer_constraints_v1_lock_pointer(
        w->constraints, surface, w->pointer, NULL,
        ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    w->lock_vc = vc;
    zwp_locked_pointer_v1_add_listener(w->lock, &lock_listener, w);
}

/* The mouse */

static void gd_wayland_relative_motion(void *opaque,
                                       struct zwp_relative_pointer_v1 *relative,
                                       uint32_t time_hi, uint32_t time_lo,
                                       wl_fixed_t dx, wl_fixed_t dy,
                                       wl_fixed_t dx_unaccel,
                                       wl_fixed_t dy_unaccel)
{
    GdWayland *w = opaque;
    VirtualGfxConsole *gfx;
    int x, y;

    w->had_movement = true;
    if (!w->locked) {
        return;
    }

    gfx = &w->lock_vc->gfx;
    w->dx += wl_fixed_to_double(dx) / gfx->scale_x;
    w->dy += wl_fixed_to_double(dy) / gfx->scale_y;
    x = w->dx;
    y = w->dy;
    if (x || y) {
        w->dx -= x;
        w->dy -= y;
        qemu_input_queue_rel(gfx->dcl.con, INPUT_AXIS_X, x);
        qemu_input_queue_rel(gfx->dcl.con, INPUT_AXIS_Y, y);
        qemu_input_event_sync();
    }
}

static const struct zwp_relative_pointer_v1_listener relative_listener = {
    .relative_motion = gd_wayland_relative_motion,
};

static void gd_wayland_enter(void *opaque, struct wl_pointer *pointer,
                             uint32_t serial, struct wl_surface *surface,
                             wl_fixed_t x, wl_fixed_t y)
{
}

static void gd_wayland_leave(void *opaque, struct wl_pointer *pointer,
                             uint32_t serial, struct wl_surface *surface)
{
}

/* Comes only while the pointer is not locked */
static void gd_wayland_motion(void *opaque, struct wl_pointer *pointer,
                              uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    GdWayland *w = opaque;

    w->moves = w->had_movement;
    w->had_movement = false;
    gd_wayland_update_lock(w->s);
}

static void gd_wayland_button(void *opaque, struct wl_pointer *pointer,
                              uint32_t serial, uint32_t time, uint32_t button,
                              uint32_t state)
{
}

static void gd_wayland_axis(void *opaque, struct wl_pointer *pointer,
                            uint32_t time, uint32_t axis, wl_fixed_t value)
{
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = gd_wayland_enter,
    .leave = gd_wayland_leave,
    .motion = gd_wayland_motion,
    .button = gd_wayland_button,
    .axis = gd_wayland_axis,
};

/* Mice come and go, and the pointer goes with the last one */
static void gd_wayland_update_pointer(GdWayland *w)
{
    if (w->has_pointer && !w->pointer) {
        w->pointer = wl_seat_get_pointer(w->seat);
        wl_pointer_add_listener(w->pointer, &pointer_listener, w);
        w->relative = zwp_relative_pointer_manager_v1_get_relative_pointer(
            w->relative_manager, w->pointer);
        zwp_relative_pointer_v1_add_listener(w->relative, &relative_listener,
                                             w);
    } else if (!w->has_pointer && w->pointer) {
        struct wl_pointer *pointer = w->pointer;

        w->pointer = NULL;
        w->had_movement = w->moves = false;
        gd_wayland_update_lock(w->s);
        g_clear_pointer(&w->relative, zwp_relative_pointer_v1_destroy);
        wl_pointer_destroy(pointer);
    }
}

static void gd_wayland_capabilities(void *opaque, struct wl_seat *seat,
                                    uint32_t capabilities)
{
    GdWayland *w = opaque;

    w->has_pointer = capabilities & WL_SEAT_CAPABILITY_POINTER;
    if (w->ready) {
        gd_wayland_update_pointer(w);
    }
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = gd_wayland_capabilities,
};

/* Setup */

static void gd_wayland_global(void *opaque, struct wl_registry *registry,
                              uint32_t name, const char *interface,
                              uint32_t version)
{
    GdWayland *w = opaque;

    /* GDK's default seat is the first one, too */
    if (!strcmp(interface, wl_seat_interface.name) && !w->seat) {
        w->seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
        wl_seat_add_listener(w->seat, &seat_listener, w);
    } else if (!strcmp(interface,
                       zwp_relative_pointer_manager_v1_interface.name)) {
        w->relative_manager = wl_registry_bind(
            registry, name, &zwp_relative_pointer_manager_v1_interface, 1);
    } else if (!strcmp(interface, zwp_pointer_constraints_v1_interface.name)) {
        w->constraints = wl_registry_bind(
            registry, name, &zwp_pointer_constraints_v1_interface, 1);
    }
}

static void gd_wayland_global_remove(void *opaque,
                                     struct wl_registry *registry,
                                     uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
    .global = gd_wayland_global,
    .global_remove = gd_wayland_global_remove,
};

void gd_wayland_init(GtkDisplayState *s, GdkDisplay *display)
{
    struct wl_display *wl, *wrapper;
    struct wl_event_queue *queue;
    struct wl_registry *registry;
    GdWayland *w;

    if (!GDK_IS_WAYLAND_DISPLAY(display)) {
        return;
    }

    /* With a queue of its own, waiting here calls none of GDK's listeners */
    wl = gdk_wayland_display_get_wl_display(display);
    queue = wl_display_create_queue(wl);
    wrapper = wl_proxy_create_wrapper(wl);
    wl_proxy_set_queue((struct wl_proxy *)wrapper, queue);
    registry = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);

    w = g_new0(GdWayland, 1);
    w->s = s;
    s->wayland = w;
    wl_registry_add_listener(registry, &registry_listener, w);
    wl_display_roundtrip_queue(wl, queue);
    wl_registry_destroy(registry);

    if (w->seat && w->relative_manager && w->constraints) {
        /* Go on in GDK's queue, which what these create inherits */
        wl_proxy_set_queue((struct wl_proxy *)w->relative_manager, NULL);
        wl_proxy_set_queue((struct wl_proxy *)w->constraints, NULL);
        wl_proxy_set_queue((struct wl_proxy *)w->seat, NULL);
        w->ready = true;
        gd_wayland_update_pointer(w);
    } else {
        gd_wayland_cleanup(s);
    }
    wl_event_queue_destroy(queue);
}

void gd_wayland_cleanup(GtkDisplayState *s)
{
    GdWayland *w = s->wayland;

    if (!w) {
        return;
    }
    w->has_pointer = false;
    gd_wayland_update_pointer(w);
    g_clear_pointer(&w->constraints, zwp_pointer_constraints_v1_destroy);
    g_clear_pointer(&w->relative_manager,
                    zwp_relative_pointer_manager_v1_destroy);
    g_clear_pointer(&w->seat, wl_seat_destroy);
    g_clear_pointer(&s->wayland, g_free);
}
