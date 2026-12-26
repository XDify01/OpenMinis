/*
 * OpenMinis host Wayland server: minis_display_helper_v1, the side channel
 * to minis-display-helper in the guest (IME text, clipboard, output scale).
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
#include <sys/epoll.h>
#include <unistd.h>

#define CLIP_MAX (4 << 20)

struct pipe_job {
	struct wlh_comp *comp;
	int fd;
	struct wlh_fd_source *src;
	char *buf;
	size_t len, cap, off;
	char mime[64];
	bool reading;
};

static void job_free(struct pipe_job *j)
{
	wlh_remove_fd(&j->comp->srv, j->src);
	close(j->fd);
	free(j->buf);
	free(j);
}

static void read_ready(void *data, int fd, uint32_t events)
{
	(void)events;
	struct pipe_job *j = data;
	for (;;) {
		if (j->len + 4096 > j->cap) {
			size_t cap = j->cap ? j->cap * 2 : 8192;
			if (cap > CLIP_MAX + 4096) {
				wlh_log(WLH_WARN, "guest clipboard over %d bytes, dropped", CLIP_MAX);
				job_free(j);
				return;
			}
			char *n = realloc(j->buf, cap);
			if (!n) {
				job_free(j);
				return;
			}
			j->buf = n;
			j->cap = cap;
		}
		ssize_t r = read(fd, j->buf + j->len, j->cap - j->len);
		if (r > 0) {
			j->len += (size_t)r;
			continue;
		}
		if (r < 0 && (errno == EAGAIN || errno == EINTR))
			return;
		break; /* EOF or error */
	}
	if (j->comp->platform->ops->guest_clipboard && j->len > 0)
		j->comp->platform->ops->guest_clipboard(j->comp->platform->data, j->mime, j->buf, j->len);
	job_free(j);
}

static void write_ready(void *data, int fd, uint32_t events)
{
	(void)events;
	struct pipe_job *j = data;
	while (j->off < j->len) {
		ssize_t w = write(fd, j->buf + j->off, j->len - j->off);
		if (w > 0) {
			j->off += (size_t)w;
			continue;
		}
		if (w < 0 && (errno == EAGAIN || errno == EINTR))
			return;
		break;
	}
	job_free(j);
}

/* ------------------------------------------------------------ requests */

static void helper_destroy(struct wl_object *o)
{
	(void)o; /* unlinked by the core */
}

static void helper_destroy_req(struct wl_object *o, union wl_arg *a) { (void)a; wl_object_destroy(o); }

static void helper_text_input_state(struct wl_object *o, union wl_arg *a)
{
	struct wlh_comp *comp = o->data;
	bool enabled = a[0].u != 0;
	comp->text_input_active = enabled;
	if (comp->platform->ops->text_input)
		comp->platform->ops->text_input(comp->platform->data, enabled, a[1].u, a[2].u);
}

static void helper_cursor_rect(struct wl_object *o, union wl_arg *a) { (void)o; (void)a; }

static void helper_guest_clipboard(struct wl_object *o, union wl_arg *a)
{
	struct wlh_comp *comp = o->data;
	int fd = a[1].h;
	struct pipe_job *j = calloc(1, sizeof(*j));
	if (!j) {
		close(fd);
		return;
	}
	j->comp = comp;
	j->fd = fd;
	j->reading = true;
	snprintf(j->mime, sizeof(j->mime), "%s", a[0].s ? a[0].s : "text/plain");
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	j->src = wlh_add_fd(&comp->srv, fd, EPOLLIN, read_ready, j);
	if (!j->src) {
		close(fd);
		free(j);
	}
}

static const wl_handler helper_handlers[] = {
	helper_destroy_req, helper_text_input_state, helper_cursor_rect, helper_guest_clipboard,
};

static void bind_helper(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
	struct wlh_comp *comp = data;
	struct wl_object *o = wl_object_create(c, id, &minis_display_helper_v1_iface, version, helper_handlers, comp,
		helper_destroy);
	if (!o)
		return;
	wl_link_insert(&comp->helpers, &o->link);
	wlh_log(WLH_INFO, "display helper connected (client %u)", c->index);
	wl_send(o, MINIS_DISPLAY_HELPER_V1_EV_OUTPUT_SCALE, comp->slots[0].scale_120);
}

/* -------------------------------------------------------------- events */

#define for_each_helper(pos, comp) for (pos = (comp)->helpers.next; pos != &(comp)->helpers; pos = pos->next)

void wlh_helper_commit(struct wlh_comp *comp, const char *text)
{
	struct wl_link *pos;
	for_each_helper(pos, comp)
		wl_send(wl_container_of(pos, struct wl_object, link), MINIS_DISPLAY_HELPER_V1_EV_COMMIT_STRING, text);
}

void wlh_helper_preedit(struct wlh_comp *comp, const char *text, int begin, int end)
{
	struct wl_link *pos;
	for_each_helper(pos, comp)
		wl_send(wl_container_of(pos, struct wl_object, link), MINIS_DISPLAY_HELPER_V1_EV_PREEDIT_STRING, text,
			begin, end);
}

void wlh_helper_delete(struct wlh_comp *comp, uint32_t before, uint32_t after)
{
	struct wl_link *pos;
	for_each_helper(pos, comp)
		wl_send(wl_container_of(pos, struct wl_object, link), MINIS_DISPLAY_HELPER_V1_EV_DELETE_SURROUNDING_TEXT,
			before, after);
}

void wlh_helper_host_clipboard(struct wlh_comp *comp, const char *text)
{
	struct wl_link *pos;
	for_each_helper(pos, comp) {
		int p[2];
		if (pipe2(p, O_CLOEXEC | O_NONBLOCK) < 0)
			return;
		struct pipe_job *j = calloc(1, sizeof(*j));
		if (!j) {
			close(p[0]);
			close(p[1]);
			return;
		}
		j->comp = comp;
		j->fd = p[1];
		j->len = strlen(text);
		j->buf = malloc(j->len + 1);
		if (!j->buf) {
			close(p[0]);
			close(p[1]);
			free(j);
			return;
		}
		memcpy(j->buf, text, j->len + 1);
		j->src = wlh_add_fd(&comp->srv, p[1], EPOLLOUT, write_ready, j);
		if (!j->src) {
			close(p[1]);
			free(j->buf);
			free(j);
			close(p[0]);
			return;
		}
		wl_send(wl_container_of(pos, struct wl_object, link), MINIS_DISPLAY_HELPER_V1_EV_HOST_CLIPBOARD,
			"text/plain;charset=utf-8", p[0]);
		close(p[0]); /* wl_send duplicated it */
	}
}

void wlh_helper_output_scale(struct wlh_comp *comp, uint32_t scale_120)
{
	struct wl_link *pos;
	for_each_helper(pos, comp)
		wl_send(wl_container_of(pos, struct wl_object, link), MINIS_DISPLAY_HELPER_V1_EV_OUTPUT_SCALE, scale_120);
}

void wlh_helper_init(struct wlh_comp *comp)
{
	wl_global_add(&comp->srv, &minis_display_helper_v1_iface, 1, comp, bind_helper);
}
