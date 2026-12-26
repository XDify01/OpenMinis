/*
 * OpenMinis host Wayland server: event loop, wire protocol, objects,
 * globals, wl_display and wl_registry.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <android/log.h>
#endif

/* ------------------------------------------------------------------ lists */

void wl_link_init(struct wl_link *l) { l->prev = l->next = l; }
void wl_link_insert(struct wl_link *head, struct wl_link *l)
{
	l->prev = head->prev;
	l->next = head;
	head->prev->next = l;
	head->prev = l;
}
void wl_link_remove(struct wl_link *l)
{
	if (!l->next)
		return;
	l->prev->next = l->next;
	l->next->prev = l->prev;
	l->prev = l->next = l;
}
bool wl_link_empty(const struct wl_link *head) { return head->next == head; }

/* ---------------------------------------------------------------- logging */

int wlh_log_threshold = WLH_INFO;

void wlh_log(enum wl_log_level level, const char *fmt, ...)
{
	if ((int)level < wlh_log_threshold)
		return;
	va_list ap;
	va_start(ap, fmt);
#ifdef __ANDROID__
	static const int prio[] = { ANDROID_LOG_DEBUG, ANDROID_LOG_INFO, ANDROID_LOG_WARN, ANDROID_LOG_ERROR };
	__android_log_vprint(prio[level], "MinisWayland", fmt, ap);
#else
	static const char *tag[] = { "D", "I", "W", "E" };
	fprintf(stderr, "[wlhost %s] ", tag[level]);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
#endif
	va_end(ap);
}

uint64_t wlh_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint32_t wlh_next_serial(struct wlh_server *s) { return ++s->serial; }

/* ------------------------------------------------------------- event loop */

struct wlh_fd_source {
	int fd;
	uint32_t events;
	wlh_fd_cb cb;
	void *data;
	bool removed;
	struct wl_link link;
};

