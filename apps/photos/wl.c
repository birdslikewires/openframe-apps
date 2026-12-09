// SPDX-License-Identifier: GPL-3.0-or-later
// Photos: its window, a Wayland toplevel the interface shows under its status bar, or full screen
// while it asks to be (a photo, the slideshow; wl_want_full). Drawn in software
// into one of two shared-memory buffers, a frame at a time, in step with the screen (frame
// callbacks) while something moves, and not at all while nothing does.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "photos.h"
#include "xdg-shell-client-protocol.h"
#include "sprite-pill-v1-client-protocol.h"

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_pointer *ptr;
static struct xdg_wm_base *wm;
static struct wl_surface *surf;
static struct xdg_surface *xsurf;
static struct xdg_toplevel *top;
static struct sprite_pill_v1 *pill; // (an interface without it: the pill just stays)
static bool pill_shown = true;
static bool configured, closed, frame_pending;

int win_h = FULL_H;
static int conf_h = FULL_H;    // as the configure under way says
static bool want_full, waiting, resized;

// Two buffers, each the whole screen's memory, shown as a buffer of the window's height (one made for each height, as it's needed)
static struct wl_shm_pool *pool;
static struct buf { uint32_t *px; bool busy; struct wl_buffer *b[2]; int bh[2]; } bufs[2];
static struct buf *drawing;

#define QN 64
static struct pointer_ev q[QN];
static int qh, qt;
static double px_, py_;

static void push(int kind, uint32_t ms) {
	int n = (qt + 1) % QN;
	if (n == qh) qh = (qh + 1) % QN; // full: the oldest goes
	q[qt] = (struct pointer_ev){ kind, px_, py_, ms };
	qt = n;
}
bool wl_pointer_next(struct pointer_ev *e) {
	if (qh == qt) return false;
	*e = q[qh];
	qh = (qh + 1) % QN;
	return true;
}

static void p_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
	px_ = wl_fixed_to_double(x);
	py_ = wl_fixed_to_double(y);
}
static void p_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {}
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
	px_ = wl_fixed_to_double(x);
	py_ = wl_fixed_to_double(y);
	push(0, t);
}
static void p_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t, uint32_t button, uint32_t state) {
	if (button != BTN_LEFT) return;
	push(state == WL_POINTER_BUTTON_STATE_PRESSED ? 1 : 2, t);
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v) {}
static void p_frame(void *d, struct wl_pointer *p) {}
static void p_axis_source(void *d, struct wl_pointer *p, uint32_t s) {}
static void p_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) {}
static void p_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) {}
static const struct wl_pointer_listener p_lis = { .enter = p_enter, .leave = p_leave, .motion = p_motion, .button = p_button, .axis = p_axis, .frame = p_frame, .axis_source = p_axis_source, .axis_stop = p_axis_stop, .axis_discrete = p_axis_discrete };

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps) {
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !ptr) {
		ptr = wl_seat_get_pointer(s);
		wl_pointer_add_listener(ptr, &p_lis, NULL);
	}
}
static void seat_name(void *d, struct wl_seat *s, const char *n) {}
static const struct wl_seat_listener seat_lis = { .capabilities = seat_caps, .name = seat_name };

static void wm_ping(void *d, struct xdg_wm_base *w, uint32_t serial) { xdg_wm_base_pong(w, serial); }
static const struct xdg_wm_base_listener wm_lis = { .ping = wm_ping };

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
	if (!strcmp(iface, wl_compositor_interface.name)) comp = wl_registry_bind(r, name, &wl_compositor_interface, 4);
	else if (!strcmp(iface, wl_shm_interface.name)) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
	else if (!strcmp(iface, wl_seat_interface.name)) {
		seat = wl_registry_bind(r, name, &wl_seat_interface, ver < 5 ? ver : 5);
		wl_seat_add_listener(seat, &seat_lis, NULL);
	} else if (!strcmp(iface, sprite_pill_v1_interface.name)) {
		pill = wl_registry_bind(r, name, &sprite_pill_v1_interface, 1);
	} else if (!strcmp(iface, xdg_wm_base_interface.name)) {
		wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(wm, &wm_lis, NULL);
	}
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_lis = { .global = reg_global, .global_remove = reg_remove };

static void xs_configure(void *d, struct xdg_surface *s, uint32_t serial) {
	xdg_surface_ack_configure(s, serial);
	configured = true;
	waiting = false; // (any answer will do: the interface's, whatever it chose)
	if (win_h != conf_h) { win_h = conf_h; resized = true; }
}
static const struct xdg_surface_listener xs_lis = { .configure = xs_configure };
static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states) {
	conf_h = h > 0 && h <= FULL_H ? h : FULL_H; // (0: ours to choose)
}
static void top_close(void *d, struct xdg_toplevel *t) { closed = true; }
static const struct xdg_toplevel_listener top_lis = { .configure = top_configure, .close = top_close };

