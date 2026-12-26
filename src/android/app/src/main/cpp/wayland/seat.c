/*
 * OpenMinis host Wayland server: wl_seat (pointer, keyboard, touch),
 * relative pointer, pointer constraints and tablet-v2.
 *
 * Input arrives from the Android UI as commands with coordinates in window
 * pixels of slot 0; they are scaled to the toplevel's logical size here.
 * Trackpad mode, pointer capture and key translation happen in Kotlin.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "comp.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "keymap_default.h"

/* evdev codes of modifier keys */
#define KEY_LEFTCTRL 29
#define KEY_LEFTSHIFT 42
#define KEY_RIGHTSHIFT 54
#define KEY_LEFTALT 56
#define KEY_CAPSLOCK 58
#define KEY_NUMLOCK 69
#define KEY_RIGHTCTRL 97
#define KEY_RIGHTALT 100
#define KEY_LEFTMETA 125
#define KEY_RIGHTMETA 126

/* real modifier bits of an xkb keymap: Shift Lock Control Mod1..Mod5 */
#define MOD_SHIFT (1u << 0)
#define MOD_LOCK (1u << 1)
#define MOD_CTRL (1u << 2)
#define MOD_ALT (1u << 3)
#define MOD_NUM (1u << 4)
#define MOD_SUPER (1u << 6)

struct tablet_seat {
	struct wl_object *obj;
	struct wl_object *tablet;
	struct wl_object *pen;
	struct wl_object *eraser;
	bool in_prox[2];
	bool down[2];
	struct wl_link link;
};

static struct wlh_comp *g_comp; /* one compositor per process */

/* ------------------------------------------------------------ helpers */

static struct wlh_slot *focus_slot(struct wlh_comp *comp)
{
	struct wlh_slot *slot = &comp->slots[0];
	return slot->surface ? slot : NULL;
}

static void to_surface(struct wlh_comp *comp, struct wlh_slot *slot, double x, double y, double *sx, double *sy)
{
	(void)comp;
	int32_t lw, lh;
	wlh_slot_logical_size(slot, &lw, &lh);
	double fx = slot->width_px > 0 ? (double)lw / slot->width_px : 1.0;
	double fy = slot->height_px > 0 ? (double)lh / slot->height_px : 1.0;
	*sx = x * fx;
	*sy = y * fy;
	if (*sx < 0)
		*sx = 0;
	if (*sy < 0)
		*sy = 0;
	if (*sx > lw - 1)
		*sx = lw - 1;
	if (*sy > lh - 1)
		*sy = lh - 1;
}

#define for_each_res(pos, list) for (pos = (list)->next; pos != (list); pos = pos->next)
#define RES(pos) wl_container_of(pos, struct wl_object, link)

static bool same_client(struct wl_object *o, struct wlh_surface *s)
{
	return s && s->obj && o->client == s->obj->client;
}

/* ------------------------------------------------------------- pointer */

static void pointer_set_cursor(struct wl_object *o, union wl_arg *a)
{
	if (!a[1].o)
		return;
	struct wl_object *so = wl_object_get(o, a[1].o, &wl_surface_iface, true);
	if (!so)
		return;
	struct wlh_surface *s = so->data;
	if (s->role != WLH_ROLE_NONE && s->role != WLH_ROLE_CURSOR) {
		wl_post_error(o, WL_POINTER_ERROR_ROLE, "surface already has a role");
		return;
	}
	s->role = WLH_ROLE_CURSOR;
	static bool warned;
	if (!warned) {
		wlh_log(WLH_INFO, "client set a cursor surface; cursors are not drawn by the host, "
			"run the guest compositor with WLR_NO_HARDWARE_CURSORS=1");
		warned = true;
	}
}

static void res_release(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }

static const wl_handler pointer_handlers[] = { pointer_set_cursor, res_release };
static const wl_handler keyboard_handlers[] = { res_release };
static const wl_handler touch_handlers[] = { res_release };

