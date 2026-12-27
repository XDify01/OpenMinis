/*
 * wlhost-headless: run the OpenMinis host Wayland server on a Linux desktop
 * without a screen, for tests. Frames go to memory; on exit (SIGINT/SIGTERM,
 * --exit-after) the last frame is written as a PPM.
 *
 *   wlhost-headless --socket /tmp/wl-test --size 1280x720 --dump out.ppm
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../comp.h"
#include "../platform_headless.h"

static struct wlh_comp comp;
static struct wlh_headless hl;
static volatile int stop_flag;

static void on_signal(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static void *vsync_thread(void *arg)
{
	int ms = *(int *)arg;
	int elapsed = 0;
	while (!stop_flag) {
		struct timespec ts = { 0, 16666667 };
		nanosleep(&ts, NULL);
		struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_VSYNC);
		c->slot = 0;
		wlh_comp_post(&comp, c);
		elapsed += 17;
		if (ms > 0 && elapsed >= ms)
			stop_flag = 1;
	}
	wlh_comp_post(&comp, wlh_cmd_new(WLH_CMD_STOP));
	return NULL;
}

/* Commands on stdin, one per line, for scripted input tests:
 *   motion X Y | rel DX DY | button CODE 0/1 | axis AXIS VALUE DISCRETE120 | frame
 *   key EVDEV 0/1 | touch ACTION ID X Y | type TEXT (evdev keys for a-z, space)
 *   commit TEXT | clip TEXT | resize W H | scale SCALE120 | hide | show | stats | dump PATH
 *   buffers DIR (host buffer list and pictures) */
static const char *dump_path;
static void *stdin_thread(void *arg)
{
	(void)arg;
	char line[1024];
	while (!stop_flag && fgets(line, sizeof(line), stdin)) {
		line[strcspn(line, "\n")] = 0;
		struct wlh_cmd *c = NULL;
		double x, y, v;
		int a, b, d;
		char text[900];
		if (sscanf(line, "motion %lf %lf", &x, &y) == 2) {
			c = wlh_cmd_new(WLH_CMD_POINTER_MOTION);
			c->d[0] = x;
			c->d[1] = y;
			wlh_comp_post(&comp, c);
			c = wlh_cmd_new(WLH_CMD_POINTER_FRAME);
		} else if (sscanf(line, "rel %lf %lf", &x, &y) == 2) {
			c = wlh_cmd_new(WLH_CMD_POINTER_RELATIVE);
			c->d[0] = c->d[2] = x;
			c->d[1] = c->d[3] = y;
			wlh_comp_post(&comp, c);
			c = wlh_cmd_new(WLH_CMD_POINTER_FRAME);
		} else if (sscanf(line, "button %d %d", &a, &b) == 2) {
			c = wlh_cmd_new(WLH_CMD_POINTER_BUTTON);
			c->i[0] = a;
			c->i[1] = b;
			wlh_comp_post(&comp, c);
			c = wlh_cmd_new(WLH_CMD_POINTER_FRAME);
		} else if (sscanf(line, "axis %d %lf %d", &a, &v, &d) == 3) {
			c = wlh_cmd_new(WLH_CMD_POINTER_AXIS);
			c->i[0] = a;
			c->d[0] = v;
			c->i[1] = d;
			wlh_comp_post(&comp, c);
			c = wlh_cmd_new(WLH_CMD_POINTER_FRAME);
		} else if (sscanf(line, "key %d %d", &a, &b) == 2) {
			c = wlh_cmd_new(WLH_CMD_KEY);
			c->i[0] = a;
			c->i[1] = b;
		} else if (sscanf(line, "touch %d %d %lf %lf", &a, &b, &x, &y) == 4) {
			c = wlh_cmd_new(WLH_CMD_TOUCH);
			c->i[0] = a;
			c->i[1] = b;
			c->d[0] = x;
			c->d[1] = y;
			wlh_comp_post(&comp, c);
			c = wlh_cmd_new(WLH_CMD_TOUCH);
			c->i[0] = 3;
		} else if (sscanf(line, "type %899[^\n]", text) == 1) {
			static const char row[] = "qwertyuiop\0\0\0\0asdfghjkl\0\0\0\0\0zxcvbnm";
			for (char *p = text; *p; p++) {
				int code = 0;
				if (*p == ' ')
					code = 57;
				else
					for (int k = 0; k < (int)sizeof(row) - 1; k++)
						if (row[k] == *p && *p)
							code = (k < 10) ? 16 + k : (k < 23) ? 30 + (k - 14) : 44 + (k - 28);
				if (*p == '\\')
					code = 28; /* "\\" = Enter */
				if (!code)
					continue;
				for (int st = 1; st >= 0; st--) {
					struct wlh_cmd *k = wlh_cmd_new(WLH_CMD_KEY);
					k->i[0] = code;
					k->i[1] = st;
					wlh_comp_post(&comp, k);
				}
			}
		} else if (sscanf(line, "commit %899[^\n]", text) == 1) {
			c = wlh_cmd_new(WLH_CMD_IME_COMMIT);
			c->text = strdup(text);
		} else if (sscanf(line, "clip %899[^\n]", text) == 1) {
			c = wlh_cmd_new(WLH_CMD_HOST_CLIPBOARD);
			c->text = strdup(text);
		} else if (sscanf(line, "resize %d %d", &a, &b) == 2) {
			c = wlh_cmd_new(WLH_CMD_WINDOW);
			c->i[0] = 1;
			c->i[1] = a;
			c->i[2] = b;
		} else if (sscanf(line, "scale %d", &a) == 1) {
			c = wlh_cmd_new(WLH_CMD_OUTPUT_INFO);
			c->i[0] = 60000;
			c->i[3] = a;
			c->i[4] = 120;
		} else if (!strcmp(line, "hide") || !strcmp(line, "show")) {
			c = wlh_cmd_new(WLH_CMD_VISIBLE);
			c->i[0] = line[0] == 's';
		} else if (!strcmp(line, "stats")) {
			char st[1024];
			wlh_comp_stats_text(&comp, st, sizeof(st));
			fprintf(stderr, "[headless] %s", st);
			c = wlh_cmd_new(WLH_CMD_DUMP_STATS);
		} else if (sscanf(line, "buffers %899s", text) == 1) {
			c = wlh_cmd_new(WLH_CMD_DUMP_BUFFERS);
			c->text = strdup(text);
		} else if (sscanf(line, "dump %899s", text) == 1) {
			wlh_headless_write_ppm(&hl, 0, text);
			fprintf(stderr, "[headless] wrote %s\n", text);
		} else if (!strcmp(line, "quit")) {
			stop_flag = 1;
		}
		if (c) {
			c->slot = 0;
			wlh_comp_post(&comp, c);
		}
	}
	return NULL;
}