static void buf_release(void *d, struct wl_buffer *b) { ((struct buf *)d)->busy = false; }
static const struct wl_buffer_listener buf_lis;

// The buffer to show k's memory as at height h: made the first time (the window's two heights each have one)
static struct wl_buffer *buf_at(struct buf *k, int h) {
	for (int i = 0; i < 2; i++) if (k->b[i] && k->bh[i] == h) return k->b[i];
	int i = !k->b[0] ? 0 : !k->b[1] ? 1 : k->bh[0] == FULL_H ? 1 : 0; // (a third height: the other than the whole screen's goes)
	if (k->b[i]) wl_buffer_destroy(k->b[i]);
	k->b[i] = wl_shm_pool_create_buffer(pool, (int)((uint8_t *)k->px - (uint8_t *)bufs[0].px), W, h, W * 4, WL_SHM_FORMAT_XRGB8888);
	k->bh[i] = h;
	wl_buffer_add_listener(k->b[i], &buf_lis, k);
	return k->b[i];
}
static const struct wl_buffer_listener buf_lis = { .release = buf_release };

static int make_buffers(void) {
	size_t one = (size_t)W * FULL_H * 4;
	int fd = memfd_create("photos", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, one * 2) < 0) return -1;
	uint8_t *m = mmap(NULL, one * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) return -1;
	pool = wl_shm_create_pool(shm, fd, (int)(one * 2)); // (kept, for the buffers of the other height)
	for (int i = 0; i < 2; i++) bufs[i].px = (uint32_t *)(m + one * i);
	close(fd);
	return 0;
}

int wl_start(bool full) {
	dpy = wl_display_connect(NULL);
	if (!dpy) return -1;
	struct wl_registry *r = wl_display_get_registry(dpy);
	wl_registry_add_listener(r, &reg_lis, NULL);
	wl_display_roundtrip(dpy);
	if (!comp || !shm || !wm) return -1;
	surf = wl_compositor_create_surface(comp);
	xsurf = xdg_wm_base_get_xdg_surface(wm, surf);
	xdg_surface_add_listener(xsurf, &xs_lis, NULL);
	top = xdg_surface_get_toplevel(xsurf);
	xdg_toplevel_add_listener(top, &top_lis, NULL);
	xdg_toplevel_set_title(top, "Photos");
	xdg_toplevel_set_app_id(top, "photos");
	if (full) xdg_toplevel_set_fullscreen(top, NULL); // (the screensaver: so from its first frame)
	want_full = full;
	wl_surface_commit(surf);
	while (!configured && wl_display_dispatch(dpy) >= 0) {}
	if (!configured || make_buffers() < 0) return -1;
	return 0;
}

int wl_fd(void) { return wl_display_get_fd(dpy); }

void wl_want_full(bool full) {
	if (full == want_full) return;
	want_full = full;
	if (full) xdg_toplevel_set_fullscreen(top, NULL);
	else xdg_toplevel_unset_fullscreen(top);
	waiting = true;
	wl_display_flush(dpy);
}
bool wl_settled(void) { return !waiting; }

void wl_pill(bool shown) {
	if (shown == pill_shown || !pill) return;
	pill_shown = shown;
	sprite_pill_v1_set_shown(pill, surf, shown);
	wl_display_flush(dpy);
}
bool wl_resized(void) { bool r = resized; resized = false; return r; }

// Around the main loop's poll: events already read are handled first, then the display's read once it has more
void wl_before_poll(void) {
	while (wl_display_prepare_read(dpy) != 0) wl_display_dispatch_pending(dpy);
	wl_display_flush(dpy);
}
bool wl_after_poll(short revents) {
	if (revents & POLLIN) { if (wl_display_read_events(dpy) < 0) return false; }
	else wl_display_cancel_read(dpy);
	if (wl_display_dispatch_pending(dpy) < 0 || (revents & (POLLERR | POLLHUP))) return false;
	return !closed;
}

uint32_t *wl_frame_begin(void) {
	for (int i = 0; i < 2; i++)
		if (!bufs[i].busy) { drawing = &bufs[i]; return drawing->px; }
	return NULL;
}

static void frame_done(void *d, struct wl_callback *cb, uint32_t t) {
	wl_callback_destroy(cb);
	frame_pending = false;
}
static const struct wl_callback_listener frame_lis = { .done = frame_done };

void wl_frame_end(bool want_next) {
	if (!drawing) return;
	wl_surface_attach(surf, buf_at(drawing, win_h), 0, 0);
	wl_surface_damage_buffer(surf, 0, 0, W, win_h);
	struct wl_callback *cb = wl_surface_frame(surf);
	wl_callback_add_listener(cb, &frame_lis, NULL);
	frame_pending = true;
	(void)want_next;
	wl_surface_commit(surf);
	drawing->busy = true;
	drawing = NULL;
	wl_display_flush(dpy);
}

bool wl_frame_due(void) { return !frame_pending; }