struct wlh_fd_source *wlh_add_fd(struct wlh_server *s, int fd, uint32_t events,
	wlh_fd_cb cb, void *data)
{
	struct wlh_fd_source *src = calloc(1, sizeof(*src));
	if (!src)
		return NULL;
	src->fd = fd;
	src->events = events;
	src->cb = cb;
	src->data = data;
	struct epoll_event ev = { .events = events, .data.ptr = src };
	if (epoll_ctl(s->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
		wlh_log(WLH_ERROR, "epoll add fd %d: %s", fd, strerror(errno));
		free(src);
		return NULL;
	}
	wl_link_insert(&s->fd_sources, &src->link);
	return src;
}

void wlh_update_fd(struct wlh_server *s, struct wlh_fd_source *src, uint32_t events)
{
	if (src->events == events)
		return;
	src->events = events;
	struct epoll_event ev = { .events = events, .data.ptr = src };
	epoll_ctl(s->epfd, EPOLL_CTL_MOD, src->fd, &ev);
}

static struct wl_link dead_sources = { &dead_sources, &dead_sources };

void wlh_remove_fd(struct wlh_server *s, struct wlh_fd_source *src)
{
	if (!src || src->removed)
		return;
	epoll_ctl(s->epfd, EPOLL_CTL_DEL, src->fd, NULL);
	src->removed = true;
	wl_link_remove(&src->link);
	/* freed after the current dispatch round, a pending epoll event may still point here */
	wl_link_insert(&dead_sources, &src->link);
}

/* ------------------------------------------------------------------- wire */

static inline uint32_t pad4(uint32_t n) { return (n + 3u) & ~3u; }

static void client_destroy(struct wl_client *c);

static bool out_reserve(struct wl_client *c, size_t extra)
{
	if (c->out_len + extra <= c->out_cap)
		return true;
	size_t cap = c->out_cap ? c->out_cap : 4096;
	while (cap < c->out_len + extra)
		cap *= 2;
	if (cap > 16 * 1024 * 1024) {
		wlh_log(WLH_WARN, "client %u: output buffer over 16 MiB, disconnecting", c->index);
		c->dead = true;
		return false;
	}
	uint8_t *n = realloc(c->out, cap);
	if (!n) {
		c->dead = true;
		return false;
	}
	c->out = n;
	c->out_cap = cap;
	return true;
}

static void out_add_fd(struct wl_client *c, int fd)
{
	int d = fcntl(fd, F_DUPFD_CLOEXEC, 0);
	if (d < 0) {
		wlh_log(WLH_ERROR, "dup fd for client: %s", strerror(errno));
		c->dead = true;
		return;
	}
	if (c->n_out_fds == c->cap_out_fds) {
		int cap = c->cap_out_fds ? c->cap_out_fds * 2 : 16;
		int *n = realloc(c->out_fds, (size_t)cap * sizeof(int));
		if (!n) {
			close(d);
			c->dead = true;
			return;
		}
		c->out_fds = n;
		c->cap_out_fds = cap;
	}
	c->out_fds[c->n_out_fds++] = d;
}

static uint32_t sig_count(const char *sig)
{
	uint32_t n = 0;
	for (; *sig; sig++)
		if (*sig != '?')
			n++;
	return n;
}

void wl_vsend(struct wl_object *obj, uint32_t opcode, va_list ap)
{
	struct wl_client *c = obj->client;
	if (!c || c->dead || obj->zombie)
		return;
	if (opcode >= (uint32_t)obj->iface->n_events) {
		wlh_log(WLH_ERROR, "bug: %s has no event %u", obj->iface->name, opcode);
		return;
	}
	const struct wl_msg_desc *m = &obj->iface->events[opcode];
	if ((uint32_t)m->since > obj->version)
		return; /* the client bound an older version: drop silently */

	uint8_t tmp[WLH_MAX_MSG];
	uint32_t *w = (uint32_t *)tmp;
	size_t len = 8;
	for (const char *p = m->signature; *p; p++) {
		if (*p == '?')
			continue;
		if (len + 4 > sizeof(tmp))
			goto too_big;
		switch (*p) {
		case 'i':
		case 'f':
			w[len / 4] = (uint32_t)va_arg(ap, int32_t);
			len += 4;
			break;
		case 'u':
			w[len / 4] = va_arg(ap, uint32_t);
			len += 4;
			break;
		case 'o':
		case 'n': {
			struct wl_object *o = va_arg(ap, struct wl_object *);
			w[len / 4] = o ? o->id : 0;
			len += 4;
			break;
		}
		case 's': {
			const char *s = va_arg(ap, const char *);
			if (!s) {
				w[len / 4] = 0;
				len += 4;
				break;
			}
			uint32_t sl = (uint32_t)strlen(s) + 1;
			if (len + 4 + pad4(sl) > sizeof(tmp))
				goto too_big;
			w[len / 4] = sl;
			len += 4;
			memset(tmp + len, 0, pad4(sl));
			memcpy(tmp + len, s, sl);
			len += pad4(sl);
			break;
		}
		case 'a': {
			const struct wl_array_arg *a = va_arg(ap, const struct wl_array_arg *);
			uint32_t sz = a ? a->size : 0;
			if (len + 4 + pad4(sz) > sizeof(tmp))
				goto too_big;
			w[len / 4] = sz;
			len += 4;
			memset(tmp + len, 0, pad4(sz));
			if (sz)
				memcpy(tmp + len, a->data, sz);
			len += pad4(sz);
			break;
		}
		case 'h':
			out_add_fd(c, va_arg(ap, int));
			break;
		}
	}
	w[0] = obj->id;
	w[1] = ((uint32_t)len << 16) | opcode;
	if (!out_reserve(c, len))
		return;
	memcpy(c->out + c->out_len, tmp, len);
	c->out_len += len;
	if (wlh_log_threshold <= WLH_DEBUG)
		wlh_log(WLH_DEBUG, "-> %s@%u.%s", obj->iface->name, obj->id, m->name);
	return;
too_big:
	wlh_log(WLH_ERROR, "event %s.%s too large", obj->iface->name, m->name);
}

void wl_send(struct wl_object *obj, uint32_t opcode, ...)
{
	va_list ap;
	va_start(ap, opcode);
	wl_vsend(obj, opcode, ap);
	va_end(ap);
}

void wl_client_flush(struct wl_client *c)
{
	while (c->out_len > 0 || c->n_out_fds > 0) {
		struct iovec iov = { .iov_base = c->out, .iov_len = c->out_len };
		char cbuf[CMSG_SPACE(sizeof(int) * 28)];
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
		int nfds = c->n_out_fds > 28 ? 28 : c->n_out_fds;
		if (nfds > 0) {
			memset(cbuf, 0, sizeof(cbuf));
			msg.msg_control = cbuf;
			msg.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
			struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
			cm->cmsg_level = SOL_SOCKET;
			cm->cmsg_type = SCM_RIGHTS;
			cm->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
			memcpy(CMSG_DATA(cm), c->out_fds, sizeof(int) * nfds);
		}
		if (c->out_len == 0) {
			/* fds can't travel without data; libwayland never does this */
			for (int i = 0; i < c->n_out_fds; i++)
				close(c->out_fds[i]);
			c->n_out_fds = 0;
			break;
		}
		ssize_t n = sendmsg(c->fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN) {
				c->want_write = true;
				return;
			}
			c->dead = true;
			return;
		}
		for (int i = 0; i < nfds; i++)
			close(c->out_fds[i]);
		if (nfds > 0) {
			memmove(c->out_fds, c->out_fds + nfds, sizeof(int) * (size_t)(c->n_out_fds - nfds));
			c->n_out_fds -= nfds;
		}
		memmove(c->out, c->out + n, c->out_len - (size_t)n);
		c->out_len -= (size_t)n;
	}
	c->want_write = false;
}

