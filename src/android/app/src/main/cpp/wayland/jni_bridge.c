/*
 * JNI bridge of the OpenMinis host Wayland server:
 * com.openminis.app.display.WaylandHost.
 *
 * The server runs on its own thread. Every native* call only queues a
 * command, so it is safe from the UI thread. Callbacks go to the Java
 * WaylandHost object from the server thread (attached to the JVM).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "comp.h"
#include "platform_android.h"

static JavaVM *g_vm;

struct host {
	struct wlh_comp comp;
	struct wlh_android android;
	pthread_t thread;
	jobject listener; /* global ref to the WaylandHost */
	jmethodID m_toplevel, m_text_input, m_clipboard, m_pointer_lock, m_clients, m_first_frame, m_stopped;
	bool started;
};

static JNIEnv *server_env(void)
{
	JNIEnv *env = NULL;
	if ((*g_vm)->GetEnv(g_vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK)
		return env;
	if ((*g_vm)->AttachCurrentThread(g_vm, &env, NULL) != JNI_OK)
		return NULL;
	return env;
}

static void clear_exc(JNIEnv *env)
{
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionDescribe(env);
		(*env)->ExceptionClear(env);
	}
}

static jstring jstr(JNIEnv *env, const char *s)
{
	/* NewStringUTF wants modified UTF-8; guest text may hold 4-byte UTF-8,
	 * so build the string from bytes with new String(bytes, UTF_8) */
	if (!s)
		s = "";
	size_t len = strlen(s);
	jbyteArray arr = (*env)->NewByteArray(env, (jsize)len);
	if (!arr)
		return NULL;
	(*env)->SetByteArrayRegion(env, arr, 0, (jsize)len, (const jbyte *)s);
	jclass cls = (*env)->FindClass(env, "java/lang/String");
	jmethodID ctor = (*env)->GetMethodID(env, cls, "<init>", "([BLjava/lang/String;)V");
	jstring cs = (*env)->NewStringUTF(env, "UTF-8");
	jstring out = (jstring)(*env)->NewObject(env, cls, ctor, arr, cs);
	(*env)->DeleteLocalRef(env, arr);
	(*env)->DeleteLocalRef(env, cs);
	(*env)->DeleteLocalRef(env, cls);
	clear_exc(env);
	return out;
}

/* ------------------------------------------------------------ callbacks */

static void cb_toplevel(void *user, int slot, const char *title, const char *app_id, bool mapped)
{
	struct host *h = user;
	JNIEnv *env = server_env();
	if (!env)
		return;
	jstring t = jstr(env, title), a = jstr(env, app_id);
	(*env)->CallVoidMethod(env, h->listener, h->m_toplevel, slot, t, a, (jboolean)mapped);
	clear_exc(env);
	(*env)->DeleteLocalRef(env, t);
	(*env)->DeleteLocalRef(env, a);
}

static void cb_text_input(void *user, bool en, uint32_t purpose, uint32_t hint)
{
	struct host *h = user;
	JNIEnv *env = server_env();
	if (!env)
		return;
	(*env)->CallVoidMethod(env, h->listener, h->m_text_input, (jboolean)en, (jint)purpose, (jint)hint);
	clear_exc(env);
}

static void cb_clipboard(void *user, const char *mime, const char *data, size_t len)
{
	(void)mime;
	struct host *h = user;
	JNIEnv *env = server_env();
	if (!env)
		return;
	char *copy = strndup(data, len);
	if (!copy)
		return;
	jstring s = jstr(env, copy);
	free(copy);
	(*env)->CallVoidMethod(env, h->listener, h->m_clipboard, s);
	clear_exc(env);
	(*env)->DeleteLocalRef(env, s);
}

static void cb_pointer_lock(void *user, bool locked)
{
	struct host *h = user;
	JNIEnv *env = server_env();
	if (!env)
		return;
	(*env)->CallVoidMethod(env, h->listener, h->m_pointer_lock, (jboolean)locked);
	clear_exc(env);
}

static void cb_clients(void *user, int n)
{
	struct host *h = user;
	JNIEnv *env = server_env();
	if (!env)
		return;
	(*env)->CallVoidMethod(env, h->listener, h->m_clients, (jint)n);
	clear_exc(env);
}

static void cb_first_frame(void *user, int slot)
{
	struct host *h = user;
	JNIEnv *env = server_env();
	if (!env)
		return;
	(*env)->CallVoidMethod(env, h->listener, h->m_first_frame, (jint)slot);
	clear_exc(env);
}

