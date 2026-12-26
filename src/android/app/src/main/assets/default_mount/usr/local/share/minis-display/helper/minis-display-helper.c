/*
 * minis-display-helper: carries what a nested Wayland compositor does not
 * forward between the OpenMinis Android host and the guest desktop.
 *
 *  - Android soft keyboard text -> guest text fields (zwp_input_method_v2),
 *    and "a text field is focused" -> show the Android keyboard
 *  - clipboard both ways (zwlr_data_control_v1)
 *  - the desktop scale (zwlr_output_manager_v1)
 *
 * It is a client of both: the host (MINIS_HOST_WAYLAND_DISPLAY, the app's
 * socket) and the guest compositor (WAYLAND_DISPLAY).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>

#include "input-method-unstable-v2-client-protocol.h"
#include "minis-display-helper-v1-client-protocol.h"
#include "wlr-data-control-unstable-v1-client-protocol.h"
#include "wlr-output-management-unstable-v1-client-protocol.h"

#define CLIP_MAX (4 << 20)
#define OWN_MIME "application/x-minis-host-clipboard"

static bool verbose;
#define LOG(...) do { if (verbose) { fprintf(stderr, "minis-display-helper: " __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define WARN(...) do { fprintf(stderr, "minis-display-helper: " __VA_ARGS__); fputc('\n', stderr); } while (0)

/* ------------------------------------------------------------- state */

static struct wl_display *host_dpy, *guest_dpy;
static struct minis_display_helper_v1 *host_helper;

static struct wl_seat *seat;
static struct zwp_input_method_manager_v2 *im_mgr;
static struct zwp_input_method_v2 *im;
static struct zwlr_data_control_manager_v1 *dc_mgr;
static struct zwlr_data_control_device_v1 *dc_dev;
static struct zwlr_output_manager_v1 *out_mgr;

/* input method */
static bool im_active, im_pending_active;
static uint32_t im_hint, im_purpose, im_pending_hint, im_pending_purpose;
static uint32_t im_serial;

/* clipboard */
struct offer {
	struct zwlr_data_control_offer_v1 *obj;
	bool text, utf8, own;
	char mime[64];
};
static struct offer *cur_offer;
static char *host_clip;
static size_t host_clip_len;
static struct zwlr_data_control_source_v1 *own_source;

/* output scale */
struct head {
	struct zwlr_output_head_v1 *obj;
	bool enabled;
	wl_fixed_t scale;
	struct head *next;
};
static struct head *heads;
static uint32_t out_serial;
static uint32_t want_scale_120;
static bool scale_dirty;

/* ------------------------------------------------------ input method */

static void im_activate(void *d, struct zwp_input_method_v2 *o) { (void)d; (void)o; im_pending_active = true; }
static void im_deactivate(void *d, struct zwp_input_method_v2 *o) { (void)d; (void)o; im_pending_active = false; }
static void im_surrounding(void *d, struct zwp_input_method_v2 *o, const char *t, uint32_t c, uint32_t a)
{
	(void)d; (void)o; (void)t; (void)c; (void)a;
}
static void im_cause(void *d, struct zwp_input_method_v2 *o, uint32_t c) { (void)d; (void)o; (void)c; }
static void im_content_type(void *d, struct zwp_input_method_v2 *o, uint32_t hint, uint32_t purpose)
{
	(void)d; (void)o;
	im_pending_hint = hint;
	im_pending_purpose = purpose;
}
static void im_done(void *d, struct zwp_input_method_v2 *o)
{
	(void)d; (void)o;
	im_serial++;
	bool changed = im_pending_active != im_active || im_pending_hint != im_hint || im_pending_purpose != im_purpose;
	im_active = im_pending_active;
	im_hint = im_pending_hint;
	im_purpose = im_pending_purpose;
	if (changed && host_helper) {
		LOG("text input %s (purpose %u)", im_active ? "active" : "inactive", im_purpose);
		minis_display_helper_v1_text_input_state(host_helper, im_active, im_purpose, im_hint);
		wl_display_flush(host_dpy);
	}
}
static void im_unavailable(void *d, struct zwp_input_method_v2 *o)
{
	(void)d;
	WARN("another input method is active in the guest; Android keyboard text goes in as key presses");
	zwp_input_method_v2_destroy(o);
	im = NULL;
}

static const struct zwp_input_method_v2_listener im_listener = {
	.activate = im_activate,
	.deactivate = im_deactivate,
	.surrounding_text = im_surrounding,
	.text_change_cause = im_cause,
	.content_type = im_content_type,
	.done = im_done,
	.unavailable = im_unavailable,
};