void wl_client_post_error(struct wl_client *c, uint32_t obj_id, uint32_t code,
	const char *fmt, ...)
{
	if (c->posted_error)
		return;
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	wlh_log(WLH_WARN, "client %u error on object %u (code %u): %s", c->index, obj_id, code, buf);
	struct wl_object *display = wl_object_lookup(c, 1);
	if (display) {
		/* wl_display.error takes an object; fake one with the right id */
		struct wl_object tmp = { .id = obj_id, .client = c };
		wl_send(display, WL_DISPLAY_EV_ERROR, obj_id ? &tmp : NULL, code, buf);
	}
	c->posted_error = true;
	wl_client_flush(c);
	c->dead = true;
}

void wl_post_error(struct wl_object *obj, uint32_t code, const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	wl_client_post_error(obj->client, obj->id, code, "%s@%u: %s", obj->iface->name, obj->id, buf);
}

void wl_client_post_no_memory(struct wl_client *c)
{
	wl_client_post_error(c, 1, WL_DISPLAY_ERROR_NO_MEMORY, "no memory");
}

void wl_client_kill(struct wl_client *c) { c->dead = true; }

/* ---------------------------------------------------------------- objects */

static bool slot_put(struct wl_object ***arr, uint32_t *n, uint32_t idx, struct wl_object *o)
{
	if (idx >= *n) {
		uint32_t nn = *n ? *n : 64;
		while (nn <= idx)
			nn *= 2;
		if (nn > (1u << 20))
			return false;
		struct wl_object **na = realloc(*arr, sizeof(*na) * nn);
		if (!na)
			return false;
		memset(na + *n, 0, sizeof(*na) * (nn - *n));
		*arr = na;
		*n = nn;
	}
	(*arr)[idx] = o;
	return true;
}

static struct wl_object *obj_new(struct wl_client *c, uint32_t id,
	const struct wl_iface *iface, uint32_t version, const wl_handler *handlers,
	void *data, void (*destroy)(struct wl_object *))
{
	struct wl_object *o = calloc(1, sizeof(*o));
	if (!o)
		return NULL;
	o->id = id;
	o->iface = iface;
	o->version = version;
	o->handlers = handlers;
	o->data = data;
	o->client = c;
	o->destroy = destroy;
	wl_link_init(&o->link);
	return o;
}

struct wl_object *wl_object_create(struct wl_client *c, uint32_t id,
	const struct wl_iface *iface, uint32_t version, const wl_handler *handlers,
	void *data, void (*destroy)(struct wl_object *))
{
	if (id == 0 || id >= WLH_SERVER_ID_START) {
		wl_client_post_error(c, 1, WL_DISPLAY_ERROR_INVALID_OBJECT, "invalid new id %u", id);
		return NULL;
	}
	if (id < c->n_objs && c->objs[id]) {
		wl_client_post_error(c, 1, WL_DISPLAY_ERROR_INVALID_OBJECT, "id %u already in use", id);
		return NULL;
	}
	struct wl_object *o = obj_new(c, id, iface, version, handlers, data, destroy);
	if (!o || !slot_put(&c->objs, &c->n_objs, id, o)) {
		free(o);
		wl_client_post_no_memory(c);
		return NULL;
	}
	return o;
}

