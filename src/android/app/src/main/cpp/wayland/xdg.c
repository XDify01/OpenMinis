/*
 * OpenMinis host Wayland server: xdg_wm_base, xdg_surface, xdg_toplevel.
 *
 * Every toplevel is a whole guest desktop: it gets one output slot and is
 * always configured fullscreen at the slot's size. Popups are accepted (a
 * nested compositor does not use them) but not shown.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "comp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void positioner_destroy(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static void positioner_noop(struct wl_object *o, union wl_arg *a) { (void)o; (void)a; }
static const wl_handler positioner_handlers[] = {
	positioner_destroy, positioner_noop, positioner_noop, positioner_noop, positioner_noop,
	positioner_noop, positioner_noop, positioner_noop, positioner_noop, positioner_noop,
};

/* -------------------------------------------------------------- toplevel */

static void toplevel_destroy(struct wl_object *o)
{
	struct wlh_xdg_surface *x = o->data;
	if (!x)
		return;
	x->toplevel = NULL;
	struct wlh_surface *s = x->surface;
	if (!s)
		return;
	struct wlh_comp *comp = s->comp;
	if (x->mapped) {
		x->mapped = false;
		wlh_comp_toplevel_unmapped(comp, s);
	}
	if (s->slot >= 0 && comp->slots[s->slot].surface == s)
		comp->slots[s->slot].surface = NULL;
	s->slot = -1;
	comp->toplevel_count--;
	/* a toplevel may be recreated on the same surface */
	s->role = WLH_ROLE_TOPLEVEL;
	x->configured = false;
	x->pending_serial = 0;
}

static void toplevel_destroy_req(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }

static void toplevel_set_title(struct wl_object *o, union wl_arg *a)
{
	struct wlh_xdg_surface *x = o->data;
	snprintf(x->title, sizeof(x->title), "%s", a[0].s ? a[0].s : "");
	struct wlh_surface *s = x->surface;
	if (s && x->mapped && s->comp->platform->ops->toplevel_changed)
		s->comp->platform->ops->toplevel_changed(s->comp->platform->data, s->slot, x->title, x->app_id, true);
}

static void toplevel_set_app_id(struct wl_object *o, union wl_arg *a)
{
	struct wlh_xdg_surface *x = o->data;
	snprintf(x->app_id, sizeof(x->app_id), "%s", a[0].s ? a[0].s : "");
}

static void toplevel_noop(struct wl_object *o, union wl_arg *a) { (void)o; (void)a; }

static void toplevel_set_fullscreen(struct wl_object *o, union wl_arg *a)
{
	(void)a;
	struct wlh_xdg_surface *x = o->data;
	/* already fullscreen; answer with a configure so the client is not left waiting */
	if (x->surface)
		wlh_comp_configure_slot(x->surface->comp, x->surface->slot < 0 ? 0 : x->surface->slot);
}

static const wl_handler toplevel_handlers[] = {
	toplevel_destroy_req, toplevel_noop, toplevel_set_title, toplevel_set_app_id,
	toplevel_noop, toplevel_noop, toplevel_noop, toplevel_noop, toplevel_noop,
	toplevel_set_fullscreen, toplevel_set_fullscreen, toplevel_set_fullscreen,
	toplevel_set_fullscreen, toplevel_noop,
};

static void send_configure(struct wlh_comp *comp, struct wlh_surface *s, const struct wlh_slot *slot)
{
	struct wlh_xdg_surface *x = s->xdg;
	if (!x || !x->toplevel)
		return;
	int32_t w, h;
	wlh_slot_logical_size(slot, &w, &h);
	uint32_t states[2] = { XDG_TOPLEVEL_STATE_FULLSCREEN, XDG_TOPLEVEL_STATE_ACTIVATED };
	struct wl_array_arg arr = { sizeof(states), states };
	if (x->toplevel->version >= XDG_TOPLEVEL_EV_CONFIGURE_BOUNDS_SINCE)
		wl_send(x->toplevel, XDG_TOPLEVEL_EV_CONFIGURE_BOUNDS, w, h);
	if (x->toplevel->version >= XDG_TOPLEVEL_EV_WM_CAPABILITIES_SINCE && !x->configured && !x->pending_serial) {
		struct wl_array_arg caps = { 0, NULL };
		wl_send(x->toplevel, XDG_TOPLEVEL_EV_WM_CAPABILITIES, &caps);
	}
	wl_send(x->toplevel, XDG_TOPLEVEL_EV_CONFIGURE, w, h, &arr);
	x->pending_serial = wlh_next_serial(&comp->srv);
	x->cfg_w = w;
	x->cfg_h = h;
	wl_send(x->obj, XDG_SURFACE_EV_CONFIGURE, x->pending_serial);
	wlh_log(WLH_INFO, "configure toplevel on slot %d: %dx%d (serial %u)", slot->index, w, h, x->pending_serial);
}

void wlh_comp_configure_slot(struct wlh_comp *comp, int slot_idx)
{
	if (slot_idx < 0) {
		/* toplevels without a slot get slot 0's size and are never shown */
		struct wl_link *pos;
		for (pos = comp->surfaces.next; pos != &comp->surfaces; pos = pos->next) {
			struct wlh_surface *s = wl_container_of(pos, struct wlh_surface, link);
			if (s->role == WLH_ROLE_TOPLEVEL && s->slot < 0 && s->xdg && s->xdg->toplevel)
				send_configure(comp, s, &comp->slots[0]);
		}
		return;
	}
	if (slot_idx >= WLH_MAX_SLOTS)
		return;
	struct wlh_slot *slot = &comp->slots[slot_idx];
	if (slot->surface)
		send_configure(comp, slot->surface, slot);
}