/* ---------------------------------------------------------- clipboard */

static void offer_offer(void *d, struct zwlr_data_control_offer_v1 *o, const char *mime)
{
	(void)o;
	struct offer *of = d;
	if (!strcmp(mime, OWN_MIME))
		of->own = true;
	if (!strcmp(mime, "text/plain;charset=utf-8")) {
		of->utf8 = true;
		snprintf(of->mime, sizeof(of->mime), "%s", mime);
	} else if (!of->utf8 && (!strcmp(mime, "text/plain") || !strcmp(mime, "UTF8_STRING") || !strcmp(mime, "TEXT") ||
		!strcmp(mime, "STRING"))) {
		snprintf(of->mime, sizeof(of->mime), "%s", mime);
	} else {
		return;
	}
	of->text = true;
}

static const struct zwlr_data_control_offer_v1_listener offer_listener = { .offer = offer_offer };

static void dev_data_offer(void *d, struct zwlr_data_control_device_v1 *dev, struct zwlr_data_control_offer_v1 *o)
{
	(void)d; (void)dev;
	struct offer *of = calloc(1, sizeof(*of));
	if (!of) {
		zwlr_data_control_offer_v1_destroy(o);
		return;
	}
	of->obj = o;
	zwlr_data_control_offer_v1_add_listener(o, &offer_listener, of);
}

static void offer_free(struct offer *of)
{
	if (!of)
		return;
	zwlr_data_control_offer_v1_destroy(of->obj);
	free(of);
}

static void dev_selection(void *d, struct zwlr_data_control_device_v1 *dev, struct zwlr_data_control_offer_v1 *o)
{
	(void)d; (void)dev;
	struct offer *of = o ? zwlr_data_control_offer_v1_get_user_data(o) : NULL;
	if (cur_offer && cur_offer != of)
		offer_free(cur_offer);
	cur_offer = of;
	if (!of || of->own || !of->text || !host_helper)
		return;
	int p[2];
	if (pipe2(p, O_CLOEXEC) < 0)
		return;
	zwlr_data_control_offer_v1_receive(of->obj, of->mime, p[1]);
	close(p[1]);
	wl_display_flush(guest_dpy);
	minis_display_helper_v1_guest_clipboard(host_helper, of->mime, p[0]);
	close(p[0]);
	wl_display_flush(host_dpy);
	LOG("guest selection (%s) sent to Android", of->mime);
}

static void dev_finished(void *d, struct zwlr_data_control_device_v1 *dev)
{
	(void)d;
	zwlr_data_control_device_v1_destroy(dev);
	dc_dev = NULL;
}

static void dev_primary(void *d, struct zwlr_data_control_device_v1 *dev, struct zwlr_data_control_offer_v1 *o)
{
	(void)d; (void)dev;
	if (o) {
		struct offer *of = zwlr_data_control_offer_v1_get_user_data(o);
		if (of && of != cur_offer)
			offer_free(of);
	}
}

static const struct zwlr_data_control_device_v1_listener dev_listener = {
	.data_offer = dev_data_offer,
	.selection = dev_selection,
	.finished = dev_finished,
	.primary_selection = dev_primary,
};

static void src_send(void *d, struct zwlr_data_control_source_v1 *s, const char *mime, int32_t fd)
{
	(void)d; (void)s; (void)mime;
	size_t off = 0;
	while (off < host_clip_len) {
		ssize_t w = write(fd, host_clip + off, host_clip_len - off);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			break;
		off += (size_t)w;
	}
	close(fd);
}

static void src_cancelled(void *d, struct zwlr_data_control_source_v1 *s)
{
	(void)d;
	zwlr_data_control_source_v1_destroy(s);
	if (own_source == s)
		own_source = NULL;
}

static const struct zwlr_data_control_source_v1_listener src_listener = { .send = src_send, .cancelled = src_cancelled };

static void set_guest_selection(void)
{
	if (!dc_mgr || !dc_dev)
		return;
	struct zwlr_data_control_source_v1 *s = zwlr_data_control_manager_v1_create_data_source(dc_mgr);
	static const char *mimes[] = { "text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING", OWN_MIME };
	for (size_t i = 0; i < sizeof(mimes) / sizeof(mimes[0]); i++)
		zwlr_data_control_source_v1_offer(s, mimes[i]);
	zwlr_data_control_source_v1_add_listener(s, &src_listener, NULL);
	zwlr_data_control_device_v1_set_selection(dc_dev, s);
	own_source = s;
	wl_display_flush(guest_dpy);
}

