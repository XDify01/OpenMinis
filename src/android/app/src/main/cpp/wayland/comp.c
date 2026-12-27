/*
 * OpenMinis host Wayland server: compositor core.
 *
 * wl_compositor, wl_surface, wl_region, wl_subcompositor, wp_viewporter,
 * wp_presentation, wp_fractional_scale_manager_v1, zxdg_decoration_manager_v1,
 * frame pacing and the command queue from the UI threads.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "comp.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

/* ------------------------------------------------------------------ rects */

bool wlh_rect_empty(const struct wlh_rect *r) { return r->w <= 0 || r->h <= 0; }

void wlh_rect_union(struct wlh_rect *a, const struct wlh_rect *b)
{
	if (wlh_rect_empty(b))
		return;
	if (wlh_rect_empty(a)) {
		*a = *b;
		return;
	}
	int32_t x1 = a->x < b->x ? a->x : b->x;
	int32_t y1 = a->y < b->y ? a->y : b->y;
	int32_t x2 = (a->x + a->w) > (b->x + b->w) ? (a->x + a->w) : (b->x + b->w);
	int32_t y2 = (a->y + a->h) > (b->y + b->h) ? (a->y + a->h) : (b->y + b->h);
	a->x = x1;
	a->y = y1;
	a->w = x2 - x1;
	a->h = y2 - y1;
}

void wlh_rect_clip(struct wlh_rect *r, int32_t w, int32_t h)
{
	int64_t x1 = r->x < 0 ? 0 : r->x;
	int64_t y1 = r->y < 0 ? 0 : r->y;
	int64_t x2 = (int64_t)r->x + r->w;
	int64_t y2 = (int64_t)r->y + r->h;
	if (x2 > w)
		x2 = w;
	if (y2 > h)
		y2 = h;
	r->x = (int32_t)x1;
	r->y = (int32_t)y1;
	r->w = x2 > x1 ? (int32_t)(x2 - x1) : 0;
	r->h = y2 > y1 ? (int32_t)(y2 - y1) : 0;
}

uint32_t wlh_now_ms(struct wlh_comp *comp)
{
	(void)comp;
	return (uint32_t)(wlh_now_ns() / 1000000ull);
}

/* ------------------------------------------------------------- commands */

struct wlh_cmd *wlh_cmd_new(enum wlh_cmd_type type)
{
	struct wlh_cmd *c = calloc(1, sizeof(*c));
	if (c) {
		c->type = type;
		c->t_ns = wlh_now_ns();
	}
	return c;
}

void wlh_comp_post(struct wlh_comp *comp, struct wlh_cmd *cmd)
{
	if (!cmd)
		return;
	pthread_mutex_lock(&comp->lock);
	if (comp->cmd_tail)
		comp->cmd_tail->next = cmd;
	else
		comp->cmd_head = cmd;
	comp->cmd_tail = cmd;
	pthread_mutex_unlock(&comp->lock);
	wlh_server_wake(&comp->srv);
}

static void slot_present_current(struct wlh_comp *comp, struct wlh_slot *slot);
static void fire_frame_callbacks(struct wlh_comp *comp, int slot, uint64_t t_ns);
static void wlh_surface_logical_size(const struct wlh_surface *s, int32_t *w, int32_t *h);
static void dump_buffers(struct wlh_comp *comp, const char *dir);

static void handle_cmd(struct wlh_comp *comp, struct wlh_cmd *c)
{
	struct wlh_slot *slot = (c->slot >= 0 && c->slot < WLH_MAX_SLOTS) ? &comp->slots[c->slot] : NULL;
	uint32_t t = (uint32_t)(c->t_ns / 1000000ull);
	switch (c->type) {
	case WLH_CMD_STOP:
		comp->srv.running = false;
		break;
	case WLH_CMD_WINDOW:
		if (!slot)
			break;
		if (comp->platform->ops->set_window)
			comp->platform->ops->set_window(comp->platform->data, c->slot, c->ptr, c->i[1], c->i[2]);
		c->ptr = NULL;
		{
			bool resized = slot->width_px != c->i[1] || slot->height_px != c->i[2];
			slot->has_window = c->i[0] != 0;
			if (c->i[1] > 0 && c->i[2] > 0) {
				slot->width_px = c->i[1];
				slot->height_px = c->i[2];
			}
			slot->visible = slot->has_window;
			slot->full_copies_left = WLH_DAMAGE_HISTORY;
			slot->windows++;
			wlh_log(WLH_INFO, "slot %d window %s %dx%d", slot->index,
				slot->has_window ? "attached" : "detached", slot->width_px, slot->height_px);
			if (resized) {
				wlh_output_update(comp, slot->index);
				wlh_comp_configure_slot(comp, slot->index);
			}
			/* Always show the current frame again: the platform puts it on
			 * a new layer of the (possibly new) window, and the old layer
			 * goes in the same step. */
			if (slot->has_window)
				slot_present_current(comp, slot);
		}
		break;
	case WLH_CMD_OUTPUT_INFO:
		if (!slot)
			break;
		slot->refresh_mhz = c->i[0] > 0 ? c->i[0] : 60000;
		slot->phys_w_mm = c->i[1];
		slot->phys_h_mm = c->i[2];
		slot->scale_120 = c->i[3] > 0 ? (uint32_t)c->i[3] : 120;
		slot->render_divisor_120 = c->i[4] >= 120 ? c->i[4] : 120;
		if (c->text) {
			snprintf(slot->description, sizeof(slot->description), "%s", c->text);
		}
		wlh_output_update(comp, slot->index);
		wlh_comp_configure_slot(comp, slot->index);
		wlh_helper_output_scale(comp, slot->scale_120);
		break;
	case WLH_CMD_VISIBLE:
		if (!slot)
			break;
		slot->visible = c->i[0] != 0 && slot->has_window;
		if (slot->visible) {
			slot->full_copies_left = WLH_DAMAGE_HISTORY;
			slot_present_current(comp, slot);
		}
		break;
	case WLH_CMD_VSYNC:
		if (!slot)
			break;
		slot->last_vsync_ns = c->t_ns;
		slot->vsync_seq++;
		fire_frame_callbacks(comp, slot->index, c->t_ns);
		break;
	case WLH_CMD_TOUCH:
		wlh_seat_touch(comp, c->i[0], c->i[1], c->d[0], c->d[1], t);
		break;
	case WLH_CMD_POINTER_MOTION:
		wlh_seat_pointer_motion(comp, c->d[0], c->d[1], t);
		break;
	case WLH_CMD_POINTER_RELATIVE:
		wlh_seat_pointer_relative(comp, c->d[0], c->d[1], c->d[2], c->d[3], c->t_ns / 1000ull);
		break;
	case WLH_CMD_POINTER_BUTTON:
		wlh_seat_pointer_button(comp, (uint32_t)c->i[0], c->i[1] != 0, t);
		break;
	case WLH_CMD_POINTER_AXIS:
		wlh_seat_pointer_axis(comp, c->i[0], c->d[0], c->i[1], t);
		break;
	case WLH_CMD_POINTER_FRAME:
		wlh_seat_pointer_frame(comp);
		break;
	case WLH_CMD_POINTER_LEAVE:
		wlh_seat_pointer_leave(comp);
		break;
	case WLH_CMD_KEY:
		wlh_seat_key(comp, (uint32_t)c->i[0], c->i[1] != 0, t);
		break;
	case WLH_CMD_KEYBOARD_FOCUS:
		if (slot)
			wlh_seat_keyboard_focus(comp, c->i[0] ? slot->surface : NULL);
		break;
	case WLH_CMD_TABLET_TOOL:
		wlh_seat_tablet_tool(comp, c->i[0], c->i[1], c->d[0], c->d[1], c->d[2], c->d[3], c->d[4],
			(uint32_t)c->i[2], t);
		break;
	case WLH_CMD_IME_COMMIT:
		wlh_helper_commit(comp, c->text ? c->text : "");
		break;
	case WLH_CMD_IME_PREEDIT:
		wlh_helper_preedit(comp, c->text ? c->text : "", c->i[0], c->i[1]);
		break;
	case WLH_CMD_IME_DELETE:
		wlh_helper_delete(comp, (uint32_t)c->i[0], (uint32_t)c->i[1]);
		break;
	case WLH_CMD_HOST_CLIPBOARD:
		wlh_helper_host_clipboard(comp, c->text ? c->text : "");
		break;
	case WLH_CMD_BUFFER_RELEASED:
		wlh_pool_buffer_released(comp, c->ptr, c->i[0]);
		break;
	case WLH_CMD_SET_SLOT_EXISTS:
		if (!slot)
			break;
		slot->exists = c->i[0] != 0;
		wlh_output_update(comp, slot->index);
		break;
	case WLH_CMD_KEYMAP_RELOAD:
		wlh_seat_load_keymap(comp);
		break;
	case WLH_CMD_POINTER_LOCK_ACTIVE:
		wlh_seat_set_lock_active(comp, c->i[0] != 0);
		break;
	case WLH_CMD_DUMP_BUFFERS:
		dump_buffers(comp, c->text);
		break;
	case WLH_CMD_DUMP_STATS:
		for (int i = 0; i < WLH_MAX_SLOTS; i++) {
			struct wlh_slot *s = &comp->slots[i];
			wlh_log(WLH_INFO, "slot %d: presented=%llu copied=%llu zero_copy=%llu dropped=%llu",
				i, (unsigned long long)s->frames_presented, (unsigned long long)s->frames_copied,
				(unsigned long long)s->frames_zero_copy, (unsigned long long)s->frames_dropped);
		}
		break;
	}
}

