/*
 * OpenMinis host Wayland server: wl_output, one per display slot.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "comp.h"

#include <stdlib.h>
#include <string.h>

static void output_send_all(struct wlh_slot *slot, struct wl_object *o)
{
	int32_t w, h;
	wlh_slot_logical_size(slot, &w, &h);
	wl_send(o, WL_OUTPUT_EV_GEOMETRY, 0, 0, slot->phys_w_mm, slot->phys_h_mm,
		(int32_t)WL_OUTPUT_SUBPIXEL_UNKNOWN, "OpenMinis", slot->index == 0 ? "Android" : "Android external",
		(int32_t)WL_OUTPUT_TRANSFORM_NORMAL);
	wl_send(o, WL_OUTPUT_EV_MODE, (uint32_t)(WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED), w, h,
		slot->refresh_mhz);
	wl_send(o, WL_OUTPUT_EV_SCALE, 1);
	wl_send(o, WL_OUTPUT_EV_NAME, slot->name);
	wl_send(o, WL_OUTPUT_EV_DESCRIPTION, slot->description);
	wl_send(o, WL_OUTPUT_EV_DONE);
}

static void output_release(struct wl_object *o, union wl_arg *a)
{
	(void)a;
	wl_object_destroy(o);
}

static const wl_handler output_handlers[] = { output_release };

static void bind_output(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	struct wlh_slot *slot = data;
	struct wl_object *o = wl_object_create(c, id, &wl_output_iface, version, output_handlers, slot, NULL);
	if (!o)
		return;
	wl_link_insert(&slot->resources, &o->link);
	output_send_all(slot, o);
}

void wlh_output_update(struct wlh_comp *comp, int idx)
{
	struct wlh_slot *slot = &comp->slots[idx];
	if (slot->exists && !slot->global) {
		slot->global = wl_global_add(&comp->srv, &wl_output_iface, 4, slot, bind_output);
		return;
	}
	if (!slot->exists && slot->global) {
		wl_global_remove(&comp->srv, slot->global);
		slot->global = NULL;
		return;
	}
	struct wl_link *pos;
	for (pos = slot->resources.next; pos != &slot->resources; pos = pos->next)
		output_send_all(slot, wl_container_of(pos, struct wl_object, link));
}

void wlh_output_init(struct wlh_comp *comp)
{
	for (int i = 0; i < WLH_MAX_SLOTS; i++)
		wlh_output_update(comp, i);
}
