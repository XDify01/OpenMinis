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
 *   - the program counter, the return address and the stack and frame
 *     pointers, each with the library it is in and the offset there (for
 *     addr2line), and the return addresses found by walking the frame
 *     pointers; memory is read with process_vm_readv, so a broken stack
 *     cannot fault the handler,
 *   - glibc's backtrace, unless the program counter is outside every
 *     mapping (a jump through a bad function pointer), where unwinding from
 *     it would only fault again.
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
#include <sys/uio.h>
#include <ucontext.h>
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

/* Print the /proc/self/maps line that contains addr, if any. With a label,
 * prints one line "label 0x... = path + 0xoffset" instead. */
static bool describe(const char *label, uintptr_t addr);

static void print_mapping(uintptr_t addr)
{
	if (!describe(NULL, addr))
		out("crashtrace: the address is in no mapping\n", 0);
}

static bool describe(const char *label, uintptr_t addr)
{
	int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		out("crashtrace: cannot read /proc/self/maps\n", 0);
		return true;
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
					found = true;
					if (!label) {
						out("crashtrace: the address is in: ", 0);
						out(line, len);
						out("\n", 1);
					} else {
						/* "lo-hi perms offset dev inode path" */
						while (*p == ' ')
							p++;
						while (*p && *p != ' ')
							p++; /* perms */
						while (*p == ' ')
							p++;
						uintptr_t off = parse_hex(&p);
						for (int f = 0; f < 2; f++) { /* dev, inode */
							while (*p == ' ')
								p++;
							while (*p && *p != ' ')
								p++;
						}
						while (*p == ' ')
							p++;
						char msg[128], *m = msg;
						size_t ll = strlen(label);
						memcpy(m, "crashtrace: ", 12);
						m += 12;
						memcpy(m, label, ll);
						m += ll;
						*m++ = ' ';
						m = fmt_hex(m, addr);
						memcpy(m, " = ", 3);
						m += 3;
						out(msg, (size_t)(m - msg));
						out(*p ? p : "[anonymous]", 0);
						char tail[40], *t = tail;
						memcpy(t, " + ", 3);
						t += 3;
						t = fmt_hex(t, addr - lo + off);
						*t++ = '\n';
						out(tail, (size_t)(t - tail));
					}
				}
			}
			len = 0;
		}
	}
	close(fd);
	if (!found && label) {
		char msg[96], *m = msg;
		size_t ll = strlen(label);
		memcpy(m, "crashtrace: ", 12);
		m += 12;
		memcpy(m, label, ll);
		m += ll;
		*m++ = ' ';
		m = fmt_hex(m, addr);
		memcpy(m, " (in no mapping)\n", 17);
		m += 17;
		out(msg, (size_t)(m - msg));
	}
	return found;
}

/* Read memory without faulting: false when it is not readable. */
static bool safe_read(uintptr_t addr, void *dst, size_t n)
{
	struct iovec local = { dst, n }, remote = { (void *)addr, n };
	return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)n;
}

static void registers_and_frames(void *ucv)
{
	ucontext_t *uc = ucv;
	uintptr_t pc = 0, lr = 0, sp = 0, fp = 0;
#if defined(__aarch64__)
	pc = (uintptr_t)uc->uc_mcontext.pc;
	lr = (uintptr_t)uc->uc_mcontext.regs[30];
	sp = (uintptr_t)uc->uc_mcontext.sp;
	fp = (uintptr_t)uc->uc_mcontext.regs[29];
#elif defined(__x86_64__)
	pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
	sp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
	fp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
	/* a call to a bad address leaves the return address on top of the stack */
	safe_read(sp, &lr, sizeof(lr));
#else
	(void)uc;
	return;
#endif
	describe("pc", pc);
	describe("return address (lr)", lr);
	describe("sp", sp);
	describe("fp", fp);
	/* frame record: [fp] = caller's fp, [fp + 8] = return address */
	for (int i = 0; i < 32 && fp; i++) {
		uintptr_t rec[2];
		if (!safe_read(fp, rec, sizeof(rec)))
			break;
		if (!rec[1])
			break;
		char label[24], *l = label;
		memcpy(l, "frame ", 6);
		l += 6;
		l = fmt_int(l, i);
		*l = 0;
		describe(label, rec[1]);
		if (rec[0] <= fp)
			break;
		fp = rec[0];
	}
}

static bool mapped(uintptr_t addr)
{
	char b;
	return safe_read(addr, &b, 1);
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
	uintptr_t pc = 0;
	if (uc) {
		registers_and_frames(uc);
#if defined(__aarch64__)
		pc = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.pc;
#elif defined(__x86_64__)
		pc = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
	}
	if (!uc || mapped(pc)) {
		void *frames[64];
		int n = backtrace(frames, 64);
		out("crashtrace: backtrace:\n", 0);
		backtrace_symbols_fd(frames, n, 2);
		if (log_fd >= 0)
			backtrace_symbols_fd(frames, n, log_fd);
	} else {
		out("crashtrace: the program jumped to an address outside every mapping (a bad function pointer?); "
		    "the return address above is the caller\n", 0);
	}
	/* let the default action run (core dump, exit status 128+sig) */
	signal(sig, SIG_DFL);
	raise(sig);
}

/* MINIS_CRASHTRACE_STRIP=1: watch only this process, not the programs it
 * starts (the desktop's terminals and apps): take this library out of
 * LD_PRELOAD again. */
static void strip_self(void)
{
	const char *flag = getenv("MINIS_CRASHTRACE_STRIP");
	if (!flag || strcmp(flag, "1") != 0)
		return;
	unsetenv("MINIS_CRASHTRACE_STRIP");
	const char *pre = getenv("LD_PRELOAD");
	if (!pre)
		return;
	char *copy = strdup(pre), *out = calloc(1, strlen(pre) + 1), *save = NULL;
	if (!copy || !out) {
		free(copy);
		free(out);
		return;
	}
	for (char *tok = strtok_r(copy, ": ", &save); tok; tok = strtok_r(NULL, ": ", &save)) {
		if (strstr(tok, "libminis-crashtrace"))
			continue;
		if (*out)
			strcat(out, ":");
		strcat(out, tok);
	}
	if (*out)
		setenv("LD_PRELOAD", out, 1);
	else
		unsetenv("LD_PRELOAD");
	free(copy);
	free(out);
}

__attribute__((constructor)) static void crashtrace_init(void)
{
	strip_self();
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