static void assign_slot(struct wlh_comp *comp, struct wlh_surface *s)
{
	s->slot = -1;
	for (int i = 0; i < WLH_MAX_SLOTS; i++) {
		struct wlh_slot *slot = &comp->slots[i];
		if (slot->exists && !slot->surface) {
			slot->surface = s;
			s->slot = i;
			break;
		}
	}
	if (s->slot < 0)
		wlh_log(WLH_WARN, "no free output for another toplevel; it will not be shown");
}

/* ----------------------------------------------------------------- popup */

static void popup_destroy_req(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static void popup_noop(struct wl_object *o, union wl_arg *a) { (void)o; (void)a; }
static const wl_handler popup_handlers[] = { popup_destroy_req, popup_noop, popup_noop };

/* ----------------------------------------------------------- xdg_surface */

static void xdg_surface_destroy(struct wl_object *o)
{
	struct wlh_xdg_surface *x = o->data;
	if (x->toplevel)
		x->toplevel->data = NULL;
	if (x->surface) {
		struct wlh_surface *s = x->surface;
		if (x->toplevel) {
			struct wl_object *t = x->toplevel;
			t->data = x;
			toplevel_destroy(t);
			t->data = NULL;
		}
		s->xdg = NULL;
	}
	free(x);
}

static void xdg_surface_destroy_req(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }

static void xdg_surface_get_toplevel(struct wl_object *o, union wl_arg *a)
{
	struct wlh_xdg_surface *x = o->data;
	struct wlh_surface *s = x->surface;
	if (!s)
		return;
	if (x->toplevel || x->popup) {
		wl_post_error(o, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "already has a role object");
		return;
	}
	x->toplevel = wl_object_create(o->client, a[0].n, &xdg_toplevel_iface, o->version,
		toplevel_handlers, x, toplevel_destroy);
	if (!x->toplevel)
		return;
	s->role = WLH_ROLE_TOPLEVEL;
	s->comp->toplevel_count++;
	assign_slot(s->comp, s);
}

static void xdg_surface_get_popup(struct wl_object *o, union wl_arg *a)
{
	struct wlh_xdg_surface *x = o->data;
	struct wlh_surface *s = x->surface;
	if (!s)
		return;
	x->popup = wl_object_create(o->client, a[0].n, &xdg_popup_iface, o->version, popup_handlers, x, NULL);
	if (!x->popup)
		return;
	s->role = WLH_ROLE_POPUP;
	wl_send(x->popup, XDG_POPUP_EV_CONFIGURE, 0, 0, 1, 1);
	x->pending_serial = wlh_next_serial(&s->comp->srv);
	wl_send(o, XDG_SURFACE_EV_CONFIGURE, x->pending_serial);
}

static void xdg_surface_set_window_geometry(struct wl_object *o, union wl_arg *a) { (void)o; (void)a; }

static void xdg_surface_ack_configure(struct wl_object *o, union wl_arg *a)
{
	struct wlh_xdg_surface *x = o->data;
	x->acked_serial = a[0].u;
	if (a[0].u == x->pending_serial || x->pending_serial == 0 || a[0].u <= x->pending_serial)
		x->configured = true;
}

static const wl_handler xdg_surface_handlers[] = {
	xdg_surface_destroy_req, xdg_surface_get_toplevel, xdg_surface_get_popup,
	xdg_surface_set_window_geometry, xdg_surface_ack_configure,
};

/* ------------------------------------------------------------ xdg_wm_base */

static void wm_base_destroy(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }

static void wm_base_create_positioner(struct wl_object *o, union wl_arg *a)
{
	wl_object_create(o->client, a[0].n, &xdg_positioner_iface, o->version, positioner_handlers, NULL, NULL);
}

static void wm_base_get_xdg_surface(struct wl_object *o, union wl_arg *a)
{
	struct wl_object *so = wl_object_get(o, a[1].o, &wl_surface_iface, false);
	if (!so)
		return;
	struct wlh_surface *s = so->data;
	if (s->xdg || (s->role != WLH_ROLE_NONE && s->role != WLH_ROLE_TOPLEVEL)) {
		wl_post_error(o, XDG_WM_BASE_ERROR_ROLE, "surface already has a role");
		return;
	}
	struct wlh_xdg_surface *x = calloc(1, sizeof(*x));
	if (!x) {
		wl_client_post_no_memory(o->client);
		return;
	}
	x->surface = s;
	x->obj = wl_object_create(o->client, a[0].n, &xdg_surface_iface, o->version, xdg_surface_handlers, x,
		xdg_surface_destroy);
	if (!x->obj) {
		free(x);
		return;
	}
	s->xdg = x;
}

static void wm_base_pong(struct wl_object *o, union wl_arg *a) { (void)o; (void)a; }

static const wl_handler wm_base_handlers[] = {
	wm_base_destroy, wm_base_create_positioner, wm_base_get_xdg_surface, wm_base_pong,
};

static void bind_wm_base(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	wl_object_create(c, id, &xdg_wm_base_iface, version, wm_base_handlers, data, NULL);
}

void wlh_xdg_init(struct wlh_comp *comp)
{
	wl_global_add(&comp->srv, &xdg_wm_base_iface, 5, comp, bind_wm_base);
}