static void *server_main(void *arg)
{
	struct host *h = arg;
	pthread_setname_np(pthread_self(), "minis-wayland");
	wlh_comp_run(&h->comp);
	JNIEnv *env = server_env();
	if (env) {
		(*env)->CallVoidMethod(env, h->listener, h->m_stopped);
		clear_exc(env);
	}
	(*g_vm)->DetachCurrentThread(g_vm);
	return NULL;
}

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved)
{
	(void)reserved;
	g_vm = vm;
	return JNI_VERSION_1_6;
}

/* ------------------------------------------------------------- natives */

#define HOST(ptr) ((struct host *)(intptr_t)(ptr))
#define FN(name) Java_com_openminis_app_display_WaylandHost_##name

enum {
	FLAG_DMABUF = 1,
	FLAG_ZERO_COPY = 2,
	FLAG_DMABUF_COPY_FALLBACK = 4,
	FLAG_CPU_SWIZZLE = 8,
	FLAG_LINEAR_ONLY = 16,
};

JNIEXPORT jlong JNICALL FN(nativeCreate)(JNIEnv *env, jobject self, jstring socket, jstring keymap, jint flags,
	jint log_level)
{
	struct host *h = calloc(1, sizeof(*h));
	if (!h)
		return 0;
	struct wlh_config cfg = { 0 };
	const char *s = (*env)->GetStringUTFChars(env, socket, NULL);
	snprintf(cfg.socket_path, sizeof(cfg.socket_path), "%s", s);
	(*env)->ReleaseStringUTFChars(env, socket, s);
	if (keymap) {
		const char *k = (*env)->GetStringUTFChars(env, keymap, NULL);
		snprintf(cfg.keymap_path, sizeof(cfg.keymap_path), "%s", k);
		(*env)->ReleaseStringUTFChars(env, keymap, k);
	}
	cfg.dmabuf = (flags & FLAG_DMABUF) != 0;
	cfg.zero_copy = (flags & FLAG_ZERO_COPY) != 0 && wlh_android_has_surface_control();
	cfg.dmabuf_copy_fallback = (flags & FLAG_DMABUF_COPY_FALLBACK) != 0;
	cfg.cpu_swizzle = (flags & FLAG_CPU_SWIZZLE) != 0;
	cfg.linear_only = (flags & FLAG_LINEAR_ONLY) != 0;
	cfg.log_level = log_level;

	jclass cls = (*env)->GetObjectClass(env, self);
	h->m_toplevel = (*env)->GetMethodID(env, cls, "onToplevel", "(ILjava/lang/String;Ljava/lang/String;Z)V");
	h->m_text_input = (*env)->GetMethodID(env, cls, "onTextInput", "(ZII)V");
	h->m_clipboard = (*env)->GetMethodID(env, cls, "onGuestClipboard", "(Ljava/lang/String;)V");
	h->m_pointer_lock = (*env)->GetMethodID(env, cls, "onPointerLockRequest", "(Z)V");
	h->m_clients = (*env)->GetMethodID(env, cls, "onClientsChanged", "(I)V");
	h->m_first_frame = (*env)->GetMethodID(env, cls, "onFirstFrame", "(I)V");
	h->m_stopped = (*env)->GetMethodID(env, cls, "onStopped", "()V");
	(*env)->DeleteLocalRef(env, cls);
	if (!h->m_toplevel || !h->m_text_input || !h->m_clipboard || !h->m_pointer_lock || !h->m_clients ||
	    !h->m_first_frame || !h->m_stopped) {
		clear_exc(env);
		free(h);
		return 0;
	}
	h->listener = (*env)->NewGlobalRef(env, self);

	wlh_android_init(&h->android, &h->comp);
	h->android.cpu_swizzle = cfg.cpu_swizzle;
	h->android.linear_only = cfg.linear_only;
	h->android.cb = (struct wlh_android_callbacks){
		.user = h,
		.toplevel = cb_toplevel,
		.text_input = cb_text_input,
		.clipboard = cb_clipboard,
		.pointer_lock = cb_pointer_lock,
		.clients = cb_clients,
		.first_frame = cb_first_frame,
	};
	if (wlh_comp_init(&h->comp, &cfg, &h->android.platform) < 0) {
		(*env)->DeleteGlobalRef(env, h->listener);
		free(h);
		return 0;
	}
	if (pthread_create(&h->thread, NULL, server_main, h) != 0) {
		wlh_comp_finish(&h->comp);
		(*env)->DeleteGlobalRef(env, h->listener);
		free(h);
		return 0;
	}
	h->started = true;
	return (jlong)(intptr_t)h;
}