static void pointer_enter(struct wlh_comp *comp, struct wlh_surface *s)
{
	struct wlh_seat *seat = &comp->seat;
	if (seat->pointer_focus == s)
		return;
	uint32_t serial = wlh_next_serial(&comp->srv);
	struct wl_link *pos;
	if (seat->pointer_focus) {
		for_each_res(pos, &seat->pointers) {
			struct wl_object *p = RES(pos);
			if (same_client(p, seat->pointer_focus)) {
				wl_send(p, WL_POINTER_EV_LEAVE, serial, seat->pointer_focus->obj);
				wl_send(p, WL_POINTER_EV_FRAME);
			}
		}
	}
	seat->pointer_focus = s;
	if (!s)
		return;
	for_each_res(pos, &seat->pointers) {
		struct wl_object *p = RES(pos);
		if (same_client(p, s)) {
			wl_send(p, WL_POINTER_EV_ENTER, serial, s->obj, wl_fixed_from_double(seat->px),
				wl_fixed_from_double(seat->py));
			wl_send(p, WL_POINTER_EV_FRAME);
		}
	}
}

void wlh_seat_pointer_motion(struct wlh_comp *comp, double x, double y, uint32_t t)
{
	struct wlh_slot *slot = focus_slot(comp);
	if (!slot)
		return;
	struct wlh_seat *seat = &comp->seat;
	if (seat->lock_active)
		return; /* locked: only relative motion */
	to_surface(comp, slot, x, y, &seat->px, &seat->py);
	if (seat->pointer_focus != slot->surface)
		pointer_enter(comp, slot->surface);
	/* a motion after the enter as well: the wlroots wayland backend does
	 * not move its cursor on enter */
	struct wl_link *pos;
	for_each_res(pos, &seat->pointers) {
		struct wl_object *p = RES(pos);
		if (same_client(p, seat->pointer_focus))
			wl_send(p, WL_POINTER_EV_MOTION, t, wl_fixed_from_double(seat->px), wl_fixed_from_double(seat->py));
	}
}

void wlh_seat_pointer_relative(struct wlh_comp *comp, double dx, double dy, double udx, double udy, uint64_t t_us)
{
	struct wlh_seat *seat = &comp->seat;
	struct wlh_slot *slot = focus_slot(comp);
	if (!slot)
		return;
	if (seat->pointer_focus != slot->surface)
		pointer_enter(comp, slot->surface);
	/* scale window pixels to logical units like absolute motion */
	double sx, sy, ux, uy;
	int32_t lw, lh;
	wlh_slot_logical_size(slot, &lw, &lh);
	double fx = slot->width_px > 0 ? (double)lw / slot->width_px : 1.0;
	double fy = slot->height_px > 0 ? (double)lh / slot->height_px : 1.0;
	sx = dx * fx;
	sy = dy * fy;
	ux = udx * fx;
	uy = udy * fy;
	struct wl_link *pos;
	for_each_res(pos, &seat->relative) {
		struct wl_object *r = RES(pos);
		if (same_client(r, seat->pointer_focus))
			wl_send(r, ZWP_RELATIVE_POINTER_V1_EV_RELATIVE_MOTION, (uint32_t)(t_us >> 32), (uint32_t)t_us,
				wl_fixed_from_double(sx), wl_fixed_from_double(sy), wl_fixed_from_double(ux), wl_fixed_from_double(uy));
	}
	if (!seat->lock_active) {
		seat->px += sx;
		seat->py += sy;
		if (seat->px < 0)
			seat->px = 0;
		if (seat->py < 0)
			seat->py = 0;
		if (seat->px > lw - 1)
			seat->px = lw - 1;
		if (seat->py > lh - 1)
			seat->py = lh - 1;
		uint32_t t = (uint32_t)(t_us / 1000);
		for_each_res(pos, &seat->pointers) {
			struct wl_object *p = RES(pos);
			if (same_client(p, seat->pointer_focus))
				wl_send(p, WL_POINTER_EV_MOTION, t, wl_fixed_from_double(seat->px), wl_fixed_from_double(seat->py));
		}
	}
}

void wlh_seat_pointer_button(struct wlh_comp *comp, uint32_t button, bool pressed, uint32_t t)
{
	struct wlh_seat *seat = &comp->seat;
	struct wlh_slot *slot = focus_slot(comp);
	if (!slot)
		return;
	if (seat->pointer_focus != slot->surface)
		pointer_enter(comp, slot->surface);
	uint32_t serial = wlh_next_serial(&comp->srv);
	struct wl_link *pos;
	for_each_res(pos, &seat->pointers) {
		struct wl_object *p = RES(pos);
		if (same_client(p, seat->pointer_focus))
			wl_send(p, WL_POINTER_EV_BUTTON, serial, t, button,
				(uint32_t)(pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED));
	}
}

