/* Shared bits of the spike programs: a tiny Wayland client with one
 * fullscreen xdg toplevel, timing helpers and result lines.
 *
 * Results are printed as "RESULT <key> <value>" lines so that
 * `minis-display test` and a human can both read them; a final
 * "VERDICT <spike> PASS|FAIL|SKIP <reason>" line sums each spike up.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef MINIS_SPIKE_COMMON_H
#define MINIS_SPIKE_COMMON_H

#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

static inline uint64_t spike_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline void spike_result(const char *key, const char *fmt, ...)
{
	va_list ap;
	printf("RESULT %s ", key);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);
}

static inline void spike_verdict(const char *spike, const char *verdict, const char *fmt, ...)
{
	va_list ap;
	printf("VERDICT %s %s ", spike, verdict);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);
}

static int spike_cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

/* Sorts in place; returns the given percentile (0..100). */
static inline uint64_t spike_percentile(uint64_t *v, size_t n, int pct)
{
	if (n == 0)
		return 0;
	qsort(v, n, sizeof(*v), spike_cmp_u64);
	size_t i = (n - 1) * (size_t)pct / 100;
	return v[i];
}

/* A window: wl_surface + xdg toplevel, waits for the first configure. */
struct spike_window {
	struct wl_surface *surface;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *toplevel;
	int32_t width, height; /* from configure, 0 = our choice */
	bool configured;
	bool closed;
};

static void sw_xdg_surface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
	struct spike_window *w = data;
	xdg_surface_ack_configure(s, serial);
	w->configured = true;
}
static const struct xdg_surface_listener sw_xdg_surface_listener = {
	.configure = sw_xdg_surface_configure,
};

static void sw_toplevel_configure(void *data, struct xdg_toplevel *t, int32_t width, int32_t height,
				  struct wl_array *states)
{
	struct spike_window *w = data;
	if (width > 0 && height > 0) {
		w->width = width;
		w->height = height;
	}
}
static void sw_toplevel_close(void *data, struct xdg_toplevel *t)
{
	((struct spike_window *)data)->closed = true;
}
static void sw_toplevel_bounds(void *data, struct xdg_toplevel *t, int32_t w, int32_t h) {}
static void sw_toplevel_caps(void *data, struct xdg_toplevel *t, struct wl_array *caps) {}
static const struct xdg_toplevel_listener sw_toplevel_listener = {
	.configure = sw_toplevel_configure,
	.close = sw_toplevel_close,
	.configure_bounds = sw_toplevel_bounds,
	.wm_capabilities = sw_toplevel_caps,
};

static void sw_ping(void *data, struct xdg_wm_base *b, uint32_t serial)
{
	xdg_wm_base_pong(b, serial);
}
static const struct xdg_wm_base_listener sw_wm_base_listener = { .ping = sw_ping };

static inline int spike_window_create(struct spike_window *w, struct wl_display *dpy,
				      struct wl_compositor *comp, struct xdg_wm_base *wm, const char *title)
{
	memset(w, 0, sizeof(*w));
	xdg_wm_base_add_listener(wm, &sw_wm_base_listener, NULL);
	w->surface = wl_compositor_create_surface(comp);
	w->xdg_surface = xdg_wm_base_get_xdg_surface(wm, w->surface);
	xdg_surface_add_listener(w->xdg_surface, &sw_xdg_surface_listener, w);
	w->toplevel = xdg_surface_get_toplevel(w->xdg_surface);
	xdg_toplevel_add_listener(w->toplevel, &sw_toplevel_listener, w);
	xdg_toplevel_set_title(w->toplevel, title);
	xdg_toplevel_set_app_id(w->toplevel, "minis-spike");
	wl_surface_commit(w->surface);
	while (!w->configured)
		if (wl_display_dispatch(dpy) < 0)
			return -1;
	return 0;
}

static inline void spike_window_destroy(struct spike_window *w)
{
	if (w->toplevel)
		xdg_toplevel_destroy(w->toplevel);
	if (w->xdg_surface)
		xdg_surface_destroy(w->xdg_surface);
	if (w->surface)
		wl_surface_destroy(w->surface);
	memset(w, 0, sizeof(*w));
}

#endif