JNIEXPORT void JNICALL FN(nativeDestroy)(JNIEnv *env, jobject self, jlong ptr)
{
	(void)self;
	struct host *h = HOST(ptr);
	if (!h)
		return;
	if (h->started) {
		wlh_comp_post(&h->comp, wlh_cmd_new(WLH_CMD_STOP));
		pthread_join(h->thread, NULL);
	}
	wlh_comp_finish(&h->comp);
	wlh_android_finish(&h->android);
	(*env)->DeleteGlobalRef(env, h->listener);
	free(h);
}

static void post(jlong ptr, struct wlh_cmd *c)
{
	struct host *h = HOST(ptr);
	if (!h || !c) {
		free(c);
		return;
	}
	wlh_comp_post(&h->comp, c);
}

JNIEXPORT void JNICALL FN(nativeSetWindow)(JNIEnv *env, jobject self, jlong ptr, jint slot, jobject surface,
	jint w, jint h)
{
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_WINDOW);
	if (!c)
		return;
	c->slot = slot;
	c->ptr = surface ? ANativeWindow_fromSurface(env, surface) : NULL; /* reference moves to the platform */
	c->i[0] = c->ptr != NULL;
	c->i[1] = w;
	c->i[2] = h;
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativeSetOutputInfo)(JNIEnv *env, jobject self, jlong ptr, jint slot, jint refresh_mhz,
	jint phys_w_mm, jint phys_h_mm, jint scale_120, jint render_divisor_120, jstring desc)
{
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_OUTPUT_INFO);
	if (!c)
		return;
	c->slot = slot;
	c->i[0] = refresh_mhz;
	c->i[1] = phys_w_mm;
	c->i[2] = phys_h_mm;
	c->i[3] = scale_120;
	c->i[4] = render_divisor_120;
	if (desc) {
		const char *d = (*env)->GetStringUTFChars(env, desc, NULL);
		c->text = strdup(d);
		(*env)->ReleaseStringUTFChars(env, desc, d);
	}
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativeSetVisible)(JNIEnv *env, jobject self, jlong ptr, jint slot, jboolean visible)
{
	(void)env;
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_VISIBLE);
	if (!c)
		return;
	c->slot = slot;
	c->i[0] = visible;
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativeSetSlotExists)(JNIEnv *env, jobject self, jlong ptr, jint slot, jboolean exists)
{
	(void)env;
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_SET_SLOT_EXISTS);
	if (!c)
		return;
	c->slot = slot;
	c->i[0] = exists;
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativeVsync)(JNIEnv *env, jobject self, jlong ptr, jint slot, jlong frame_time_ns)
{
	(void)env;
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_VSYNC);
	if (!c)
		return;
	c->slot = slot;
	if (frame_time_ns > 0)
		c->t_ns = (uint64_t)frame_time_ns; /* Choreographer uses CLOCK_MONOTONIC */
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativeTouch)(JNIEnv *env, jobject self, jlong ptr, jint action, jint id, jfloat x, jfloat y)
{
	(void)env;
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_TOUCH);
	if (!c)
		return;
	c->i[0] = action;
	c->i[1] = id;
	c->d[0] = x;
	c->d[1] = y;
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativePointerMotion)(JNIEnv *env, jobject self, jlong ptr, jfloat x, jfloat y)
{
	(void)env;
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_POINTER_MOTION);
	if (!c)
		return;
	c->d[0] = x;
	c->d[1] = y;
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativePointerRelative)(JNIEnv *env, jobject self, jlong ptr, jfloat dx, jfloat dy,
	jfloat udx, jfloat udy)
{
	(void)env;
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_POINTER_RELATIVE);
	if (!c)
		return;
	c->d[0] = dx;
	c->d[1] = dy;
	c->d[2] = udx;
	c->d[3] = udy;
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativePointerButton)(JNIEnv *env, jobject self, jlong ptr, jint button, jboolean pressed)
{
	(void)env;
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_POINTER_BUTTON);
	if (!c)
		return;
	c->i[0] = button;
	c->i[1] = pressed;
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativePointerAxis)(JNIEnv *env, jobject self, jlong ptr, jint axis, jfloat value,
	jint discrete120)
{
	(void)env;
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_POINTER_AXIS);
	if (!c)
		return;
	c->i[0] = axis;
	c->d[0] = value;
	c->i[1] = discrete120;
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativePointerFrame)(JNIEnv *env, jobject self, jlong ptr)
{
	(void)env;
	(void)self;
	post(ptr, wlh_cmd_new(WLH_CMD_POINTER_FRAME));
}