static void comp_on_wake(struct wlh_server *srv)
{
	struct wlh_comp *comp = srv->comp;
	pthread_mutex_lock(&comp->lock);
	struct wlh_cmd *list = comp->cmd_head;
	comp->cmd_head = comp->cmd_tail = NULL;
	pthread_mutex_unlock(&comp->lock);
	/* coalesce: only the newest pointer motion of a run matters */
	while (list) {
		struct wlh_cmd *c = list;
		list = c->next;
		if (c->type == WLH_CMD_POINTER_MOTION && list && list->type == WLH_CMD_POINTER_MOTION) {
			free(c->text);
			free(c);
			continue;
		}
		handle_cmd(comp, c);
		free(c->text);
		free(c);
	}
}

/* ---------------------------------------------------------------- buffers */

void wlh_buffer_lock(struct wlh_buffer *b)
{
	if (b)
		b->locks++;
}

static void buffer_free(struct wlh_buffer *b)
{
	if (b->type == WLH_BUF_SHM && b->pool) {
		if (--b->pool->refs == 0) {
			if (b->pool->data && b->pool->data != MAP_FAILED)
				munmap(b->pool->data, b->pool->size);
			close(b->pool->fd);
			free(b->pool);
		}
	}
	if (b->host)
		wlh_pool_buffer_unref(b->host);
	if (b->type == WLH_BUF_DMABUF)
		for (int i = 0; i < b->n_planes; i++)
			if (b->fds[i] >= 0)
				close(b->fds[i]);
	free(b);
}

void wlh_buffer_unlock(struct wlh_buffer *b)
{
	if (!b)
		return;
	if (--b->locks > 0)
		return;
	b->locks = 0;
	if (!b->obj) {
		buffer_free(b);
		return;
	}
	if (b->release_pending) {
		b->release_pending = false;
		wl_send(b->obj, WL_BUFFER_EV_RELEASE);
	}
}

struct wlh_buffer *wlh_buffer_from_object(struct wl_object *o)
{
	if (!o || o->iface != &wl_buffer_iface)
		return NULL;
	return o->data;
}

const void *wlh_buffer_shm_data(struct wlh_buffer *b)
{
	if (b->type != WLH_BUF_SHM || !b->pool || !b->pool->data || b->pool->data == MAP_FAILED)
		return NULL;
	size_t need = (size_t)b->offset + (size_t)b->stride * (size_t)b->height;
	if (need > b->pool->size)
		return NULL;
	/* the client may have truncated the file: check before touching it,
	 * a read past EOF of a memfd mapping is SIGBUS */
	struct stat st;
	if (fstat(b->pool->fd, &st) == 0 && (size_t)st.st_size < need)
		return NULL;
	return (const uint8_t *)b->pool->data + b->offset;
}

/* ------------------------------------------------------------- callbacks */

static void frame_cb_destroy(struct wl_object *o)
{
	struct wlh_frame_cb *f = o->data;
	if (f) {
		wl_link_remove(&f->link);
		free(f);
	}
}

static void feedback_destroy(struct wl_object *o)
{
	struct wlh_feedback *f = o->data;
	if (f) {
		wl_link_remove(&f->link);
		free(f);
	}
}

static void state_init(struct wlh_surface_state *st)
{
	memset(st, 0, sizeof(*st));
	st->scale = 1;
	st->acquire_fence = -1;
	wl_link_init(&st->frames);
	wl_link_init(&st->feedbacks);
}

static void list_move(struct wl_link *dst, struct wl_link *src)
{
	struct wl_link *pos, *tmp;
	wl_for_each_safe(pos, tmp, src) {
		wl_link_remove(pos);
		wl_link_insert(dst, pos);
	}
}

static void discard_feedbacks(struct wl_link *list)
{
	struct wl_link *pos, *tmp;
	wl_for_each_safe(pos, tmp, list) {
		struct wlh_feedback *f = wl_container_of(pos, struct wlh_feedback, link);
		wl_send(f->obj, WP_PRESENTATION_FEEDBACK_EV_DISCARDED);
		wl_object_destroy(f->obj);
	}
}

static void fire_frame_callbacks(struct wlh_comp *comp, int slot_idx, uint64_t t_ns)
{
	uint32_t ms = (uint32_t)(t_ns / 1000000ull);
	struct wlh_slot *slot = &comp->slots[slot_idx];
	bool presented = slot->frame_pending;
	slot->frame_pending = false;
	struct wl_link *spos, *stmp;
	wl_for_each_safe(spos, stmp, &comp->surfaces) {
		struct wlh_surface *s = wl_container_of(spos, struct wlh_surface, link);
		/* toplevels follow their slot; everything else follows slot 0 */
		int sslot = (s->role == WLH_ROLE_TOPLEVEL) ? s->slot : 0;
		if (sslot != slot_idx)
			continue;
		if (s->role == WLH_ROLE_TOPLEVEL && !slot->visible)
			continue; /* hidden: hold the callbacks, the guest stops drawing */
		struct wl_link *pos, *tmp;
		wl_for_each_safe(pos, tmp, &s->current.frames) {
			struct wlh_frame_cb *f = wl_container_of(pos, struct wlh_frame_cb, link);
			wl_send(f->obj, WL_CALLBACK_EV_DONE, ms);
			wl_object_destroy(f->obj);
		}
		if (presented || s->role != WLH_ROLE_TOPLEVEL) {
			uint64_t sec = t_ns / 1000000000ull;
			uint32_t nsec = (uint32_t)(t_ns % 1000000000ull);
			uint32_t refresh = slot->refresh_mhz > 0 ? (uint32_t)(1000000000000ull / (uint64_t)slot->refresh_mhz) : 16666666u;
			wl_for_each_safe(pos, tmp, &s->current.feedbacks) {
				struct wlh_feedback *f = wl_container_of(pos, struct wlh_feedback, link);
				struct wl_link *opos;
				for (opos = slot->resources.next; opos != &slot->resources; opos = opos->next) {
					struct wl_object *out = wl_container_of(opos, struct wl_object, link);
					if (out->client == f->obj->client)
						wl_send(f->obj, WP_PRESENTATION_FEEDBACK_EV_SYNC_OUTPUT, out);
				}
				wl_send(f->obj, WP_PRESENTATION_FEEDBACK_EV_PRESENTED,
					(uint32_t)(sec >> 32), (uint32_t)sec, nsec, refresh,
					(uint32_t)(slot->vsync_seq >> 32), (uint32_t)slot->vsync_seq,
					(uint32_t)(WP_PRESENTATION_FEEDBACK_KIND_VSYNC | WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK));
				wl_object_destroy(f->obj);
			}
		}
	}
}