struct wl_object *wl_object_create_server(struct wl_client *c,
	const struct wl_iface *iface, uint32_t version, const wl_handler *handlers,
	void *data, void (*destroy)(struct wl_object *))
{
	uint32_t idx = 0;
	while (idx < c->n_sobjs && c->sobjs[idx])
		idx++;
	struct wl_object *o = obj_new(c, WLH_SERVER_ID_START + idx, iface, version, handlers, data, destroy);
	if (!o || !slot_put(&c->sobjs, &c->n_sobjs, idx, o)) {
		free(o);
		wl_client_post_no_memory(c);
		return NULL;
	}
	return o;
}

struct wl_object *wl_object_lookup(struct wl_client *c, uint32_t id)
{
	if (id >= WLH_SERVER_ID_START) {
		uint32_t idx = id - WLH_SERVER_ID_START;
		return idx < c->n_sobjs ? c->sobjs[idx] : NULL;
	}
	return id < c->n_objs ? c->objs[id] : NULL;
}

struct wl_object *wl_object_get(struct wl_object *caller, uint32_t id,
	const struct wl_iface *iface, bool nullable)
{
	if (id == 0) {
		if (!nullable)
			wl_post_error(caller, WL_DISPLAY_ERROR_INVALID_OBJECT, "null object");
		return NULL;
	}
	struct wl_object *o = wl_object_lookup(caller->client, id);
	if (!o || o->zombie) {
		wl_post_error(caller, WL_DISPLAY_ERROR_INVALID_OBJECT, "unknown object %u", id);
		return NULL;
	}
	if (iface && o->iface != iface) {
		wl_post_error(caller, WL_DISPLAY_ERROR_INVALID_OBJECT, "object %u is %s, expected %s",
			id, o->iface->name, iface->name);
		return NULL;
	}
	return o;
}

static void obj_release(struct wl_object *o, bool send_delete)
{
	struct wl_client *c = o->client;
	if (o->zombie)
		return;
	o->zombie = true;
	wl_link_remove(&o->link);
	if (o->destroy)
		o->destroy(o);
	if (o->id >= WLH_SERVER_ID_START) {
		uint32_t idx = o->id - WLH_SERVER_ID_START;
		if (idx < c->n_sobjs)
			c->sobjs[idx] = NULL;
	} else {
		if (o->id < c->n_objs)
			c->objs[o->id] = NULL;
		if (send_delete && !c->dead) {
			struct wl_object *display = wl_object_lookup(c, 1);
			if (display && display != o)
				wl_send(display, WL_DISPLAY_EV_DELETE_ID, o->id);
		}
	}
	free(o);
}

void wl_object_destroy(struct wl_object *obj) { obj_release(obj, true); }

/* ----------------------------------------------------------------- globals */

static void registry_announce(struct wlh_server *s, struct wl_global *g, bool remove);

struct wl_global *wl_global_add(struct wlh_server *s, const struct wl_iface *iface,
	uint32_t version, void *data, wl_bind_fn bind)
{
	struct wl_global *g = calloc(1, sizeof(*g));
	if (!g)
		return NULL;
	g->name = ++s->next_global_name;
	g->iface = iface;
	g->version = version;
	g->bind = bind;
	g->data = data;
	wl_link_insert(&s->globals, &g->link);
	registry_announce(s, g, false);
	return g;
}

void wl_global_remove(struct wlh_server *s, struct wl_global *g)
{
	if (!g || g->removed)
		return;
	g->removed = true;
	registry_announce(s, g, true);
	wl_link_remove(&g->link);
	/* leaked on purpose: clients may still bind the old name in flight; the
	 * bind path checks `removed`. Globals are few and rarely removed. */
}

/* ---------------------------------------------- wl_display / wl_registry */

struct registry {
	struct wl_object *obj;
	struct wl_link link; /* in server registries list */
};

static struct wl_link registries = { &registries, &registries };

static void registry_destroy(struct wl_object *o)
{
	struct registry *r = o->data;
	wl_link_remove(&r->link);
	free(r);
}

static void registry_announce(struct wlh_server *s, struct wl_global *g, bool remove)
{
	(void)s;
	struct wl_link *pos, *tmp;
	wl_for_each_safe(pos, tmp, &registries) {
		struct registry *r = wl_container_of(pos, struct registry, link);
		if (remove)
			wl_send(r->obj, WL_REGISTRY_EV_GLOBAL_REMOVE, g->name);
		else
			wl_send(r->obj, WL_REGISTRY_EV_GLOBAL, g->name, g->iface->name, g->version);
	}
}