JNIEXPORT void JNICALL FN(nativePointerLeave)(JNIEnv *env, jobject self, jlong ptr)
{
	(void)env;
	(void)self;
	post(ptr, wlh_cmd_new(WLH_CMD_POINTER_LEAVE));
}

JNIEXPORT void JNICALL FN(nativePointerLockActive)(JNIEnv *env, jobject self, jlong ptr, jboolean active)
{
	(void)env;
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_POINTER_LOCK_ACTIVE);
	if (!c)
		return;
	c->i[0] = active;
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativeKey)(JNIEnv *env, jobject self, jlong ptr, jint evdev, jboolean pressed)
{
	(void)env;
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_KEY);
	if (!c)
		return;
	c->i[0] = evdev;
	c->i[1] = pressed;
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativeKeyboardFocus)(JNIEnv *env, jobject self, jlong ptr, jint slot, jboolean focused)
{
	(void)env;
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_KEYBOARD_FOCUS);
	if (!c)
		return;
	c->slot = slot;
	c->i[0] = focused;
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativeTablet)(JNIEnv *env, jobject self, jlong ptr, jint tool, jint action, jfloat x,
	jfloat y, jfloat pressure, jfloat tilt_x, jfloat tilt_y, jint buttons)
{
	(void)env;
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_TABLET_TOOL);
	if (!c)
		return;
	c->i[0] = tool;
	c->i[1] = action;
	c->i[2] = buttons;
	c->d[0] = x;
	c->d[1] = y;
	c->d[2] = pressure;
	c->d[3] = tilt_x;
	c->d[4] = tilt_y;
	post(ptr, c);
}

static void post_text(JNIEnv *env, jlong ptr, enum wlh_cmd_type type, jstring text, int a, int b)
{
	struct wlh_cmd *c = wlh_cmd_new(type);
	if (!c)
		return;
	if (text) {
		/* GetStringUTFChars gives modified UTF-8 (surrogates as 3 bytes
		 * each); go through getBytes("UTF-8") for real UTF-8 */
		jclass cls = (*env)->FindClass(env, "java/lang/String");
		jmethodID getBytes = (*env)->GetMethodID(env, cls, "getBytes", "(Ljava/lang/String;)[B");
		jstring cs = (*env)->NewStringUTF(env, "UTF-8");
		jbyteArray arr = (jbyteArray)(*env)->CallObjectMethod(env, text, getBytes, cs);
		clear_exc(env);
		if (arr) {
			jsize len = (*env)->GetArrayLength(env, arr);
			c->text = malloc((size_t)len + 1);
			if (c->text) {
				(*env)->GetByteArrayRegion(env, arr, 0, len, (jbyte *)c->text);
				c->text[len] = '\0';
			}
			(*env)->DeleteLocalRef(env, arr);
		}
		(*env)->DeleteLocalRef(env, cs);
		(*env)->DeleteLocalRef(env, cls);
	}
	c->i[0] = a;
	c->i[1] = b;
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativeImeCommit)(JNIEnv *env, jobject self, jlong ptr, jstring text)
{
	(void)self;
	post_text(env, ptr, WLH_CMD_IME_COMMIT, text, 0, 0);
}

JNIEXPORT void JNICALL FN(nativeImePreedit)(JNIEnv *env, jobject self, jlong ptr, jstring text, jint begin, jint end)
{
	(void)self;
	post_text(env, ptr, WLH_CMD_IME_PREEDIT, text, begin, end);
}

JNIEXPORT void JNICALL FN(nativeImeDelete)(JNIEnv *env, jobject self, jlong ptr, jint before, jint after)
{
	(void)self;
	post_text(env, ptr, WLH_CMD_IME_DELETE, NULL, before, after);
}

JNIEXPORT void JNICALL FN(nativeSetHostClipboard)(JNIEnv *env, jobject self, jlong ptr, jstring text)
{
	(void)self;
	post_text(env, ptr, WLH_CMD_HOST_CLIPBOARD, text, 0, 0);
}