/* ------------------------------------------------------- output scale */

static void head_name(void *d, struct zwlr_output_head_v1 *h, const char *n) { (void)d; (void)h; (void)n; }
static void head_desc(void *d, struct zwlr_output_head_v1 *h, const char *n) { (void)d; (void)h; (void)n; }
static void head_phys(void *d, struct zwlr_output_head_v1 *h, int32_t w, int32_t hh) { (void)d; (void)h; (void)w; (void)hh; }
static void head_mode(void *d, struct zwlr_output_head_v1 *h, struct zwlr_output_mode_v1 *m) { (void)d; (void)h; (void)m; }
static void head_enabled(void *d, struct zwlr_output_head_v1 *h, int32_t e) { (void)h; ((struct head *)d)->enabled = e; }
static void head_cur_mode(void *d, struct zwlr_output_head_v1 *h, struct zwlr_output_mode_v1 *m) { (void)d; (void)h; (void)m; }
static void head_pos(void *d, struct zwlr_output_head_v1 *h, int32_t x, int32_t y) { (void)d; (void)h; (void)x; (void)y; }
static void head_transform(void *d, struct zwlr_output_head_v1 *h, int32_t t) { (void)d; (void)h; (void)t; }
static void head_scale(void *d, struct zwlr_output_head_v1 *h, wl_fixed_t s) { (void)h; ((struct head *)d)->scale = s; }
static void head_finished(void *d, struct zwlr_output_head_v1 *h)
{
	struct head *hd = d;
	for (struct head **pp = &heads; *pp; pp = &(*pp)->next)
		if (*pp == hd) {
			*pp = hd->next;
			break;
		}
	zwlr_output_head_v1_release(h);
	free(hd);
}
static void head_make(void *d, struct zwlr_output_head_v1 *h, const char *s) { (void)d; (void)h; (void)s; }
static void head_model(void *d, struct zwlr_output_head_v1 *h, const char *s) { (void)d; (void)h; (void)s; }
static void head_serial(void *d, struct zwlr_output_head_v1 *h, const char *s) { (void)d; (void)h; (void)s; }
static void head_adaptive(void *d, struct zwlr_output_head_v1 *h, uint32_t s) { (void)d; (void)h; (void)s; }

static const struct zwlr_output_head_v1_listener head_listener = {
	.name = head_name,
	.description = head_desc,
	.physical_size = head_phys,
	.mode = head_mode,
	.enabled = head_enabled,
	.current_mode = head_cur_mode,
	.position = head_pos,
	.transform = head_transform,
	.scale = head_scale,
	.finished = head_finished,
	.make = head_make,
	.model = head_model,
	.serial_number = head_serial,
	.adaptive_sync = head_adaptive,
};

static void cfg_succeeded(void *d, struct zwlr_output_configuration_v1 *c)
{
	(void)d;
	LOG("desktop scale applied");
	zwlr_output_configuration_v1_destroy(c);
}
static void cfg_failed(void *d, struct zwlr_output_configuration_v1 *c)
{
	(void)d;
	WARN("the guest compositor refused the desktop scale");
	zwlr_output_configuration_v1_destroy(c);
}
static void cfg_cancelled(void *d, struct zwlr_output_configuration_v1 *c)
{
	(void)d;
	scale_dirty = true; /* outputs changed meanwhile: try again at the next done */
	zwlr_output_configuration_v1_destroy(c);
}
static const struct zwlr_output_configuration_v1_listener cfg_listener = {
	.succeeded = cfg_succeeded,
	.failed = cfg_failed,
	.cancelled = cfg_cancelled,
};

static void apply_scale(void)
{
	if (!out_mgr || !want_scale_120 || !scale_dirty || !out_serial)
		return;
	wl_fixed_t want = (wl_fixed_t)((int64_t)want_scale_120 * 256 / 120);
	bool need = false;
	for (struct head *h = heads; h; h = h->next)
		if (h->enabled && h->scale != want)
			need = true;
	scale_dirty = false;
	if (!need)
		return;
	struct zwlr_output_configuration_v1 *c = zwlr_output_manager_v1_create_configuration(out_mgr, out_serial);
	zwlr_output_configuration_v1_add_listener(c, &cfg_listener, NULL);
	for (struct head *h = heads; h; h = h->next) {
		if (!h->enabled) {
			zwlr_output_configuration_v1_disable_head(c, h->obj);
			continue;
		}
		struct zwlr_output_configuration_head_v1 *ch = zwlr_output_configuration_v1_enable_head(c, h->obj);
		zwlr_output_configuration_head_v1_set_scale(ch, want);
	}
	zwlr_output_configuration_v1_apply(c);
	LOG("asking the guest compositor for scale %u/120", want_scale_120);
	wl_display_flush(guest_dpy);
}