static void registry_bind(struct wl_object *o, union wl_arg *a)
{
	struct wlh_server *s = o->client->srv;
	uint32_t name = a[0].u;
	const char *iface = a[1].s;
	uint32_t version = a[2].u;
	uint32_t id = a[3].n;
	struct wl_link *pos;
	for (pos = s->globals.next; pos != &s->globals; pos = pos->next) {
		struct wl_global *g = wl_container_of(pos, struct wl_global, link);
		if (g->name != name)
			continue;
		if (!iface || strcmp(iface, g->iface->name) != 0) {
			wl_post_error(o, WL_DISPLAY_ERROR_INVALID_OBJECT,
				"global %u is %s, not %s", name, g->iface->name, iface ? iface : "(null)");
			return;
		}
		if (version == 0 || version > g->version) {
			wl_post_error(o, WL_DISPLAY_ERROR_INVALID_OBJECT,
				"invalid version %u for %s (max %u)", version, iface, g->version);
			return;
		}
		g->bind(o->client, g->data, version, id);
		return;
	}
	/* removed or unknown global: create an inert object so the client's
	 * id space stays consistent, as libwayland does */
	wlh_log(WLH_WARN, "bind to unknown global %u (%s)", name, iface ? iface : "?");
	wl_client_post_error(o->client, o->id, WL_DISPLAY_ERROR_INVALID_OBJECT,
		"unknown global %u", name);
}

static const wl_handler registry_handlers[] = { registry_bind };

static void display_sync(struct wl_object *o, union wl_arg *a)
{
	struct wl_object *cb = wl_object_create(o->client, a[0].n, &wl_callback_iface, 1, NULL, NULL, NULL);
	if (!cb)
		return;
	wl_send(cb, WL_CALLBACK_EV_DONE, wlh_next_serial(o->client->srv));
	wl_object_destroy(cb);
}

static void display_get_registry(struct wl_object *o, union wl_arg *a)
{
	struct wlh_server *s = o->client->srv;
	struct registry *r = calloc(1, sizeof(*r));
	if (!r) {
		wl_client_post_no_memory(o->client);
		return;
	}
	r->obj = wl_object_create(o->client, a[0].n, &wl_registry_iface, 1,
		registry_handlers, r, registry_destroy);
	if (!r->obj) {
		free(r);
		return;
	}
	wl_link_insert(&registries, &r->link);
	struct wl_link *pos;
	for (pos = s->globals.next; pos != &s->globals; pos = pos->next) {
		struct wl_global *g = wl_container_of(pos, struct wl_global, link);
		wl_send(r->obj, WL_REGISTRY_EV_GLOBAL, g->name, g->iface->name, g->version);
	}
}

static const wl_handler display_handlers[] = { display_sync, display_get_registry };

/* ---------------------------------------------------------------- clients */

static void client_io(void *data, int fd, uint32_t events);

struct client_src {
	struct wl_client *c;
	struct wlh_fd_source *src;
};

struct wl_client *wlh_client_create(struct wlh_server *s, int fd)
{
	struct wl_client *c = calloc(1, sizeof(*c));
	if (!c) {
		close(fd);
		return NULL;
	}
	c->srv = s;
	c->fd = fd;
	c->index = ++s->next_client_index;
	struct ucred cred;
	socklen_t clen = sizeof(cred);
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) == 0)
		c->pid = cred.pid;
	int fl = fcntl(fd, F_GETFL);
	fcntl(fd, F_SETFL, fl | O_NONBLOCK);
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	wl_link_insert(&s->clients, &c->link);
	struct client_src *cs = calloc(1, sizeof(*cs));
	cs->c = c;
	c->user = NULL;
	cs->src = wlh_add_fd(s, fd, EPOLLIN, client_io, cs);
	if (!cs->src) {
		free(cs);
		wl_link_remove(&c->link);
		close(fd);
		free(c);
		return NULL;
	}
	/* stash the source in the object array's spare pointer: keep it simple */
	c->objs = NULL;
	if (!wl_object_create(c, 1, &wl_display_iface, 1, display_handlers, cs, NULL)) {
		client_destroy(c);
		return NULL;
	}
	wlh_log(WLH_INFO, "client %u connected (pid %d)", c->index, (int)c->pid);
	if (s->on_client_create)
		s->on_client_create(c);
	return c;
}