/* ------------------------------------------------------- buffer dump */

static void png_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len)
{
	uint8_t hdr[8] = { (uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len,
			   (uint8_t)type[0], (uint8_t)type[1], (uint8_t)type[2], (uint8_t)type[3] };
	fwrite(hdr, 1, 8, f);
	if (len)
		fwrite(data, 1, len, f);
	uLong crc = crc32(0L, hdr + 4, 4);
	if (len)
		crc = crc32(crc, data, len);
	uint8_t c[4] = { (uint8_t)(crc >> 24), (uint8_t)(crc >> 16), (uint8_t)(crc >> 8), (uint8_t)crc };
	fwrite(c, 1, 4, f);
}

int wlh_write_png_scaled(const char *path, const void *pixels, int32_t width, int32_t height,
	int32_t stride_bytes, uint32_t drm_format, int step)
{
	if (step < 1)
		step = 1;
	uint32_t ow = (uint32_t)((width + step - 1) / step), oh = (uint32_t)((height + step - 1) / step);
	size_t raw_len = (size_t)oh * (1 + (size_t)ow * 3);
	uint8_t *raw = malloc(raw_len);
	if (!raw)
		return -ENOMEM;
	/* XRGB/ARGB: memory order B G R A; XBGR/ABGR: R G B A */
	bool rgb_order = drm_format == WLH_DRM_XBGR8888 || drm_format == WLH_DRM_ABGR8888;
	uint8_t *o = raw;
	for (int32_t y = 0; y < height; y += step) {
		const uint8_t *src = (const uint8_t *)pixels + (size_t)y * (size_t)stride_bytes;
		*o++ = 0; /* filter: none */
		for (int32_t x = 0; x < width; x += step) {
			const uint8_t *px = src + (size_t)x * 4;
			*o++ = rgb_order ? px[0] : px[2];
			*o++ = px[1];
			*o++ = rgb_order ? px[2] : px[0];
		}
	}
	uLongf zlen = compressBound((uLong)raw_len);
	uint8_t *z = malloc(zlen);
	if (!z || compress2(z, &zlen, raw, (uLong)raw_len, 6) != Z_OK) {
		free(raw);
		free(z);
		return -EIO;
	}
	free(raw);
	FILE *f = fopen(path, "wb");
	if (!f) {
		int e = errno;
		free(z);
		return -e;
	}
	static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
	fwrite(sig, 1, 8, f);
	uint8_t ihdr[13] = { (uint8_t)(ow >> 24), (uint8_t)(ow >> 16), (uint8_t)(ow >> 8), (uint8_t)ow,
			     (uint8_t)(oh >> 24), (uint8_t)(oh >> 16), (uint8_t)(oh >> 8), (uint8_t)oh,
			     8, 2, 0, 0, 0 }; /* 8-bit RGB */
	png_chunk(f, "IHDR", ihdr, 13);
	png_chunk(f, "IDAT", z, (uint32_t)zlen);
	png_chunk(f, "IEND", NULL, 0);
	free(z);
	return fclose(f) == 0 ? 0 : -errno;
}

/* minis-display buffers: one line per host buffer in buffers.txt and a
 * small picture of each, so a desktop start that flickers can be compared
 * with one that does not (which buffer holds the old picture, when it was
 * made, how often it is shown). Server thread. */
static void dump_buffers(struct wlh_comp *comp, const char *dir)
{
	if (!dir || !*dir)
		return;
	mkdir(dir, 0755);
	char path[512];
	snprintf(path, sizeof(path), "%s/buffers.txt", dir);
	FILE *f = fopen(path, "w");
	if (!f) {
		wlh_log(WLH_WARN, "buffer dump: cannot write %s: %s", path, strerror(errno));
		return;
	}
	fprintf(f, "host buffers: %u made, %u freed, %llu frames shown from them\n", comp->pool_made, comp->pool_freed,
		(unsigned long long)comp->frames_shown);
	for (int i = 0; i < WLH_MAX_SLOTS; i++) {
		const struct wlh_slot *sl = &comp->slots[i];
		if (sl->has_window || sl->frames_presented) {
			fprintf(f, "slot %d: window %dx%d, last frame %dx%d, frames presented %llu\n", i, sl->width_px,
				sl->height_px, sl->shown_w, sl->shown_h, (unsigned long long)sl->frames_presented);
			unsigned n = sl->commit_log_next < 48 ? sl->commit_log_next : 48;
			if (n)
				fprintf(f, "slot %d: last %u frames from the desktop, oldest first "
					   "(buffer, size, configured size; s shown, k kept off, r not shown):\n", i, n);
			for (unsigned k = 0; k < n; k++) {
				const struct wlh_commit_note *c = &sl->commit_log[(sl->commit_log_next - n + k) % 48];
				fprintf(f, "  %c buffer %u %dx%d (configured %dx%d)\n", c->what, c->host_id, c->w, c->h,
					c->cfg_w, c->cfg_h);
			}
		}
	}
	const struct wlh_platform_ops *ops = comp->platform->ops;
	struct wl_link *pos;
	for (pos = comp->pool_buffers.next; pos != &comp->pool_buffers; pos = pos->next) {
		struct wlh_pool_buffer *pb = wl_container_of(pos, struct wlh_pool_buffer, link);
		bool on_screen = false;
		for (int i = 0; i < WLH_MAX_SLOTS; i++)
			if (comp->slots[i].shown_host == pb)
				on_screen = true;
		char pic[512], err[128] = "";
		snprintf(pic, sizeof(pic), "%s/buffer-%u.png", dir, pb->id);
		int r = ops->dump_host ? ops->dump_host(comp->platform->data, &pb->desc, pic, 4, err, sizeof(err))
				       : -ENOTSUP;
		char what[160];
		if (r == 0)
			snprintf(what, sizeof(what), "buffer-%u.png", pb->id);
		else
			snprintf(what, sizeof(what), "not taken (%s)", err[0] ? err : strerror(-r));
		fprintf(f,
			"buffer %u: client %u, %dx%d fourcc 0x%08x modifier 0x%llx stride %u, made after %llu frames, "
			"shown %llu times, last at frame %llu%s; picture %s\n",
			pb->id, pb->client, pb->desc.width, pb->desc.height, pb->desc.drm_format,
			(unsigned long long)pb->desc.modifier, pb->desc.strides[0], (unsigned long long)pb->made_at,
			(unsigned long long)pb->shown, (unsigned long long)pb->last_shown,
			on_screen ? " (on screen now)" : "", what);
	}
	fclose(f);
	wlh_log(WLH_INFO, "buffer dump written to %s", dir);
}

/* ----------------------------------------------------------------- region */

static void region_destroy_req(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static void region_noop(struct wl_object *o, union wl_arg *a) { (void)o; (void)a; }
static const wl_handler region_handlers[] = { region_destroy_req, region_noop, region_noop };

/* ---------------------------------------------------------------- surface */

struct wlh_surface *wlh_surface_from_object(struct wl_object *o)
{
	if (!o || o->iface != &wl_surface_iface)
		return NULL;
	return o->data;
}

static void surface_destroy(struct wl_object *o)
{
	struct wlh_surface *s = o->data;
	struct wlh_comp *comp = s->comp;
	wlh_seat_surface_gone(comp, s);
	if (s->role == WLH_ROLE_TOPLEVEL)
		wlh_comp_toplevel_unmapped(comp, s);
	for (int i = 0; i < WLH_MAX_SLOTS; i++)
		if (comp->slots[i].surface == s)
			comp->slots[i].surface = NULL;
	if (s->xdg)
		s->xdg->surface = NULL;
	struct wl_link *pos, *tmp;
	struct wl_link *lists[] = { &s->pending.frames, &s->current.frames };
	for (int i = 0; i < 2; i++)
		wl_for_each_safe(pos, tmp, lists[i]) {
			struct wlh_frame_cb *f = wl_container_of(pos, struct wlh_frame_cb, link);
			f->obj->data = NULL;
			wl_link_remove(&f->link);
			free(f);
		}
	discard_feedbacks(&s->pending.feedbacks);
	discard_feedbacks(&s->current.feedbacks);
	if (s->pending.acquire_fence >= 0)
		close(s->pending.acquire_fence);
	if (s->pending.buffer)
		wlh_buffer_unlock(s->pending.buffer);
	if (s->current.buffer)
		wlh_buffer_unlock(s->current.buffer);
	if (s->fractional)
		s->fractional->data = NULL;
	if (s->viewport)
		s->viewport->data = NULL;
	wl_link_remove(&s->link);
	free(s);
}

static void surface_destroy_req(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }

static void surface_attach(struct wl_object *o, union wl_arg *a)
{
	struct wlh_surface *s = o->data;
	struct wlh_buffer *b = NULL;
	if (a[0].o) {
		struct wl_object *bo = wl_object_get(o, a[0].o, &wl_buffer_iface, true);
		if (!bo)
			return;
		b = bo->data;
	}
	if (s->pending.buffer)
		wlh_buffer_unlock(s->pending.buffer);
	s->pending.buffer = b;
	wlh_buffer_lock(b);
	s->pending.attached = true;
	if (o->version < 5) {
		s->pending.dx = a[1].i;
		s->pending.dy = a[2].i;
	}
}

static void surface_damage(struct wl_object *o, union wl_arg *a)
{
	struct wlh_surface *s = o->data;
	struct wlh_rect r = { a[0].i, a[1].i, a[2].i, a[3].i };
	wlh_rect_union(&s->pending.damage, &r);
}

static void surface_frame(struct wl_object *o, union wl_arg *a)
{
	struct wlh_surface *s = o->data;
	struct wlh_frame_cb *f = calloc(1, sizeof(*f));
	if (!f) {
		wl_client_post_no_memory(o->client);
		return;
	}
	f->obj = wl_object_create(o->client, a[0].n, &wl_callback_iface, 1, NULL, f, frame_cb_destroy);
	if (!f->obj) {
		free(f);
		return;
	}
	wl_link_insert(&s->pending.frames, &f->link);
}

static void surface_set_region(struct wl_object *o, union wl_arg *a) { (void)o; (void)a; }

static void surface_commit(struct wl_object *o, union wl_arg *a)
{
	(void)a;
	struct wlh_surface *s = o->data;
	struct wlh_comp *comp = s->comp;
	struct wlh_buffer *old = NULL;
	if (s->pending.attached) {
		old = s->current.buffer;
		s->current.buffer = s->pending.buffer; /* the pending lock moves to current */
		s->pending.buffer = NULL;
		s->pending.attached = false;
		if (s->current.buffer)
			s->current.buffer->release_pending = true;
	}
	s->current.scale = s->pending.scale;
	s->current.transform = s->pending.transform;
	s->current.damage = s->pending.damage;
	s->current.buffer_damage = s->pending.buffer_damage;
	memset(&s->pending.damage, 0, sizeof(s->pending.damage));
	memset(&s->pending.buffer_damage, 0, sizeof(s->pending.buffer_damage));
	if (s->current.acquire_fence >= 0)
		close(s->current.acquire_fence);
	s->current.acquire_fence = s->pending.acquire_fence;
	s->pending.acquire_fence = -1;
	list_move(&s->current.frames, &s->pending.frames);
	/* feedback for a frame that is replaced before it was shown is discarded */
	discard_feedbacks(&s->current.feedbacks);
	list_move(&s->current.feedbacks, &s->pending.feedbacks);
	s->commits++;

	if (s->role == WLH_ROLE_TOPLEVEL || s->role == WLH_ROLE_POPUP) {
		wlh_comp_surface_committed(comp, s);
	} else if (s->current.buffer) {
		/* cursors, subsurfaces and role-less surfaces are not shown: the
		 * nested compositor is expected to draw its own cursor
		 * (WLR_NO_HARDWARE_CURSORS=1). Let the buffer go at once. */
		struct wlh_buffer *b = s->current.buffer;
		s->current.buffer = NULL;
		wlh_buffer_unlock(b);
	}
	if (old)
		wlh_buffer_unlock(old);
}

static void surface_set_buffer_transform(struct wl_object *o, union wl_arg *a)
{
	struct wlh_surface *s = o->data;
	s->pending.transform = a[0].i;
}

static void surface_set_buffer_scale(struct wl_object *o, union wl_arg *a)
{
	struct wlh_surface *s = o->data;
	if (a[0].i < 1) {
		wl_post_error(o, WL_SURFACE_ERROR_INVALID_SCALE, "scale %d", a[0].i);
		return;
	}
	s->pending.scale = a[0].i;
}

static void surface_damage_buffer(struct wl_object *o, union wl_arg *a)
{
	struct wlh_surface *s = o->data;
	struct wlh_rect r = { a[0].i, a[1].i, a[2].i, a[3].i };
	wlh_rect_union(&s->pending.buffer_damage, &r);
}

static void surface_offset(struct wl_object *o, union wl_arg *a)
{
	struct wlh_surface *s = o->data;
	s->pending.dx = a[0].i;
	s->pending.dy = a[1].i;
}

static const wl_handler surface_handlers[] = {
	surface_destroy_req, surface_attach, surface_damage, surface_frame,
	surface_set_region, surface_set_region, surface_commit,
	surface_set_buffer_transform, surface_set_buffer_scale,
	surface_damage_buffer, surface_offset,
};

void wlh_surface_enter_slot(struct wlh_surface *s, struct wlh_slot *slot)
{
	if (s->entered_output)
		return;
	struct wl_link *pos;
	for (pos = slot->resources.next; pos != &slot->resources; pos = pos->next) {
		struct wl_object *out = wl_container_of(pos, struct wl_object, link);
		if (out->client == s->obj->client) {
			wl_send(s->obj, WL_SURFACE_EV_ENTER, out);
			s->entered_output = true;
		}
	}
	if (s->obj->version >= WL_SURFACE_EV_PREFERRED_BUFFER_SCALE_SINCE)
		wl_send(s->obj, WL_SURFACE_EV_PREFERRED_BUFFER_SCALE, 1);
}

/* ------------------------------------------------------------ compositor */

static void compositor_create_surface(struct wl_object *o, union wl_arg *a)
{
	struct wlh_comp *comp = o->data;
	struct wlh_surface *s = calloc(1, sizeof(*s));
	if (!s) {
		wl_client_post_no_memory(o->client);
		return;
	}
	s->comp = comp;
	s->slot = -1;
	state_init(&s->pending);
	state_init(&s->current);
	s->obj = wl_object_create(o->client, a[0].n, &wl_surface_iface, o->version,
		surface_handlers, s, surface_destroy);
	if (!s->obj) {
		free(s);
		return;
	}
	wl_link_insert(&comp->surfaces, &s->link);
}

static void compositor_create_region(struct wl_object *o, union wl_arg *a)
{
	wl_object_create(o->client, a[0].n, &wl_region_iface, o->version, region_handlers, NULL, NULL);
}

static const wl_handler compositor_handlers[] = { compositor_create_surface, compositor_create_region };

static void bind_compositor(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	wl_object_create(c, id, &wl_compositor_iface, version, compositor_handlers, data, NULL);
}

/* --------------------------------------------------------- subcompositor */

static void subsurface_destroy_req(struct wl_object *o, union wl_arg *a)
{
	(void)a;
	wl_object_destroy(o);
}
static void subsurface_noop(struct wl_object *o, union wl_arg *a) { (void)o; (void)a; }
static const wl_handler subsurface_handlers[] = {
	subsurface_destroy_req, subsurface_noop, subsurface_noop, subsurface_noop,
	subsurface_noop, subsurface_noop,
};

static void subcomp_destroy(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static void subcomp_get_subsurface(struct wl_object *o, union wl_arg *a)
{
	struct wl_object *so = wl_object_get(o, a[1].o, &wl_surface_iface, false);
	if (!so)
		return;
	struct wlh_surface *s = so->data;
	if (s->role != WLH_ROLE_NONE && s->role != WLH_ROLE_SUBSURFACE) {
		wl_post_error(o, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE, "surface already has a role");
		return;
	}
	static bool warned;
	if (!warned) {
		wlh_log(WLH_WARN, "subsurfaces are accepted but not shown");
		warned = true;
	}
	s->role = WLH_ROLE_SUBSURFACE;
	wl_object_create(o->client, a[0].n, &wl_subsurface_iface, o->version, subsurface_handlers, s, NULL);
}
static const wl_handler subcomp_handlers[] = { subcomp_destroy, subcomp_get_subsurface };

static void bind_subcompositor(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	wl_object_create(c, id, &wl_subcompositor_iface, version, subcomp_handlers, data, NULL);
}

/* ------------------------------------------------------------- viewporter */

static void viewport_destroy(struct wl_object *o)
{
	struct wlh_surface *s = o->data;
	if (s) {
		s->viewport = NULL;
		s->vp_dst_w = s->vp_dst_h = 0;
	}
}
static void viewport_destroy_req(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static void viewport_set_source(struct wl_object *o, union wl_arg *a) { (void)o; (void)a; }
static void viewport_set_destination(struct wl_object *o, union wl_arg *a)
{
	struct wlh_surface *s = o->data;
	if (s) {
		s->vp_dst_w = a[0].i;
		s->vp_dst_h = a[1].i;
	}
}
static const wl_handler viewport_handlers[] = { viewport_destroy_req, viewport_set_source, viewport_set_destination };

static void viewporter_destroy(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static void viewporter_get_viewport(struct wl_object *o, union wl_arg *a)
{
	struct wl_object *so = wl_object_get(o, a[1].o, &wl_surface_iface, false);
	if (!so)
		return;
	struct wlh_surface *s = so->data;
	if (s->viewport) {
		wl_post_error(o, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS, "surface has a viewport");
		return;
	}
	s->viewport = wl_object_create(o->client, a[0].n, &wp_viewport_iface, 1, viewport_handlers, s, viewport_destroy);
}
static const wl_handler viewporter_handlers[] = { viewporter_destroy, viewporter_get_viewport };
static void bind_viewporter(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	wl_object_create(c, id, &wp_viewporter_iface, version, viewporter_handlers, data, NULL);
}

/* ----------------------------------------------------------- presentation */

static void presentation_destroy(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static void presentation_feedback(struct wl_object *o, union wl_arg *a)
{
	struct wl_object *so = wl_object_get(o, a[0].o, &wl_surface_iface, false);
	if (!so)
		return;
	struct wlh_surface *s = so->data;
	struct wlh_feedback *f = calloc(1, sizeof(*f));
	if (!f) {
		wl_client_post_no_memory(o->client);
		return;
	}
	f->surface = s;
	f->obj = wl_object_create(o->client, a[1].n, &wp_presentation_feedback_iface, 1, NULL, f, feedback_destroy);
	if (!f->obj) {
		free(f);
		return;
	}
	wl_link_insert(&s->pending.feedbacks, &f->link);
}
static const wl_handler presentation_handlers[] = { presentation_destroy, presentation_feedback };
static void bind_presentation(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	struct wl_object *o = wl_object_create(c, id, &wp_presentation_iface, version, presentation_handlers, data, NULL);
	if (o)
		wl_send(o, WP_PRESENTATION_EV_CLOCK_ID, (uint32_t)1 /* CLOCK_MONOTONIC */);
}

/* ------------------------------------------------------ fractional scale */

static void fractional_destroy(struct wl_object *o)
{
	struct wlh_surface *s = o->data;
	if (s)
		s->fractional = NULL;
}
static void fractional_destroy_req(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static const wl_handler fractional_handlers[] = { fractional_destroy_req };

void wlh_comp_send_fractional(struct wlh_comp *comp, struct wlh_surface *s)
{
	(void)comp;
	if (s->fractional)
		wl_send(s->fractional, WP_FRACTIONAL_SCALE_V1_EV_PREFERRED_SCALE, (uint32_t)120);
}

static void fracmgr_destroy(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static void fracmgr_get(struct wl_object *o, union wl_arg *a)
{
	struct wl_object *so = wl_object_get(o, a[1].o, &wl_surface_iface, false);
	if (!so)
		return;
	struct wlh_surface *s = so->data;
	if (s->fractional) {
		wl_post_error(o, WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS, "exists");
		return;
	}
	s->fractional = wl_object_create(o->client, a[0].n, &wp_fractional_scale_v1_iface, 1,
		fractional_handlers, s, fractional_destroy);
	wlh_comp_send_fractional(s->comp, s);
}
static const wl_handler fracmgr_handlers[] = { fracmgr_destroy, fracmgr_get };
static void bind_fracmgr(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	wl_object_create(c, id, &wp_fractional_scale_manager_v1_iface, version, fracmgr_handlers, data, NULL);
}

/* ----------------------------------------------------- xdg decoration */

static void deco_destroy_req(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static void deco_set_mode(struct wl_object *o, union wl_arg *a)
{
	(void)a;
	/* always "server side": the toplevel is fullscreen and we draw nothing */
	wl_send(o, ZXDG_TOPLEVEL_DECORATION_V1_EV_CONFIGURE, (uint32_t)ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}
static const wl_handler deco_handlers[] = { deco_destroy_req, deco_set_mode, deco_set_mode };
static void decomgr_destroy(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }
static void decomgr_get(struct wl_object *o, union wl_arg *a)
{
	struct wl_object *d = wl_object_create(o->client, a[0].n, &zxdg_toplevel_decoration_v1_iface, o->version,
		deco_handlers, NULL, NULL);
	if (d)
		wl_send(d, ZXDG_TOPLEVEL_DECORATION_V1_EV_CONFIGURE, (uint32_t)ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}
static const wl_handler decomgr_handlers[] = { decomgr_destroy, decomgr_get };
static void bind_decomgr(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	wl_object_create(c, id, &zxdg_decoration_manager_v1_iface, version, decomgr_handlers, data, NULL);
}

void wlh_core_init(struct wlh_comp *comp)
{
	struct wlh_server *s = &comp->srv;
	wl_global_add(s, &wl_compositor_iface, 6, comp, bind_compositor);
	wl_global_add(s, &wl_subcompositor_iface, 1, comp, bind_subcompositor);
	wl_global_add(s, &wp_viewporter_iface, 1, comp, bind_viewporter);
	wl_global_add(s, &wp_presentation_iface, 1, comp, bind_presentation);
	wl_global_add(s, &wp_fractional_scale_manager_v1_iface, 1, comp, bind_fracmgr);
	wl_global_add(s, &zxdg_decoration_manager_v1_iface, 1, comp, bind_decomgr);
}

/* ----------------------------------------------------------- presenting */

struct wlh_slot *wlh_slot_for_surface(struct wlh_comp *comp, struct wlh_surface *s)
{
	if (s->slot < 0 || s->slot >= WLH_MAX_SLOTS)
		return NULL;
	struct wlh_slot *slot = &comp->slots[s->slot];
	return slot->surface == s ? slot : NULL;
}

void wlh_slot_logical_size(const struct wlh_slot *slot, int32_t *w, int32_t *h)
{
	int32_t div = slot->render_divisor_120 >= 120 ? slot->render_divisor_120 : 120;
	*w = (int32_t)((int64_t)slot->width_px * 120 / div);
	*h = (int32_t)((int64_t)slot->height_px * 120 / div);
	if (*w < 1)
		*w = 1;
	if (*h < 1)
		*h = 1;
}

/* Map a foreign dma-buf (linear, single plane) and copy it: the fallback
 * when the client did not render into one of our buffers. */
#define WLH_DMA_BUF_SYNC_READ (1 << 0)
#define WLH_DMA_BUF_SYNC_START (0 << 2)
#define WLH_DMA_BUF_SYNC_END (1 << 2)
struct wlh_dma_buf_sync {
	uint64_t flags;
};
#define WLH_DMA_BUF_IOCTL_SYNC _IOW('b', 0, struct wlh_dma_buf_sync)

static bool present_dmabuf_copy(struct wlh_comp *comp, struct wlh_slot *slot, struct wlh_buffer *b,
	const struct wlh_rect *dmg, int n)
{
	static bool warned_mod;
	if (b->modifier != WLH_MOD_LINEAR && b->modifier != WLH_MOD_INVALID) {
		if (!warned_mod) {
			wlh_log(WLH_WARN, "foreign dma-buf with modifier 0x%llx can't be copied on the CPU",
				(unsigned long long)b->modifier);
			warned_mod = true;
		}
		return false;
	}
	size_t len = (size_t)b->offsets[0] + (size_t)b->strides[0] * (size_t)b->height;
	void *map = mmap(NULL, len, PROT_READ, MAP_SHARED, b->fds[0], 0);
	if (map == MAP_FAILED) {
		static bool warned_map;
		if (!warned_map) {
			wlh_log(WLH_WARN, "mmap of a foreign dma-buf failed: %s", strerror(errno));
			warned_map = true;
		}
		return false;
	}
	struct wlh_dma_buf_sync sync = { WLH_DMA_BUF_SYNC_START | WLH_DMA_BUF_SYNC_READ };
	ioctl(b->fds[0], WLH_DMA_BUF_IOCTL_SYNC, &sync);
	bool shown = comp->platform->ops->present_copy(comp->platform->data, slot->index,
		(const uint8_t *)map + b->offsets[0], b->width, b->height, (int32_t)b->strides[0], b->format, dmg, n);
	sync.flags = WLH_DMA_BUF_SYNC_END | WLH_DMA_BUF_SYNC_READ;
	ioctl(b->fds[0], WLH_DMA_BUF_IOCTL_SYNC, &sync);
	munmap(map, len);
	return shown;
}

static int wait_fence(int fd, int timeout_ms)
{
	if (fd < 0)
		return 0;
	struct pollfd p = { .fd = fd, .events = POLLIN };
	return poll(&p, 1, timeout_ms);
}

static void note_path(struct wlh_slot *slot, int path)
{
	if (slot->last_path && slot->last_path != path)
		slot->path_switches++;
	slot->last_path = path;
}

size_t wlh_comp_stats_text(const struct wlh_comp *comp, char *buf, size_t size)
{
	size_t n = 0;
	if (size)
		buf[0] = 0;
	for (int i = 0; i < WLH_MAX_SLOTS && n < size; i++) {
		const struct wlh_slot *s = &comp->slots[i];
		if (!s->has_window && !s->frames_presented)
			continue;
		int w = snprintf(buf + n, size - n,
			"slot %d: window %dx%d%s, presented %llu, zero copy %llu, copied %llu, dropped %llu, "
			"switches between zero copy and copy %llu\n"
			"slot %d: frames sent by the desktop %llu, refused by Android %llu, last frame %dx%d, "
			"window changes %llu, old-size frames kept off the screen %llu (last %dx%d, configured %dx%d)%s\n",
			i, s->width_px, s->height_px, s->visible ? "" : " (hidden)",
			(unsigned long long)s->frames_presented, (unsigned long long)s->frames_zero_copy,
			(unsigned long long)s->frames_copied, (unsigned long long)s->frames_dropped,
			(unsigned long long)s->path_switches,
			i, (unsigned long long)s->commits, (unsigned long long)s->frames_refused,
			s->shown_w, s->shown_h, (unsigned long long)s->windows, (unsigned long long)s->frames_wrong_size,
			s->kept_w, s->kept_h, s->kept_cfg_w, s->kept_cfg_h,
			s->first_frame_due ? ", waiting for the first frame" : "");
		if (w < 0)
			break;
		n += (size_t)w < size - n ? (size_t)w : size - n - 1;
		const struct wlh_platform_ops *ops = comp->platform ? comp->platform->ops : NULL;
		if (ops && ops->stats_text && n + 1 < size)
			n += ops->stats_text(comp->platform->data, i, buf + n, size - n);
	}
	return n;
}

static bool slot_present_buffer(struct wlh_comp *comp, struct wlh_slot *slot, struct wlh_surface *s,
	bool full, int acquire_fence)
{
	struct wlh_buffer *b = s->current.buffer;
	const struct wlh_platform_ops *ops = comp->platform->ops;
	if (!b || !slot->has_window || !slot->visible) {
		if (acquire_fence >= 0)
			close(acquire_fence);
		return false;
	}

	if (b->type == WLH_BUF_DMABUF && b->host && comp->cfg.zero_copy && ops->present_host) {
		wlh_buffer_lock(b); /* until the platform releases it */
		if (ops->present_host(comp->platform->data, slot->index, b->host->desc.handle,
			b->width, b->height, acquire_fence, b)) {
			slot->frames_zero_copy++;
			comp->frames_shown++;
			b->host->shown++;
			b->host->last_shown = comp->frames_shown;
			slot->shown_host = b->host;
			slot->shown_w = b->width;
			slot->shown_h = b->height;
			note_path(slot, 1);
			return true;
		}
		wlh_buffer_unlock(b);
		slot->frames_refused++;
		return false;
	}

	/* copy path: damage of this commit plus the last few */
	struct wlh_rect d = s->current.buffer_damage;
	struct wlh_rect sd = s->current.damage;
	if (!wlh_rect_empty(&sd)) {
		int sc = s->current.scale > 0 ? s->current.scale : 1;
		sd.x *= sc;
		sd.y *= sc;
		sd.w *= sc;
		sd.h *= sc;
		wlh_rect_union(&d, &sd);
	}
	wlh_rect_clip(&d, b->width, b->height);
	slot->damage_hist[slot->damage_idx] = d;
	slot->damage_idx = (slot->damage_idx + 1) % WLH_DAMAGE_HISTORY;
	struct wlh_rect u = { 0, 0, 0, 0 };
	for (int i = 0; i < WLH_DAMAGE_HISTORY; i++)
		wlh_rect_union(&u, &slot->damage_hist[i]);
	wlh_rect_clip(&u, b->width, b->height); /* the history can hold rects of a larger earlier buffer */
	if (full || slot->full_copies_left > 0) {
		if (slot->full_copies_left > 0)
			slot->full_copies_left--;
		u = (struct wlh_rect){ 0, 0, b->width, b->height };
	}
	if (wlh_rect_empty(&u)) {
		if (acquire_fence >= 0)
			close(acquire_fence);
		return true; /* nothing changed: still a frame for pacing */
	}
	if (acquire_fence >= 0) {
		wait_fence(acquire_fence, 100);
		close(acquire_fence);
	}
	bool shown = false;
	if (b->type == WLH_BUF_SHM) {
		const void *px = wlh_buffer_shm_data(b);
		if (px)
			shown = ops->present_copy(comp->platform->data, slot->index, px, b->width, b->height,
				b->stride, b->format, &u, 1);
	} else if (comp->cfg.dmabuf_copy_fallback) {
		shown = present_dmabuf_copy(comp, slot, b, &u, 1);
	}
	if (shown) {
		slot->frames_copied++;
		slot->shown_w = b->width;
		slot->shown_h = b->height;
		note_path(slot, 2);
		if (ops->hide_host)
			ops->hide_host(comp->platform->data, slot->index);
	} else {
		slot->frames_dropped++;
	}
	return shown;
}

/* A frame of the slot's toplevel is on screen: the first one after a map
 * tells the UI, so its "waiting for the first frame" overlay goes. This is
 * per map, not per slot: a restarted desktop maps a new toplevel. */
static void slot_frame_shown(struct wlh_comp *comp, struct wlh_slot *slot)
{
	slot->frame_pending = true;
	if (!slot->first_frame_due)
		return;
	slot->first_frame_due = false;
	if (comp->platform->ops->first_frame)
		comp->platform->ops->first_frame(comp->platform->data, slot->index);
}

/* A wlroots desktop on the phone sometimes sends frames of an old size
 * (1280x720, from before its first resize) between its right-sized frames:
 * an old black picture flashed on every key press. Once a frame of the
 * configured size was shown, frames of another size are kept off the screen
 * while the configure is still that size (the last good frame stays), and
 * the client is configured again. A short run of them is all that is kept:
 * after that they are shown, so the screen never holds an old picture for
 * long. */
#define WLH_WRONG_SIZE_RUN_MAX 4

static bool frame_fits(const struct wlh_surface *s)
{
	const struct wlh_xdg_surface *x = s->xdg;
	if (!x || !s->current.buffer || x->cfg_w <= 0 || x->cfg_h <= 0)
		return true; /* nothing to compare with */
	int32_t w, h;
	wlh_surface_logical_size(s, &w, &h);
	return w == x->cfg_w && h == x->cfg_h;
}

static bool keep_off_screen(struct wlh_slot *slot, const struct wlh_surface *s, bool fits)
{
	const struct wlh_xdg_surface *x = s->xdg;
	if (fits || !slot->shown_fits || !x)
		return false;
	/* only while we still ask for the size of the last good frame: after
	 * a real resize the old-size frames are the best there is */
	if (x->cfg_w != slot->good_w || x->cfg_h != slot->good_h)
		return false;
	return slot->wrong_size_run < WLH_WRONG_SIZE_RUN_MAX;
}

static void note_commit(struct wlh_slot *slot, const struct wlh_surface *s, char what)
{
	struct wlh_commit_note *n = &slot->commit_log[slot->commit_log_next++ % 48];
	const struct wlh_buffer *b = s->current.buffer;
	n->host_id = b && b->host ? b->host->id : 0;
	wlh_surface_logical_size(s, &n->w, &n->h);
	n->cfg_w = s->xdg ? s->xdg->cfg_w : 0;
	n->cfg_h = s->xdg ? s->xdg->cfg_h : 0;
	n->what = what;
}

static void slot_present_current(struct wlh_comp *comp, struct wlh_slot *slot)
{
	struct wlh_surface *s = slot->surface;
	if (!s || !s->xdg || !s->xdg->mapped)
		return;
	bool fits = frame_fits(s);
	if (keep_off_screen(slot, s, fits))
		return; /* the last good frame stays */
	if (slot_present_buffer(comp, slot, s, true, -1)) {
		slot->shown_fits = fits;
		if (fits)
			wlh_surface_logical_size(s, &slot->good_w, &slot->good_h);
		slot_frame_shown(comp, slot);
	}
}

/*
 * A nested compositor can miss the size of the first configure: wlroots'
 * Wayland backend turns it into an output state request while its output is
 * still being created, before the compositor (labwc) listens for those, and
 * the output keeps wlroots' default 1280x720. The host would then stretch a
 * landscape picture over the portrait window. So when a toplevel that has
 * acked our last configure keeps committing another size, send the
 * configure again, a few times per size.
 */
/* The surface's size in surface coordinates: the viewport's destination if
 * set, else the buffer divided by its scale. */
static void wlh_surface_logical_size(const struct wlh_surface *s, int32_t *w, int32_t *h)
{
	if (s->vp_dst_w > 0 && s->vp_dst_h > 0) {
		*w = s->vp_dst_w;
		*h = s->vp_dst_h;
		return;
	}
	int32_t scale = s->current.scale > 0 ? s->current.scale : 1;
	*w = s->current.buffer ? s->current.buffer->width / scale : 0;
	*h = s->current.buffer ? s->current.buffer->height / scale : 0;
}

static void check_configured_size(struct wlh_comp *comp, struct wlh_slot *slot, struct wlh_surface *s)
{
	struct wlh_xdg_surface *x = s->xdg;
	struct wlh_buffer *b = s->current.buffer;
	if (!x || !b || x->cfg_w <= 0 || x->cfg_h <= 0)
		return;
	if (x->pending_serial && x->acked_serial < x->pending_serial)
		return; /* the client has not answered the last configure yet */
	int32_t w, h;
	wlh_surface_logical_size(s, &w, &h);
	if (w == x->cfg_w && h == x->cfg_h) {
		x->resent_configures = 0;
		return;
	}
	if (x->resent_configures >= 3)
		return;
	x->resent_configures++;
	wlh_log(WLH_INFO, "toplevel on slot %d committed %dx%d after a %dx%d configure; configuring again",
		slot->index, w, h, x->cfg_w, x->cfg_h);
	wlh_comp_configure_slot(comp, slot->index);
}

void wlh_comp_surface_committed(struct wlh_comp *comp, struct wlh_surface *s)
{
	struct wlh_xdg_surface *x = s->xdg;
	if (!x)
		return;
	if (!x->configured) {
		/* first commit without a buffer: the client waits for configure */
		if (s->current.buffer) {
			wl_post_error(x->obj, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER, "buffer before configure");
			return;
		}
		if (!x->pending_serial)
			wlh_comp_configure_slot(comp, s->slot);
		return;
	}
	if (!s->current.buffer) {
		if (x->mapped) {
			x->mapped = false;
			wlh_comp_toplevel_unmapped(comp, s);
		}
		return;
	}
	if (!x->mapped) {
		x->mapped = true;
		wlh_comp_toplevel_mapped(comp, s);
	}
	if (s->role != WLH_ROLE_TOPLEVEL)
		return; /* popups are accepted but not shown */
	struct wlh_slot *slot = wlh_slot_for_surface(comp, s);
	if (!slot) {
		/* no output for this toplevel: drop the frame, keep the client going */
		s->current.buffer->release_pending = true;
		return;
	}
	int fence = s->current.acquire_fence;
	s->current.acquire_fence = -1;
	slot->commits++;
	bool fits = frame_fits(s);
	if (keep_off_screen(slot, s, fits)) {
		int32_t w, h;
		wlh_surface_logical_size(s, &w, &h);
		slot->kept_w = w;
		slot->kept_h = h;
		slot->kept_cfg_w = x->cfg_w;
		slot->kept_cfg_h = x->cfg_h;
		if (slot->frames_wrong_size++ < 5 || slot->frames_wrong_size % 100 == 0)
			wlh_log(WLH_INFO, "slot %d: kept a %dx%d frame off the screen (configured %dx%d, %llu so far)",
				slot->index, w, h, x->cfg_w, x->cfg_h, (unsigned long long)slot->frames_wrong_size);
		slot->wrong_size_run++;
		note_commit(slot, s, 'k');
		if (fence >= 0)
			close(fence);
		/* ask for the right size again (at most a few times in a row) */
		check_configured_size(comp, slot, s);
		/* the client is told it was shown, so it keeps drawing; the
		 * buffer goes back to it with the next commit */
		slot->frame_pending = true;
		return;
	}
	slot->wrong_size_run = fits ? 0 : slot->wrong_size_run;
	check_configured_size(comp, slot, s);
	if (slot_present_buffer(comp, slot, s, false, fence)) {
		slot->frames_presented++;
		slot->shown_fits = fits;
		if (fits)
			wlh_surface_logical_size(s, &slot->good_w, &slot->good_h);
		note_commit(slot, s, 's');
		slot_frame_shown(comp, slot);
	} else {
		note_commit(slot, s, 'r');
	}
}

void wlh_comp_toplevel_mapped(struct wlh_comp *comp, struct wlh_surface *s)
{
	struct wlh_slot *slot = wlh_slot_for_surface(comp, s);
	if (slot) {
		wlh_surface_enter_slot(s, slot);
		slot->full_copies_left = WLH_DAMAGE_HISTORY;
		slot->first_frame_due = true;
		slot->shown_fits = false;
		slot->wrong_size_run = 0;
		if (slot->index == 0 && slot->visible)
			wlh_seat_keyboard_focus(comp, s);
	}
	if (comp->platform->ops->toplevel_changed && s->xdg)
		comp->platform->ops->toplevel_changed(comp->platform->data, s->slot, s->xdg->title, s->xdg->app_id, true);
}

void wlh_comp_toplevel_unmapped(struct wlh_comp *comp, struct wlh_surface *s)
{
	wlh_seat_surface_gone(comp, s);
	if (s->slot >= 0 && comp->platform->ops->hide_host)
		comp->platform->ops->hide_host(comp->platform->data, s->slot);
	if (comp->platform->ops->toplevel_changed && s->xdg)
		comp->platform->ops->toplevel_changed(comp->platform->data, s->slot, s->xdg->title, s->xdg->app_id, false);
}

/* --------------------------------------------------------------- init/run */

static void comp_client_destroyed(struct wl_client *c)
{
	struct wlh_comp *comp = c->srv->comp;
	int n = 0;
	struct wl_link *pos;
	for (pos = comp->srv.clients.next; pos != &comp->srv.clients; pos = pos->next)
		n++;
	if (comp->platform->ops->clients_changed)
		comp->platform->ops->clients_changed(comp->platform->data, n - 1);
}

static void comp_client_created(struct wl_client *c)
{
	struct wlh_comp *comp = c->srv->comp;
	int n = 0;
	struct wl_link *pos;
	for (pos = comp->srv.clients.next; pos != &comp->srv.clients; pos = pos->next)
		n++;
	if (comp->platform->ops->clients_changed)
		comp->platform->ops->clients_changed(comp->platform->data, n);
}

int wlh_comp_init(struct wlh_comp *comp, const struct wlh_config *cfg, struct wlh_platform *platform)
{
	memset(comp, 0, sizeof(*comp));
	comp->cfg = *cfg;
	comp->platform = platform;
	wlh_log_threshold = cfg->log_level;
	pthread_mutex_init(&comp->lock, NULL);
	wl_link_init(&comp->surfaces);
	wl_link_init(&comp->helpers);
	wl_link_init(&comp->pool_buffers);
	wl_link_init(&comp->pending_releases);
	comp->start_ns = wlh_now_ns();
	for (int i = 0; i < WLH_MAX_SLOTS; i++) {
		struct wlh_slot *s = &comp->slots[i];
		s->index = i;
		s->exists = (i == 0);
		s->width_px = 1280;
		s->height_px = 720;
		s->refresh_mhz = 60000;
		s->scale_120 = 120;
		s->render_divisor_120 = 120;
		snprintf(s->name, sizeof(s->name), "ANDROID-%d", i + 1);
		snprintf(s->description, sizeof(s->description), i == 0 ? "Android screen" : "Android external display");
		wl_link_init(&s->resources);
	}
	int r = wlh_server_init(&comp->srv, cfg->socket_path[0] ? cfg->socket_path : NULL);
	if (r < 0) {
		wlh_log(WLH_ERROR, "server init on %s: %s", cfg->socket_path, strerror(-r));
		wlh_server_finish(&comp->srv);
		return r;
	}
	comp->srv.comp = comp;
	comp->srv.on_wake = comp_on_wake;
	comp->srv.on_client_destroy = comp_client_destroyed;
	comp->srv.on_client_create = comp_client_created;
	wlh_core_init(comp);
	wlh_shm_init(comp);
	if (cfg->dmabuf)
		wlh_dmabuf_init(comp);
	if (cfg->zero_copy)
		wlh_pool_init(comp);
	wlh_xdg_init(comp);
	wlh_seat_init(comp);
	wlh_output_init(comp);
	wlh_helper_init(comp);
	return 0;
}

void wlh_comp_run(struct wlh_comp *comp)
{
	while (wlh_server_dispatch(&comp->srv, -1))
		;
}

void wlh_comp_finish(struct wlh_comp *comp)
{
	wlh_server_finish(&comp->srv);
	struct wlh_cmd *c = comp->cmd_head;
	while (c) {
		struct wlh_cmd *n = c->next;
		free(c->text);
		free(c);
		c = n;
	}
	comp->cmd_head = comp->cmd_tail = NULL;
	if (comp->seat.keymap_fd >= 0 && comp->seat.keymap_size)
		close(comp->seat.keymap_fd);
	pthread_mutex_destroy(&comp->lock);
}