int main(int argc, char **argv)
{
	struct wlh_config cfg = { 0 };
	const char *dump = NULL;
	int w = 1280, h = 720, exit_ms = 0;
	cfg.dmabuf = true;
	cfg.zero_copy = true;
	cfg.dmabuf_copy_fallback = true;
	cfg.log_level = WLH_INFO;
	snprintf(cfg.socket_path, sizeof(cfg.socket_path), "/tmp/wlhost-test");
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--socket") && i + 1 < argc)
			snprintf(cfg.socket_path, sizeof(cfg.socket_path), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--size") && i + 1 < argc)
			sscanf(argv[++i], "%dx%d", &w, &h);
		else if (!strcmp(argv[i], "--dump") && i + 1 < argc)
			dump = argv[++i];
		else if (!strcmp(argv[i], "--exit-after") && i + 1 < argc)
			exit_ms = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--keymap") && i + 1 < argc)
			snprintf(cfg.keymap_path, sizeof(cfg.keymap_path), "%s", argv[++i]);
		else if (!strcmp(argv[i], "--no-dmabuf"))
			cfg.dmabuf = cfg.zero_copy = false;
		else if (!strcmp(argv[i], "--debug"))
			cfg.log_level = WLH_DEBUG;
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);
	wlh_headless_init(&hl, &comp);
	if (wlh_comp_init(&comp, &cfg, &hl.platform) < 0)
		return 1;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_WINDOW);
	c->slot = 0;
	c->i[0] = 1;
	c->i[1] = w;
	c->i[2] = h;
	wlh_comp_post(&comp, c);
	pthread_t t;
	pthread_create(&t, NULL, vsync_thread, &exit_ms);
	pthread_t ti;
	pthread_create(&ti, NULL, stdin_thread, NULL);
	pthread_detach(ti);
	(void)dump_path;
	printf("READY %s\n", cfg.socket_path);
	fflush(stdout);
	wlh_comp_run(&comp);
	pthread_join(t, NULL);
	fprintf(stderr, "[headless] frames=%llu zero_copy=%llu copied_px=%llu presented=%llu\n",
		(unsigned long long)hl.frames[0].count, (unsigned long long)hl.frames[0].zero_copy,
		(unsigned long long)hl.frames[0].copied_pixels, (unsigned long long)comp.slots[0].frames_presented);
	if (dump && wlh_headless_write_ppm(&hl, 0, dump) == 0)
		fprintf(stderr, "[headless] wrote %s\n", dump);
	wlh_comp_finish(&comp);
	return 0;
}