static void mgr_head(void *d, struct zwlr_output_manager_v1 *m, struct zwlr_output_head_v1 *h)
{
	(void)d; (void)m;
	struct head *hd = calloc(1, sizeof(*hd));
	hd->obj = h;
	hd->next = heads;
	heads = hd;
	zwlr_output_head_v1_add_listener(h, &head_listener, hd);
}
static void mgr_done(void *d, struct zwlr_output_manager_v1 *m, uint32_t serial)
{
	(void)d; (void)m;
	out_serial = serial;
	apply_scale();
}
static void mgr_finished(void *d, struct zwlr_output_manager_v1 *m) { (void)d; (void)m; }
static const struct zwlr_output_manager_v1_listener mgr_listener = {
	.head = mgr_head,
	.done = mgr_done,
	.finished = mgr_finished,
};

/* --------------------------------------------------------------- host */

static void h_commit(void *d, struct minis_display_helper_v1 *h, const char *text)
{
	(void)d; (void)h;
	if (!im || !im_active)
		return;
	zwp_input_method_v2_commit_string(im, text);
	zwp_input_method_v2_commit(im, im_serial);
	wl_display_flush(guest_dpy);
}
static void h_preedit(void *d, struct minis_display_helper_v1 *h, const char *text, int32_t b, int32_t e)
{
	(void)d; (void)h;
	if (!im || !im_active)
		return;
	zwp_input_method_v2_set_preedit_string(im, text, b, e);
	zwp_input_method_v2_commit(im, im_serial);
	wl_display_flush(guest_dpy);
}
static void h_delete(void *d, struct minis_display_helper_v1 *h, uint32_t before, uint32_t after)
{
	(void)d; (void)h;
	if (!im || !im_active)
		return;
	zwp_input_method_v2_delete_surrounding_text(im, before, after);
	zwp_input_method_v2_commit(im, im_serial);
	wl_display_flush(guest_dpy);
}
static void h_clipboard(void *d, struct minis_display_helper_v1 *h, const char *mime, int32_t fd)
{
	(void)d; (void)h; (void)mime;
	char *buf = NULL;
	size_t len = 0, cap = 0;
	for (;;) {
		if (len + 4096 > cap) {
			cap = cap ? cap * 2 : 8192;
			if (cap > CLIP_MAX)
				break;
			char *n = realloc(buf, cap);
			if (!n)
				break;
			buf = n;
		}
		ssize_t r = read(fd, buf + len, cap - len);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			break;
		len += (size_t)r;
	}
	close(fd);
	free(host_clip);
	host_clip = buf;
	host_clip_len = len;
	LOG("Android clipboard (%zu bytes) offered to the guest", len);
	set_guest_selection();
}
static void h_scale(void *d, struct minis_display_helper_v1 *h, uint32_t scale_120)
{
	(void)d; (void)h;
	if (scale_120 < 60 || scale_120 > 600)
		return;
	want_scale_120 = scale_120;
	scale_dirty = true;
	apply_scale();
}

static const struct minis_display_helper_v1_listener host_listener = {
	.commit_string = h_commit,
	.preedit_string = h_preedit,
	.delete_surrounding_text = h_delete,
	.host_clipboard = h_clipboard,
	.output_scale = h_scale,
};

static void host_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	(void)d; (void)ver;
	if (!strcmp(iface, minis_display_helper_v1_interface.name))
		host_helper = wl_registry_bind(r, name, &minis_display_helper_v1_interface, 1);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t name) { (void)d; (void)r; (void)name; }
static const struct wl_registry_listener host_reg = { .global = host_global, .global_remove = global_remove };

static void guest_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
	(void)d;
	if (!strcmp(iface, wl_seat_interface.name) && !seat)
		seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
	else if (!strcmp(iface, zwp_input_method_manager_v2_interface.name))
		im_mgr = wl_registry_bind(r, name, &zwp_input_method_manager_v2_interface, 1);
	else if (!strcmp(iface, zwlr_data_control_manager_v1_interface.name))
		dc_mgr = wl_registry_bind(r, name, &zwlr_data_control_manager_v1_interface, ver < 2 ? ver : 2);
	else if (!strcmp(iface, zwlr_output_manager_v1_interface.name))
		out_mgr = wl_registry_bind(r, name, &zwlr_output_manager_v1_interface, ver < 4 ? ver : 4);
}
static const struct wl_registry_listener guest_reg = { .global = guest_global, .global_remove = global_remove };