void wlh_seat_pointer_axis(struct wlh_comp *comp, int axis, double value, int discrete120, uint32_t t)
{
	struct wlh_seat *seat = &comp->seat;
	struct wlh_slot *slot = focus_slot(comp);
	if (!slot)
		return;
	if (seat->pointer_focus != slot->surface)
		pointer_enter(comp, slot->surface);
	struct wl_link *pos;
	uint32_t source = discrete120 ? WL_POINTER_AXIS_SOURCE_WHEEL : WL_POINTER_AXIS_SOURCE_FINGER;
	for_each_res(pos, &seat->pointers) {
		struct wl_object *p = RES(pos);
		if (!same_client(p, seat->pointer_focus))
			continue;
		wl_send(p, WL_POINTER_EV_AXIS_SOURCE, source);
		if (discrete120) {
			if (p->version >= WL_POINTER_EV_AXIS_VALUE120_SINCE)
				wl_send(p, WL_POINTER_EV_AXIS_VALUE120, (uint32_t)axis, discrete120);
			else
				wl_send(p, WL_POINTER_EV_AXIS_DISCRETE, (uint32_t)axis, discrete120 / 120);
		}
		if (value != 0.0)
			wl_send(p, WL_POINTER_EV_AXIS, t, (uint32_t)axis, wl_fixed_from_double(value));
		else
			wl_send(p, WL_POINTER_EV_AXIS_STOP, t, (uint32_t)axis);
	}
}

void wlh_seat_pointer_frame(struct wlh_comp *comp)
{
	struct wlh_seat *seat = &comp->seat;
	struct wl_link *pos;
	for_each_res(pos, &seat->pointers) {
		struct wl_object *p = RES(pos);
		if (same_client(p, seat->pointer_focus))
			wl_send(p, WL_POINTER_EV_FRAME);
	}
}

void wlh_seat_pointer_leave(struct wlh_comp *comp)
{
	pointer_enter(comp, NULL);
}

/* --------------------------------------------------------------- touch */

void wlh_seat_touch(struct wlh_comp *comp, int action, int id, double x, double y, uint32_t t)
{
	/* action: 0 down, 1 up, 2 motion, 3 frame, 4 cancel */
	struct wlh_seat *seat = &comp->seat;
	struct wlh_slot *slot = focus_slot(comp);
	if (!slot)
		return;
	struct wlh_surface *s = slot->surface;
	double sx = 0, sy = 0;
	if (action <= 2)
		to_surface(comp, slot, x, y, &sx, &sy);
	uint32_t serial = (action <= 1) ? wlh_next_serial(&comp->srv) : 0;
	struct wl_link *pos;
	if (action == 0)
		seat->touch_focus = s;
	struct wlh_surface *target = seat->touch_focus ? seat->touch_focus : s;
	for_each_res(pos, &seat->touches) {
		struct wl_object *tch = RES(pos);
		if (!same_client(tch, target))
			continue;
		switch (action) {
		case 0:
			wl_send(tch, WL_TOUCH_EV_DOWN, serial, t, target->obj, id, wl_fixed_from_double(sx), wl_fixed_from_double(sy));
			break;
		case 1:
			wl_send(tch, WL_TOUCH_EV_UP, serial, t, id);
			break;
		case 2:
			wl_send(tch, WL_TOUCH_EV_MOTION, t, id, wl_fixed_from_double(sx), wl_fixed_from_double(sy));
			break;
		case 3:
			wl_send(tch, WL_TOUCH_EV_FRAME);
			break;
		case 4:
			wl_send(tch, WL_TOUCH_EV_CANCEL);
			break;
		}
	}
	if (action == 4)
		seat->touch_focus = NULL;
}

/* ------------------------------------------------------------ keyboard */

static int memfd(const char *name)
{
#ifdef SYS_memfd_create
	int fd = (int)syscall(SYS_memfd_create, name, 1u /* MFD_CLOEXEC */);
	if (fd >= 0)
		return fd;
#endif
	char path[] = "/tmp/minis-keymap-XXXXXX";
	int t = mkstemp(path);
	if (t >= 0)
		unlink(path);
	return t;
}