static struct client_src *client_source(struct wl_client *c)
{
	struct wl_object *d = wl_object_lookup(c, 1);
	return d ? d->data : NULL;
}

static void client_destroy(struct wl_client *c)
{
	struct wlh_server *s = c->srv;
	wlh_log(WLH_INFO, "client %u disconnected", c->index);
	struct client_src *cs = client_source(c);
	if (s->on_client_destroy)
		s->on_client_destroy(c);
	/* destroy objects newest first, so children go before their parents */
	for (uint32_t i = c->n_sobjs; i-- > 0;)
		if (c->sobjs[i])
			obj_release(c->sobjs[i], false);
	for (uint32_t i = c->n_objs; i-- > 2;)
		if (c->objs[i])
			obj_release(c->objs[i], false);
	if (c->n_objs > 1 && c->objs[1]) {
		c->objs[1]->data = NULL;
		obj_release(c->objs[1], false);
	}
	if (cs) {
		wlh_remove_fd(s, cs->src);
		free(cs);
	}
	for (int i = 0; i < c->n_in_fds; i++)
		close(c->in_fds[i]);
	for (int i = 0; i < c->n_out_fds; i++)
		close(c->out_fds[i]);
	close(c->fd);
	wl_link_remove(&c->link);
	free(c->objs);
	free(c->sobjs);
	free(c->out);
	free(c->out_fds);
	free(c);
}

static int take_fd(struct wl_client *c)
{
	if (c->n_in_fds == 0)
		return -1;
	int fd = c->in_fds[0];
	memmove(c->in_fds, c->in_fds + 1, sizeof(int) * (size_t)(c->n_in_fds - 1));
	c->n_in_fds--;
	return fd;
}

/* Parse and dispatch one complete message. Returns false on a fatal error. */
static bool dispatch_message(struct wl_client *c, const uint8_t *msg, uint32_t size)
{
	const uint32_t *w = (const uint32_t *)msg;
	uint32_t id = w[0];
	uint32_t opcode = w[1] & 0xffff;
	struct wl_object *o = wl_object_lookup(c, id);
	if (!o) {
		/* a request on an object we already destroyed: skip, as libwayland does */
		wlh_log(WLH_DEBUG, "client %u: request for unknown object %u", c->index, id);
		return true;
	}
	if (opcode >= (uint32_t)o->iface->n_requests) {
		wl_client_post_error(c, id, WL_DISPLAY_ERROR_INVALID_METHOD,
			"invalid opcode %u on %s", opcode, o->iface->name);
		return false;
	}
	const struct wl_msg_desc *m = &o->iface->requests[opcode];
	union wl_arg args[WLH_MAX_ARGS];
	int fds_taken[WLH_MAX_ARGS];
	int n_fds = 0;
	uint32_t pos = 8;
	int ai = 0;
	bool nullable = false;
	if (sig_count(m->signature) > WLH_MAX_ARGS)
		goto bad;
	for (const char *p = m->signature; *p; p++) {
		if (*p == '?') {
			nullable = true;
			continue;
		}
		if (*p != 'h' && pos + 4 > size)
			goto bad;
		switch (*p) {
		case 'i':
		case 'u':
		case 'f':
		case 'o':
		case 'n':
			args[ai].u = w[pos / 4];
			if ((*p == 'o') && !nullable && args[ai].o == 0)
				goto bad;
			pos += 4;
			break;
		case 's': {
			uint32_t len = w[pos / 4];
			pos += 4;
			if (len == 0) {
				if (!nullable)
					goto bad;
				args[ai].s = NULL;
				break;
			}
			if (pos + pad4(len) > size || msg[pos + len - 1] != '\0')
				goto bad;
			args[ai].s = (const char *)msg + pos;
			pos += pad4(len);
			break;
		}
		case 'a': {
			uint32_t len = w[pos / 4];
			pos += 4;
			if (pos + pad4(len) > size)
				goto bad;
			args[ai].a.size = len;
			args[ai].a.data = msg + pos;
			pos += pad4(len);
			break;
		}
		case 'h': {
			int fd = take_fd(c);
			if (fd < 0) {
				wl_client_post_error(c, id, WL_DISPLAY_ERROR_INVALID_METHOD,
					"%s.%s: missing fd", o->iface->name, m->name);
				goto fail;
			}
			args[ai].h = fd;
			fds_taken[n_fds++] = fd;
			break;
		}
		}
		nullable = false;
		ai++;
	}
	if (wlh_log_threshold <= WLH_DEBUG)
		wlh_log(WLH_DEBUG, "<- %s@%u.%s", o->iface->name, id, m->name);
	wl_handler h = o->handlers ? o->handlers[opcode] : NULL;
	if (h) {
		h(o, args);
	} else {
		/* unhandled: close fds; a destructor still destroys the object */
		for (int i = 0; i < n_fds; i++)
			close(fds_taken[i]);
		if (m->destructor)
			wl_object_destroy(o);
	}
	return !c->dead;
bad:
	wl_client_post_error(c, id, WL_DISPLAY_ERROR_INVALID_METHOD,
		"malformed %s.%s", o->iface->name, m->name);
fail:
	for (int i = 0; i < n_fds; i++)
		close(fds_taken[i]);
	return false;
}