/* --------------------------------------------------------------- main */

static int dispatch_one(struct wl_display *d, short revents)
{
	if (revents & (POLLERR | POLLHUP))
		return -1;
	if (revents & POLLIN) {
		if (wl_display_read_events(d) < 0)
			return -1;
	} else {
		wl_display_cancel_read(d);
	}
	return wl_display_dispatch_pending(d) < 0 ? -1 : 0;
}

int main(int argc, char **argv)
{
	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose"))
			verbose = true;
	if (getenv("MINIS_DISPLAY_DEBUG") && !strcmp(getenv("MINIS_DISPLAY_DEBUG"), "1"))
		verbose = true;
	const char *host = getenv("MINIS_HOST_WAYLAND_DISPLAY");
	if (!host)
		host = "/run/minis/display/wayland-host";
	host_dpy = wl_display_connect(host);
	if (!host_dpy) {
		WARN("cannot connect to the host display %s: %s", host, strerror(errno));
		return 1;
	}
	guest_dpy = wl_display_connect(NULL);
	if (!guest_dpy) {
		WARN("cannot connect to the guest compositor (WAYLAND_DISPLAY=%s)", getenv("WAYLAND_DISPLAY"));
		return 1;
	}
	const char *env_scale = getenv("MINIS_DISPLAY_SCALE");
	if (env_scale && *env_scale) {
		double s = strtod(env_scale, NULL);
		if (s >= 0.5 && s <= 5.0) {
			want_scale_120 = (uint32_t)(s * 120.0 + 0.5);
			scale_dirty = true;
		}
	}
	struct wl_registry *hr = wl_display_get_registry(host_dpy);
	wl_registry_add_listener(hr, &host_reg, NULL);
	wl_display_roundtrip(host_dpy);
	if (!host_helper)
		WARN("the host offers no minis_display_helper_v1; nothing to do");
	else
		minis_display_helper_v1_add_listener(host_helper, &host_listener, NULL);

	struct wl_registry *gr = wl_display_get_registry(guest_dpy);
	wl_registry_add_listener(gr, &guest_reg, NULL);
	wl_display_roundtrip(guest_dpy);
	if (seat && im_mgr) {
		im = zwp_input_method_manager_v2_get_input_method(im_mgr, seat);
		zwp_input_method_v2_add_listener(im, &im_listener, NULL);
	} else {
		WARN("the guest compositor has no input-method-v2; Android keyboard text goes in as key presses");
	}
	if (seat && dc_mgr) {
		dc_dev = zwlr_data_control_manager_v1_get_data_device(dc_mgr, seat);
		zwlr_data_control_device_v1_add_listener(dc_dev, &dev_listener, NULL);
	} else {
		WARN("the guest compositor has no wlr-data-control; the clipboard is not shared");
	}
	if (out_mgr)
		zwlr_output_manager_v1_add_listener(out_mgr, &mgr_listener, NULL);
	else if (want_scale_120)
		WARN("the guest compositor has no wlr-output-management; set the scale in its own config");
	wl_display_roundtrip(guest_dpy);
	wl_display_roundtrip(host_dpy);
	LOG("running (input method %s, clipboard %s, scale %s)", im ? "on" : "off", dc_dev ? "on" : "off",
		out_mgr ? "on" : "off");

	for (;;) {
		while (wl_display_prepare_read(host_dpy) != 0)
			wl_display_dispatch_pending(host_dpy);
		while (wl_display_prepare_read(guest_dpy) != 0)
			wl_display_dispatch_pending(guest_dpy);
		wl_display_flush(host_dpy);
		wl_display_flush(guest_dpy);
		struct pollfd p[2] = {
			{ .fd = wl_display_get_fd(host_dpy), .events = POLLIN },
			{ .fd = wl_display_get_fd(guest_dpy), .events = POLLIN },
		};
		if (poll(p, 2, -1) < 0) {
			wl_display_cancel_read(host_dpy);
			wl_display_cancel_read(guest_dpy);
			if (errno == EINTR)
				continue;
			break;
		}
		if (dispatch_one(host_dpy, p[0].revents) < 0) {
			wl_display_cancel_read(guest_dpy);
			WARN("lost the host display");
			break;
		}
		if (dispatch_one(guest_dpy, p[1].revents) < 0) {
			WARN("lost the guest compositor");
			break;
		}
	}
	return 0;
}