void wlh_seat_load_keymap(struct wlh_comp *comp)
{
	struct wlh_seat *seat = &comp->seat;
	char *text = NULL;
	size_t len = 0;
	if (comp->cfg.keymap_path[0]) {
		int fd = open(comp->cfg.keymap_path, O_RDONLY | O_CLOEXEC);
		if (fd >= 0) {
			struct stat st;
			if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < (8 << 20)) {
				text = malloc((size_t)st.st_size + 1);
				if (text && read(fd, text, (size_t)st.st_size) == st.st_size) {
					len = (size_t)st.st_size;
					text[len] = '\0';
				} else {
					free(text);
					text = NULL;
				}
			}
			close(fd);
		}
	}
	const char *src = text ? text : wlh_default_keymap;
	size_t size = (text ? len : strlen(wlh_default_keymap)) + 1;
	int fd = memfd("minis-keymap");
	if (fd < 0 || ftruncate(fd, (off_t)size) < 0) {
		wlh_log(WLH_ERROR, "keymap memfd: %s", strerror(errno));
		if (fd >= 0)
			close(fd);
		free(text);
		return;
	}
	void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		close(fd);
		free(text);
		return;
	}
	memcpy(map, src, size);
	munmap(map, size);
	if (seat->keymap_fd >= 0 && seat->keymap_size)
		close(seat->keymap_fd);
	seat->keymap_fd = fd;
	seat->keymap_size = (uint32_t)size;
	wlh_log(WLH_INFO, "keymap: %s (%zu bytes)", text ? comp->cfg.keymap_path : "built-in us", size);
	free(text);
	struct wl_link *pos;
	for_each_res(pos, &seat->keyboards)
		wl_send(RES(pos), WL_KEYBOARD_EV_KEYMAP, (uint32_t)WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, seat->keymap_fd,
			seat->keymap_size);
}

static void send_modifiers(struct wlh_comp *comp)
{
	struct wlh_seat *seat = &comp->seat;
	if (!seat->keyboard_focus)
		return;
	uint32_t serial = wlh_next_serial(&comp->srv);
	struct wl_link *pos;
	for_each_res(pos, &seat->keyboards) {
		struct wl_object *k = RES(pos);
		if (same_client(k, seat->keyboard_focus))
			wl_send(k, WL_KEYBOARD_EV_MODIFIERS, serial, seat->mods_depressed, seat->mods_latched,
				seat->mods_locked, seat->group);
	}
}

void wlh_seat_keyboard_focus(struct wlh_comp *comp, struct wlh_surface *s)
{
	struct wlh_seat *seat = &comp->seat;
	if (seat->keyboard_focus == s)
		return;
	uint32_t serial = wlh_next_serial(&comp->srv);
	struct wl_link *pos;
	if (seat->keyboard_focus) {
		for_each_res(pos, &seat->keyboards) {
			struct wl_object *k = RES(pos);
			if (same_client(k, seat->keyboard_focus))
				wl_send(k, WL_KEYBOARD_EV_LEAVE, serial, seat->keyboard_focus->obj);
		}
	}
	seat->keyboard_focus = s;
	if (!s)
		return;
	struct wl_array_arg keys = { (uint32_t)(seat->n_keys * sizeof(uint32_t)), seat->keys };
	for_each_res(pos, &seat->keyboards) {
		struct wl_object *k = RES(pos);
		if (same_client(k, s))
			wl_send(k, WL_KEYBOARD_EV_ENTER, serial, s->obj, &keys);
	}
	send_modifiers(comp);
}