static void client_read(struct wl_client *c)
{
	for (;;) {
		struct iovec iov = { .iov_base = c->in + c->in_len, .iov_len = sizeof(c->in) - c->in_len };
		char cbuf[CMSG_SPACE(sizeof(int) * WLH_MAX_FDS_IN)];
		struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
			.msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
		if (iov.iov_len == 0) {
			wl_client_post_error(c, 1, WL_DISPLAY_ERROR_IMPLEMENTATION, "message too large");
			return;
		}
		ssize_t n = recvmsg(c->fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno != EAGAIN)
				c->dead = true;
			return;
		}
		for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
			if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS)
				continue;
			int cnt = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
			int *fds = (int *)CMSG_DATA(cm);
			for (int i = 0; i < cnt; i++) {
				if (c->n_in_fds < WLH_MAX_FDS_IN)
					c->in_fds[c->n_in_fds++] = fds[i];
				else
					close(fds[i]);
			}
		}
		if (n == 0) {
			c->dead = true;
			return;
		}
		c->in_len += (size_t)n;
		size_t off = 0;
		while (c->in_len - off >= 8) {
			const uint32_t *hw = (const uint32_t *)(c->in + off);
			uint32_t size = hw[1] >> 16;
			if (size < 8 || (size & 3)) {
				wl_client_post_error(c, 1, WL_DISPLAY_ERROR_INVALID_METHOD, "bad message size %u", size);
				return;
			}
			if (c->in_len - off < size)
				break;
			/* copy out: handlers may destroy the client's buffers? no, but
			 * keep the message stable while dispatching */
			uint8_t msgbuf[WLH_IN_BUF];
			memcpy(msgbuf, c->in + off, size);
			off += size;
			if (!dispatch_message(c, msgbuf, size))
				return;
		}
		memmove(c->in, c->in + off, c->in_len - off);
		c->in_len -= off;
	}
}

static void client_io(void *data, int fd, uint32_t events)
{
	(void)fd;
	struct client_src *cs = data;
	struct wl_client *c = cs->c;
	if (events & EPOLLIN)
		client_read(c);
	if ((events & (EPOLLHUP | EPOLLERR)) && !(events & EPOLLIN))
		c->dead = true;
	if (!c->dead && (events & EPOLLOUT))
		wl_client_flush(c);
}

static void listen_io(void *data, int fd, uint32_t events)
{
	(void)events;
	struct wlh_server *s = data;
	for (;;) {
		int cfd = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
		if (cfd < 0)
			return;
		wlh_client_create(s, cfd);
	}
}

static void wake_io(void *data, int fd, uint32_t events)
{
	(void)events;
	struct wlh_server *s = data;
	uint64_t v;
	ssize_t r = read(fd, &v, sizeof(v));
	(void)r;
	if (s->on_wake)
		s->on_wake(s);
}

void wlh_server_wake(struct wlh_server *s)
{
	uint64_t one = 1;
	ssize_t r = write(s->wake_fd, &one, sizeof(one));
	(void)r;
}