JNIEXPORT void JNICALL FN(nativeReloadKeymap)(JNIEnv *env, jobject self, jlong ptr)
{
	(void)env;
	(void)self;
	post(ptr, wlh_cmd_new(WLH_CMD_KEYMAP_RELOAD));
}

JNIEXPORT void JNICALL FN(nativeDumpBuffers)(JNIEnv *env, jobject self, jlong ptr, jstring dir)
{
	(void)self;
	struct wlh_cmd *c = wlh_cmd_new(WLH_CMD_DUMP_BUFFERS);
	if (!c)
		return;
	const char *d = (*env)->GetStringUTFChars(env, dir, NULL);
	c->text = d ? strdup(d) : NULL;
	if (d)
		(*env)->ReleaseStringUTFChars(env, dir, d);
	post(ptr, c);
}

JNIEXPORT void JNICALL FN(nativeDumpStats)(JNIEnv *env, jobject self, jlong ptr)
{
	(void)env;
	(void)self;
	post(ptr, wlh_cmd_new(WLH_CMD_DUMP_STATS));
}

JNIEXPORT jstring JNICALL FN(nativeStatsText)(JNIEnv *env, jobject self, jlong ptr)
{
	(void)self;
	/* Counters only: read without the server thread's lock, a frame off at worst. */
	char buf[1024];
	wlh_comp_stats_text(&HOST(ptr)->comp, buf, sizeof(buf));
	return jstr(env, buf);
}

/* Spike S6: allocate a few hardware buffers and report how gralloc lays
 * them out. Static; no server needed. */
JNIEXPORT jstring JNICALL Java_com_openminis_app_display_WaylandHost_nativeHostChecks(JNIEnv *env, jclass cls)
{
	(void)cls;
	char *out = NULL;
	size_t len = 0;
	FILE *f = open_memstream(&out, &len);
	if (!f)
		return NULL;
	fprintf(f, "surface_control=%s\n", wlh_android_has_surface_control() ? "yes" : "no");
	struct {
		const char *name;
		uint32_t fmt;
	} fmts[] = {
		{ "R8G8B8A8", AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM },
		{ "R8G8B8X8", AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM },
		{ "B8G8R8A8(5)", 5 },
	};
	uint64_t base = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
		AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
	for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
		for (int linear = 0; linear < 2; linear++) {
			AHardwareBuffer_Desc d = { .width = 1080, .height = 2400, .layers = 1, .format = fmts[i].fmt,
				.usage = base | (linear ? AHARDWAREBUFFER_USAGE_CPU_READ_RARELY : 0) };
			AHardwareBuffer *b = NULL;
			int r = AHardwareBuffer_allocate(&d, &b);
			fprintf(f, "\n[%s %s] allocate=%d", fmts[i].name, linear ? "cpu-read(linear)" : "gpu-only", r);
			if (r != 0 || !b)
				continue;
			AHardwareBuffer_Desc got;
			AHardwareBuffer_describe(b, &got);
			struct wlh_ahb_layout lay;
			int dr = wlh_android_describe_ahb(b, &lay);
			fprintf(f, " stride=%u describe_handle=%d magic=0x%08x hdr_stride=%d fds=%d ints=%d ubwc=%s\n", got.stride,
				dr, lay.magic, lay.stride_px, lay.n_fds, lay.num_ints, lay.ubwc ? "yes" : "no");
			for (int k = 0; k < lay.n_fds; k++) {
				struct stat st;
				char link[256] = "", path[64];
				snprintf(path, sizeof(path), "/proc/self/fd/%d", lay.fds[k]);
				ssize_t n = readlink(path, link, sizeof(link) - 1);
				if (n > 0)
					link[n] = 0;
				fstat(lay.fds[k], &st);
				fprintf(f, "  fd[%d] -> %s size=%lld ino=%llu\n", k, link, (long long)st.st_size,
					(unsigned long long)st.st_ino);
				close(lay.fds[k]);
			}
			fprintf(f, "  ints:");
			for (int k = 0; k < lay.n_ints_copied && k < 24; k++)
				fprintf(f, " %d", lay.ints[k]);
			fprintf(f, "\n");
			AHardwareBuffer_release(b);
		}
	}
	fclose(f);
	jstring s = jstr(env, out);
	free(out);
	return s;
}