void wlh_seat_key(struct wlh_comp *comp, uint32_t key, bool pressed, uint32_t t)
{
	struct wlh_seat *seat = &comp->seat;
	/* key list for keyboard.enter */
	int found = -1;
	for (int i = 0; i < seat->n_keys; i++)
		if (seat->keys[i] == key)
			found = i;
	if (pressed && found < 0 && seat->n_keys < 64)
		seat->keys[seat->n_keys++] = key;
	if (!pressed && found >= 0)
		seat->keys[found] = seat->keys[--seat->n_keys];

	uint32_t old_dep = seat->mods_depressed, old_lock = seat->mods_locked;
	uint32_t bit = 0;
	switch (key) {
	case KEY_LEFTSHIFT:
	case KEY_RIGHTSHIFT: bit = MOD_SHIFT; break;
	case KEY_LEFTCTRL:
	case KEY_RIGHTCTRL: bit = MOD_CTRL; break;
	case KEY_LEFTALT:
	case KEY_RIGHTALT: bit = MOD_ALT; break;
	case KEY_LEFTMETA:
	case KEY_RIGHTMETA: bit = MOD_SUPER; break;
	case KEY_CAPSLOCK:
		if (pressed)
			seat->mods_locked ^= MOD_LOCK;
		break;
	case KEY_NUMLOCK:
		if (pressed)
			seat->mods_locked ^= MOD_NUM;
		break;
	}
	if (bit) {
		/* left and right share a bit: keep it while either is down */
		bool any = false;
		for (int i = 0; i < seat->n_keys; i++) {
			uint32_t k = seat->keys[i];
			if ((bit == MOD_SHIFT && (k == KEY_LEFTSHIFT || k == KEY_RIGHTSHIFT)) ||
			    (bit == MOD_CTRL && (k == KEY_LEFTCTRL || k == KEY_RIGHTCTRL)) ||
			    (bit == MOD_ALT && (k == KEY_LEFTALT || k == KEY_RIGHTALT)) ||
			    (bit == MOD_SUPER && (k == KEY_LEFTMETA || k == KEY_RIGHTMETA)))
				any = true;
		}
		if (any)
			seat->mods_depressed |= bit;
		else
			seat->mods_depressed &= ~bit;
	}
	if (!seat->keyboard_focus) {
		struct wlh_slot *slot = focus_slot(comp);
		if (slot)
			wlh_seat_keyboard_focus(comp, slot->surface);
	}
	if (!seat->keyboard_focus)
		return;
	uint32_t serial = wlh_next_serial(&comp->srv);
	struct wl_link *pos;
	for_each_res(pos, &seat->keyboards) {
		struct wl_object *k = RES(pos);
		if (same_client(k, seat->keyboard_focus))
			wl_send(k, WL_KEYBOARD_EV_KEY, serial, t, key,
				(uint32_t)(pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED));
	}
	if (old_dep != seat->mods_depressed || old_lock != seat->mods_locked)
		send_modifiers(comp);
}

/* -------------------------------------------------------- surface gone */

void wlh_seat_surface_gone(struct wlh_comp *comp, struct wlh_surface *s)
{
	struct wlh_seat *seat = &comp->seat;
	if (seat->pointer_focus == s)
		seat->pointer_focus = NULL;
	if (seat->keyboard_focus == s)
		seat->keyboard_focus = NULL;
	if (seat->touch_focus == s)
		seat->touch_focus = NULL;
}

/* -------------------------------------------------------------- wl_seat */

static void res_destroy_unlink(struct wl_object *o) { (void)o; /* link removed by core */ }

static void seat_get_pointer(struct wl_object *o, union wl_arg *a)
{
	struct wlh_comp *comp = o->data;
	struct wl_object *p = wl_object_create(o->client, a[0].n, &wl_pointer_iface, o->version, pointer_handlers,
		comp, res_destroy_unlink);
	if (p)
		wl_link_insert(&comp->seat.pointers, &p->link);
}

static void seat_get_keyboard(struct wl_object *o, union wl_arg *a)
{
	struct wlh_comp *comp = o->data;
	struct wlh_seat *seat = &comp->seat;
	struct wl_object *k = wl_object_create(o->client, a[0].n, &wl_keyboard_iface, o->version, keyboard_handlers,
		comp, res_destroy_unlink);
	if (!k)
		return;
	wl_link_insert(&seat->keyboards, &k->link);
	if (seat->keymap_fd >= 0 && seat->keymap_size)
		wl_send(k, WL_KEYBOARD_EV_KEYMAP, (uint32_t)WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, seat->keymap_fd, seat->keymap_size);
	wl_send(k, WL_KEYBOARD_EV_REPEAT_INFO, seat->repeat_rate, seat->repeat_delay);
	if (same_client(k, seat->keyboard_focus)) {
		struct wl_array_arg keys = { (uint32_t)(seat->n_keys * sizeof(uint32_t)), seat->keys };
		wl_send(k, WL_KEYBOARD_EV_ENTER, wlh_next_serial(&comp->srv), seat->keyboard_focus->obj, &keys);
	}
}

