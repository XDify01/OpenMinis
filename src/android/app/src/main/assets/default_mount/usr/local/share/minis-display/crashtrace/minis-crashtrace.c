/*
 * libminis-crashtrace.so: say where a program crashed, for the desktop's
 * checks (`minis-display vkcheck`). Loaded with LD_PRELOAD, it catches
 * SIGBUS, SIGSEGV, SIGILL, SIGFPE and SIGABRT and prints, before the default
 * action runs:
 *
 *   - the signal, its si_code and the faulting address,
 *   - the line of /proc/self/maps that holds that address (which file or
 *     device the memory came from: a dma-buf, /dev/kgsl-3d0, a shared
 *     memory file, ...),
 *   - a backtrace (function names where the libraries export them).
 *
 * Output goes to stderr and, if MINIS_CRASHTRACE_LOG names a file, is
 * appended there too. Everything in the handler is async-signal-safe apart
 * from backtrace(), which is called once at load so it does not allocate
 * later.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int log_fd = -1;
static char altstack[64 * 1024];

static void out(const char *s, size_t n)
{
	if (n == 0)
		n = strlen(s);
	ssize_t r = write(2, s, n);
	if (log_fd >= 0)
		r = write(log_fd, s, n);
	(void)r;
}

static char *fmt_hex(char *p, uintptr_t v)
{
	char tmp[2 * sizeof(v) + 1];
	int i = 0;
	do {
		tmp[i++] = "0123456789abcdef"[v & 15];
		v >>= 4;
	} while (v && i < (int)sizeof(tmp));
	*p++ = '0';
	*p++ = 'x';
	while (i > 0)
		*p++ = tmp[--i];
	return p;
}

static char *fmt_int(char *p, long v)
{
	char tmp[24];
	int i = 0;
	if (v < 0) {
		*p++ = '-';
		v = -v;
	}
	do {
		tmp[i++] = (char)('0' + v % 10);
		v /= 10;
	} while (v && i < (int)sizeof(tmp));
	while (i > 0)
		*p++ = tmp[--i];
	return p;
}

static uintptr_t parse_hex(const char **s)
{
	uintptr_t v = 0;
	for (;;) {
		char c = **s;
		int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
		if (d < 0)
			return v;
		v = v * 16 + (uintptr_t)d;
		(*s)++;
	}
}

/* Print the /proc/self/maps line that contains addr, if any. */
static void print_mapping(uintptr_t addr)
{
	int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		out("crashtrace: cannot read /proc/self/maps\n", 0);
		return;
	}
	char buf[4096], line[512];
	size_t len = 0;
	bool found = false;
	ssize_t n;
	while (!found && (n = read(fd, buf, sizeof(buf))) > 0) {
		for (ssize_t i = 0; i < n && !found; i++) {
			if (buf[i] != '\n') {
				if (len < sizeof(line) - 1)
					line[len++] = buf[i];
				continue;
			}
			line[len] = 0;
			const char *p = line;
			uintptr_t lo = parse_hex(&p);
			if (*p == '-') {
				p++;
				uintptr_t hi = parse_hex(&p);
				if (addr >= lo && addr < hi) {
					out("crashtrace: the address is in: ", 0);
					out(line, len);
					out("\n", 1);
					found = true;
				}
			}
			len = 0;
		}
	}
	close(fd);
	if (!found)
		out("crashtrace: the address is in no mapping\n", 0);
}

static const char *code_name(int sig, int code)
{
	if (sig == SIGBUS) {
		switch (code) {
		case BUS_ADRALN: return "BUS_ADRALN (misaligned access)";
		case BUS_ADRERR: return "BUS_ADRERR (no such physical address: past the end of a mapped file?)";
		case BUS_OBJERR: return "BUS_OBJERR (object error)";
		}
	} else if (sig == SIGSEGV) {
		switch (code) {
		case SEGV_MAPERR: return "SEGV_MAPERR (address not mapped)";
		case SEGV_ACCERR: return "SEGV_ACCERR (no permission)";
		}
	}
	return "";
}

static void handler(int sig, siginfo_t *si, void *uc)
{
	(void)uc;
	char msg[256], *p = msg;
	const char *name = sig == SIGBUS ? "SIGBUS" : sig == SIGSEGV ? "SIGSEGV" : sig == SIGILL ? "SIGILL"
		: sig == SIGFPE ? "SIGFPE" : "SIGABRT";
	memcpy(p, "crashtrace: ", 12);
	p += 12;
	memcpy(p, name, strlen(name));
	p += strlen(name);
	memcpy(p, " in pid ", 8);
	p += 8;
	p = fmt_int(p, (long)getpid());
	memcpy(p, ", code ", 7);
	p += 7;
	p = fmt_int(p, si ? si->si_code : 0);
	*p++ = ' ';
	const char *cn = si ? code_name(sig, si->si_code) : "";
	size_t cl = strlen(cn);
	if (cl > 100)
		cl = 100;
	memcpy(p, cn, cl);
	p += cl;
	memcpy(p, ", address ", 10);
	p += 10;
	p = fmt_hex(p, si ? (uintptr_t)si->si_addr : 0);
	*p++ = '\n';
	out(msg, (size_t)(p - msg));
	if (si && sig != SIGABRT)
		print_mapping((uintptr_t)si->si_addr);
	void *frames[64];
	int n = backtrace(frames, 64);
	out("crashtrace: backtrace:\n", 0);
	backtrace_symbols_fd(frames, n, 2);
	if (log_fd >= 0)
		backtrace_symbols_fd(frames, n, log_fd);
	/* let the default action run (core dump, exit status 128+sig) */
	signal(sig, SIG_DFL);
	raise(sig);
}

__attribute__((constructor)) static void crashtrace_init(void)
{
	const char *path = getenv("MINIS_CRASHTRACE_LOG");
	if (path && *path) {
		log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
		/* not twice when stderr already goes to that file */
		struct stat a, b;
		if (log_fd >= 0 && fstat(2, &a) == 0 && fstat(log_fd, &b) == 0 && a.st_dev == b.st_dev &&
		    a.st_ino == b.st_ino) {
			close(log_fd);
			log_fd = -1;
		}
	}
	void *warm[2];
	backtrace(warm, 2); /* loads libgcc_s now, not inside the handler */
	stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack), .ss_flags = 0 };
	sigaltstack(&ss, NULL);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = handler;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
	sigemptyset(&sa.sa_mask);
	int sigs[] = { SIGBUS, SIGSEGV, SIGILL, SIGFPE, SIGABRT };
	for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		sigaction(sigs[i], &sa, NULL);
}