int wlh_server_init(struct wlh_server *s, const char *socket_path)
{
	memset(s, 0, sizeof(*s));
	s->listen_fd = s->wake_fd = s->lock_fd = s->epfd = -1;
	wl_link_init(&s->clients);
	wl_link_init(&s->globals);
	wl_link_init(&s->fd_sources);
	s->epfd = epoll_create1(EPOLL_CLOEXEC);
	if (s->epfd < 0)
		return -errno;
	s->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (s->wake_fd < 0)
		return -errno;
	wlh_add_fd(s, s->wake_fd, EPOLLIN, wake_io, s);
	s->running = true;
	if (!socket_path)
		return 0; /* client fds only (tests, WAYLAND_SOCKET) */

	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	if (strlen(socket_path) >= sizeof(addr.sun_path))
		return -ENAMETOOLONG;
	snprintf(s->socket_path, sizeof(s->socket_path), "%s", socket_path);
	snprintf(s->lock_path, sizeof(s->lock_path), "%s.lock", socket_path);
	s->lock_fd = open(s->lock_path, O_CREAT | O_CLOEXEC | O_RDWR, 0640);
	if (s->lock_fd < 0)
		return -errno;
	if (flock(s->lock_fd, LOCK_EX | LOCK_NB) < 0) {
		int e = errno;
		wlh_log(WLH_ERROR, "socket %s is locked by another server", socket_path);
		return -e;
	}
	unlink(socket_path);
	s->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (s->listen_fd < 0)
		return -errno;
	strcpy(addr.sun_path, socket_path);
	if (bind(s->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
		return -errno;
	chmod(socket_path, 0700);
	if (listen(s->listen_fd, 16) < 0)
		return -errno;
	wlh_add_fd(s, s->listen_fd, EPOLLIN, listen_io, s);
	wlh_log(WLH_INFO, "listening on %s", socket_path);
	return 0;
}

void wlh_server_flush_clients(struct wlh_server *s)
{
	struct wl_link *pos, *tmp;
	wl_for_each_safe(pos, tmp, &s->clients) {
		struct wl_client *c = wl_container_of(pos, struct wl_client, link);
		if (!c->dead)
			wl_client_flush(c);
		struct client_src *cs = client_source(c);
		if (c->dead) {
			client_destroy(c);
			continue;
		}
		if (cs)
			wlh_update_fd(s, cs->src, EPOLLIN | (c->want_write ? EPOLLOUT : 0));
	}
}

bool wlh_server_dispatch(struct wlh_server *s, int timeout_ms)
{
	struct epoll_event evs[32];
	int n = epoll_wait(s->epfd, evs, 32, timeout_ms);
	if (n < 0 && errno != EINTR) {
		wlh_log(WLH_ERROR, "epoll_wait: %s", strerror(errno));
		return false;
	}
	for (int i = 0; i < n; i++) {
		struct wlh_fd_source *src = evs[i].data.ptr;
		if (src->removed)
			continue;
		src->cb(src->data, src->fd, evs[i].events);
	}
	wlh_server_flush_clients(s);
	struct wl_link *pos, *tmp;
	wl_for_each_safe(pos, tmp, &dead_sources) {
		struct wlh_fd_source *src = wl_container_of(pos, struct wlh_fd_source, link);
		wl_link_remove(&src->link);
		free(src);
	}
	return s->running;
}

void wlh_server_finish(struct wlh_server *s)
{
	struct wl_link *pos, *tmp;
	wl_for_each_safe(pos, tmp, &s->clients) {
		struct wl_client *c = wl_container_of(pos, struct wl_client, link);
		client_destroy(c);
	}
	wl_for_each_safe(pos, tmp, &s->fd_sources) {
		struct wlh_fd_source *src = wl_container_of(pos, struct wlh_fd_source, link);
		wl_link_remove(&src->link);
		free(src);
	}
	wl_for_each_safe(pos, tmp, &dead_sources) {
		struct wlh_fd_source *src = wl_container_of(pos, struct wlh_fd_source, link);
		wl_link_remove(&src->link);
		free(src);
	}
	wl_for_each_safe(pos, tmp, &s->globals) {
		struct wl_global *g = wl_container_of(pos, struct wl_global, link);
		wl_link_remove(&g->link);
		free(g);
	}
	if (s->listen_fd >= 0) {
		close(s->listen_fd);
		unlink(s->socket_path);
	}
	if (s->lock_fd >= 0) {
		close(s->lock_fd);
		unlink(s->lock_path);
	}
	if (s->wake_fd >= 0)
		close(s->wake_fd);
	if (s->epfd >= 0)
		close(s->epfd);
	s->listen_fd = s->lock_fd = s->wake_fd = s->epfd = -1;
}