static void seat_get_touch(struct wl_object *o, union wl_arg *a)
{
	struct wlh_comp *comp = o->data;
	struct wl_object *t = wl_object_create(o->client, a[0].n, &wl_touch_iface, o->version, touch_handlers,
		comp, res_destroy_unlink);
	if (t)
		wl_link_insert(&comp->seat.touches, &t->link);
}

static const wl_handler seat_handlers[] = { seat_get_pointer, seat_get_keyboard, seat_get_touch, res_release };

static void bind_seat(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	struct wlh_comp *comp = data;
	struct wl_object *o = wl_object_create(c, id, &wl_seat_iface, version, seat_handlers, comp, res_destroy_unlink);
	if (!o)
		return;
	wl_link_insert(&comp->seat.seats, &o->link);
	wl_send(o, WL_SEAT_EV_CAPABILITIES,
		(uint32_t)(WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_TOUCH));
	wl_send(o, WL_SEAT_EV_NAME, "android");
}

/* ---------------------------------------------------- relative pointer */

static void relmgr_destroy(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static const wl_handler rel_handlers[] = { res_release };
static void relmgr_get(struct wl_object *o, union wl_arg *a)
{
	struct wlh_comp *comp = o->data;
	struct wl_object *r = wl_object_create(o->client, a[0].n, &zwp_relative_pointer_v1_iface, 1, rel_handlers,
		comp, res_destroy_unlink);
	if (r)
		wl_link_insert(&comp->seat.relative, &r->link);
}
static const wl_handler relmgr_handlers[] = { relmgr_destroy, relmgr_get };
static void bind_relmgr(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	wl_object_create(c, id, &zwp_relative_pointer_manager_v1_iface, version, relmgr_handlers, data, NULL);
}

/* -------------------------------------------------- pointer constraints */

static void lock_destroy(struct wl_object *o)
{
	struct wlh_comp *comp = o->data;
	if (comp->seat.lock == o) {
		comp->seat.lock = NULL;
		if (comp->seat.lock_active && comp->platform->ops->pointer_lock)
			comp->platform->ops->pointer_lock(comp->platform->data, false);
		comp->seat.lock_active = false;
	}
}
static void lock_destroy_req(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static void lock_noop(struct wl_object *o, union wl_arg *a) { (void)o; (void)a; }
static const wl_handler locked_handlers[] = { lock_destroy_req, lock_noop, lock_noop };
static const wl_handler confined_handlers[] = { lock_destroy_req, lock_noop };

void wlh_seat_set_lock_active(struct wlh_comp *comp, bool active)
{
	struct wlh_seat *seat = &comp->seat;
	if (!seat->lock || seat->lock_active == active)
		return;
	seat->lock_active = active;
	bool locked = seat->lock->iface == &zwp_locked_pointer_v1_iface;
	wl_send(seat->lock, locked ? (active ? ZWP_LOCKED_POINTER_V1_EV_LOCKED : ZWP_LOCKED_POINTER_V1_EV_UNLOCKED)
				   : (active ? ZWP_CONFINED_POINTER_V1_EV_CONFINED : ZWP_CONFINED_POINTER_V1_EV_UNCONFINED));
}

static void constraints_create(struct wl_object *o, union wl_arg *a, bool lock)
{
	struct wlh_comp *comp = o->data;
	struct wlh_seat *seat = &comp->seat;
	if (!wl_object_get(o, a[1].o, &wl_surface_iface, false))
		return;
	if (seat->lock) {
		wl_post_error(o, ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED, "already constrained");
		return;
	}
	struct wl_object *l = wl_object_create(o->client, a[0].n,
		lock ? &zwp_locked_pointer_v1_iface : &zwp_confined_pointer_v1_iface, 1,
		lock ? locked_handlers : confined_handlers, comp, lock_destroy);
	if (!l)
		return;
	seat->lock = l;
	/* the UI asks Android for pointer capture and calls back with
	 * wlh_seat_set_lock_active(true) once it has it */
	if (comp->platform->ops->pointer_lock)
		comp->platform->ops->pointer_lock(comp->platform->data, true);
	else
		wlh_seat_set_lock_active(comp, true);
}

static void constraints_destroy(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static void constraints_lock(struct wl_object *o, union wl_arg *a) { constraints_create(o, a, true); }
static void constraints_confine(struct wl_object *o, union wl_arg *a) { constraints_create(o, a, false); }
static const wl_handler constraints_handlers[] = { constraints_destroy, constraints_lock, constraints_confine };
static void bind_constraints(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	wl_object_create(c, id, &zwp_pointer_constraints_v1_iface, version, constraints_handlers, data, NULL);
}

/* ------------------------------------------------------------ tablet-v2 */

static void tablet_seat_destroy(struct wl_object *o)
{
	struct tablet_seat *ts = o->data;
	if (!ts)
		return;
	wl_link_remove(&ts->link);
	if (ts->tablet)
		ts->tablet->data = NULL;
	if (ts->pen)
		ts->pen->data = NULL;
	if (ts->eraser)
		ts->eraser->data = NULL;
	free(ts);
}

static void tablet_child_destroy(struct wl_object *o)
{
	struct tablet_seat *ts = o->data;
	if (!ts)
		return;
	if (ts->tablet == o)
		ts->tablet = NULL;
	if (ts->pen == o)
		ts->pen = NULL;
	if (ts->eraser == o)
		ts->eraser = NULL;
}

static void tool_set_cursor(struct wl_object *o, union wl_arg *a) { (void)o; (void)a; }
static void child_destroy_req(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static const wl_handler tool_handlers[] = { tool_set_cursor, child_destroy_req };
static const wl_handler tablet_handlers[] = { child_destroy_req };
static const wl_handler tablet_seat_handlers[] = { child_destroy_req };

static struct wl_object *make_tool(struct tablet_seat *ts, struct wl_client *c, uint32_t type, uint32_t serial)
{
	struct wl_object *t = wl_object_create_server(c, &zwp_tablet_tool_v2_iface, ts->obj->version, tool_handlers, ts,
		tablet_child_destroy);
	if (!t)
		return NULL;
	wl_send(ts->obj, ZWP_TABLET_SEAT_V2_EV_TOOL_ADDED, t);
	wl_send(t, ZWP_TABLET_TOOL_V2_EV_TYPE, type);
	wl_send(t, ZWP_TABLET_TOOL_V2_EV_HARDWARE_SERIAL, 0u, serial);
	wl_send(t, ZWP_TABLET_TOOL_V2_EV_CAPABILITY, (uint32_t)ZWP_TABLET_TOOL_V2_CAPABILITY_PRESSURE);
	wl_send(t, ZWP_TABLET_TOOL_V2_EV_CAPABILITY, (uint32_t)ZWP_TABLET_TOOL_V2_CAPABILITY_TILT);
	wl_send(t, ZWP_TABLET_TOOL_V2_EV_DONE);
	return t;
}

static void tabmgr_get_seat(struct wl_object *o, union wl_arg *a)
{
	struct wlh_comp *comp = o->data;
	struct tablet_seat *ts = calloc(1, sizeof(*ts));
	if (!ts) {
		wl_client_post_no_memory(o->client);
		return;
	}
	ts->obj = wl_object_create(o->client, a[0].n, &zwp_tablet_seat_v2_iface, o->version, tablet_seat_handlers, ts,
		tablet_seat_destroy);
	if (!ts->obj) {
		free(ts);
		return;
	}
	wl_link_insert(&comp->seat.tablet_seats, &ts->link);
	ts->tablet = wl_object_create_server(o->client, &zwp_tablet_v2_iface, o->version, tablet_handlers, ts,
		tablet_child_destroy);
	if (!ts->tablet)
		return;
	wl_send(ts->obj, ZWP_TABLET_SEAT_V2_EV_TABLET_ADDED, ts->tablet);
	wl_send(ts->tablet, ZWP_TABLET_V2_EV_NAME, "Android stylus");
	wl_send(ts->tablet, ZWP_TABLET_V2_EV_ID, 0u, 0u);
	wl_send(ts->tablet, ZWP_TABLET_V2_EV_BUSTYPE, (uint32_t)ZWP_TABLET_V2_BUSTYPE_VIRTUAL);
	wl_send(ts->tablet, ZWP_TABLET_V2_EV_DONE);
	/* one tool only: the wlroots wayland backend refuses a second tool per
	 * tablet seat ("zwp_tablet_tool_v2 already present"), so the eraser end
	 * is reported through the pen */
	ts->pen = make_tool(ts, o->client, ZWP_TABLET_TOOL_V2_TYPE_PEN, 1);
}

static void tabmgr_destroy(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static const wl_handler tabmgr_handlers[] = { tabmgr_get_seat, tabmgr_destroy };
static void bind_tabmgr(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	wl_object_create(c, id, &zwp_tablet_manager_v2_iface, version, tabmgr_handlers, data, NULL);
}

void wlh_seat_tablet_tool(struct wlh_comp *comp, int tool, int action, double x, double y, double pressure,
	double tilt_x, double tilt_y, uint32_t buttons, uint32_t t)
{
	/* tool: 0 pen, 1 eraser. action: 0 hover/motion, 1 down, 2 up, 3 proximity out */
	(void)buttons;
	struct wlh_slot *slot = focus_slot(comp);
	if (!slot)
		return;
	struct wlh_surface *s = slot->surface;
	double sx, sy;
	to_surface(comp, slot, x, y, &sx, &sy);
	struct wl_link *pos;
	for (pos = comp->seat.tablet_seats.next; pos != &comp->seat.tablet_seats; pos = pos->next) {
		struct tablet_seat *ts = wl_container_of(pos, struct tablet_seat, link);
		if (!same_client(ts->obj, s) || !ts->tablet)
			continue;
		int ti = 0;
		(void)tool;
		struct wl_object *to = ts->pen;
		if (!to)
			continue;
		if (action == 3) {
			if (ts->in_prox[ti]) {
				if (ts->down[ti])
					wl_send(to, ZWP_TABLET_TOOL_V2_EV_UP);
				wl_send(to, ZWP_TABLET_TOOL_V2_EV_PROXIMITY_OUT);
				wl_send(to, ZWP_TABLET_TOOL_V2_EV_FRAME, t);
			}
			ts->in_prox[ti] = ts->down[ti] = false;
			continue;
		}
		if (!ts->in_prox[ti]) {
			wl_send(to, ZWP_TABLET_TOOL_V2_EV_PROXIMITY_IN, wlh_next_serial(&comp->srv), ts->tablet, s->obj);
			ts->in_prox[ti] = true;
		}
		wl_send(to, ZWP_TABLET_TOOL_V2_EV_MOTION, wl_fixed_from_double(sx), wl_fixed_from_double(sy));
		uint32_t p = pressure <= 0 ? 0 : pressure >= 1 ? 65535u : (uint32_t)(pressure * 65535.0);
		wl_send(to, ZWP_TABLET_TOOL_V2_EV_PRESSURE, p);
		wl_send(to, ZWP_TABLET_TOOL_V2_EV_TILT, wl_fixed_from_double(tilt_x), wl_fixed_from_double(tilt_y));
		if (action == 1 && !ts->down[ti]) {
			wl_send(to, ZWP_TABLET_TOOL_V2_EV_DOWN, wlh_next_serial(&comp->srv));
			ts->down[ti] = true;
		} else if (action == 2 && ts->down[ti]) {
			wl_send(to, ZWP_TABLET_TOOL_V2_EV_UP);
			ts->down[ti] = false;
		}
		wl_send(to, ZWP_TABLET_TOOL_V2_EV_FRAME, t);
	}
}

/* ----------------------------------------------------------------- init */

void wlh_seat_init(struct wlh_comp *comp)
{
	g_comp = comp;
	struct wlh_seat *seat = &comp->seat;
	wl_link_init(&seat->seats);
	wl_link_init(&seat->pointers);
	wl_link_init(&seat->keyboards);
	wl_link_init(&seat->touches);
	wl_link_init(&seat->relative);
	wl_link_init(&seat->tablet_seats);
	seat->keymap_fd = -1;
	seat->repeat_rate = 25;
	seat->repeat_delay = 400;
	wlh_seat_load_keymap(comp);
	seat->global = wl_global_add(&comp->srv, &wl_seat_iface, 8, comp, bind_seat);
	wl_global_add(&comp->srv, &zwp_relative_pointer_manager_v1_iface, 1, comp, bind_relmgr);
	wl_global_add(&comp->srv, &zwp_pointer_constraints_v1_iface, 1, comp, bind_constraints);
	wl_global_add(&comp->srv, &zwp_tablet_manager_v2_iface, 1, comp, bind_tabmgr);
}
