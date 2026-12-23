/*
 * Additional libSystem POSIX, locale, and _chk import adapters.
 */
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include <time.h>

#include "fs/vfs.h"
#include "imports.h"
#include "libc_extra.h"
#include "log.h"
#include "sys/format.h"

int files_stat_fill(const char *ios_path, void *buf);   /* fs/files.c: struct stat for a path */

/* ---- errno ------------------------------------------------------------------------ */

#define MAX_THREADS 32
static struct { SceUID thread; int err; } errnos[MAX_THREADS];

int *ios_errno_ptr(void)
{
	SceUID me = sceKernelGetThreadId();
	for (int i = 0; i < MAX_THREADS; i++)
		if (errnos[i].thread == me)
			return &errnos[i].err;
	for (int i = 0; i < MAX_THREADS; i++)
		if (__sync_bool_compare_and_swap(&errnos[i].thread, 0, me))
			return &errnos[i].err;
	return &errnos[0].err;
}

void *ios_errno_ptr_import(void) { return ios_errno_ptr(); }

/* ---- time --------------------------------------------------------------------------- */

uint64_t ios_mach_absolute_time(void) { return sceKernelGetProcessTimeWide() * 1000ull; }

int ios_mach_timebase_info(void *info)
{
	uint32_t tb[2] = { 1, 1 };   /* numer, denom: ticks are nanoseconds */
	memcpy(info, tb, sizeof(tb));
	return 0;
}

/* struct timeval on iOS armv7: 32-bit tv_sec, 32-bit tv_usec */
int ios_gettimeofday(void *tv, void *tz)
{
	struct timeval now;
	gettimeofday(&now, NULL);
	if (tv) {
		int32_t w[2] = { (int32_t)now.tv_sec, (int32_t)now.tv_usec };
		memcpy(tv, w, sizeof(w));
	}
	if (tz)
		memset(tz, 0, 8);
	return 0;
}

/* struct tm on iOS: the nine ints, then long tm_gmtoff and char *tm_zone (44 bytes) */
static void *put_tm(const struct tm *t, void *out)
{
	int32_t w[11] = { t->tm_sec, t->tm_min, t->tm_hour, t->tm_mday, t->tm_mon, t->tm_year, t->tm_wday, t->tm_yday,
	                  t->tm_isdst, 0, (int32_t)(uintptr_t)"UTC" };
	memcpy(out, w, sizeof(w));
	return out;
}

void *ios_gmtime_r(const void *timep, void *out)
{
	int32_t t32;
	memcpy(&t32, timep, 4);   /* 32-bit time_t */
	time_t t = t32;
	struct tm tm;
	gmtime_r(&t, &tm);
	return put_tm(&tm, out);
}

void *ios_localtime_r(const void *timep, void *out)
{
	int32_t t32;
	memcpy(&t32, timep, 4);
	time_t t = t32;
	struct tm tm;
	localtime_r(&t, &tm);
	return put_tm(&tm, out);
}

/* ---- POSIX files on the VFS ---------------------------------------------------------- */

/*
 * Descriptors are virtual: the engine keeps every package it loaded open
 * (a linker per package: 137 files open before the first map), more than a
 * process may keep open on the Vita. Each descriptor remembers its host
 * path, open flags and position; at most MAX_REAL of them hold a Vita file
 * at a time, and the least recently used one gives its file back when
 * another needs one (it is opened again, without O_CREAT / O_TRUNC / O_EXCL,
 * at its next read or write). Reads and writes are positional
 * (sceIoPread / sceIoPwrite), so a reopened file needs no seek.
 */
#define FD_BASE 32
#define MAX_FDS 2048
#define MAX_REAL 64
static struct {
	char *path;                  /* the iOS path; NULL: the slot is free */
	char *host;
	int sflags;                  /* Vita open flags for a reopen */
	int append;
	SceUID uid;                  /* the Vita file, or -1 while closed */
	int64_t pos;
	uint32_t used;               /* LRU stamp */
} fds[MAX_FDS];
static int nreal;
static uint32_t use_clock;

/* Darwin <fcntl.h> */
enum { IOS_O_WRONLY = 1, IOS_O_RDWR = 2, IOS_O_APPEND = 8, IOS_O_CREAT = 0x200, IOS_O_TRUNC = 0x400, IOS_O_EXCL = 0x800 };

static void close_real(int s)
{
	if (fds[s].uid >= 0) {
		sceIoClose(fds[s].uid);
		fds[s].uid = -1;
		nreal--;
	}
}

/* a Vita file for slot s; frees the least recently used one first when needed */
static int real_open(int s, int sflags)
{
	if (fds[s].uid >= 0) {
		fds[s].used = ++use_clock;
		return 0;
	}
	if (nreal >= MAX_REAL) {
		int lru = -1;
		for (int i = 0; i < MAX_FDS; i++)
			if (fds[i].path && fds[i].uid >= 0 && (lru < 0 || fds[i].used < fds[lru].used))
				lru = i;
		if (lru >= 0)
			close_real(lru);
	}
	SceUID uid = sceIoOpen(fds[s].host, sflags, 0666);
	if (uid < 0)
		return -1;
	fds[s].uid = uid;
	fds[s].used = ++use_clock;
	nreal++;
	return 0;
}

int ios_open(const char *path, int flags, const uint32_t *va)
{
	(void)va;   /* the mode of O_CREAT: the Vita has none */
	char host[512];
	if (!path || strncmp(path, "/dev/", 5) == 0 || !vfs_host_path(path, host, sizeof(host))) {
		ios_set_errno(IOS_ENOENT);
		return -1;
	}
	int acc = flags & 3, sflags = acc == IOS_O_WRONLY ? SCE_O_WRONLY : acc == IOS_O_RDWR ? SCE_O_RDWR : SCE_O_RDONLY;
	int first = sflags;
	if (flags & IOS_O_CREAT)
		first |= SCE_O_CREAT;
	if (flags & IOS_O_TRUNC)
		first |= SCE_O_TRUNC;
	if (flags & IOS_O_EXCL)
		first |= SCE_O_EXCL;
	if ((acc || (flags & IOS_O_TRUNC)) && vfs_changed)
		vfs_changed(host);
	int slot = -1;
	for (int i = 0; i < MAX_FDS && slot < 0; i++)
		if (!fds[i].path)
			slot = i;
	if (slot < 0) {
		ios_set_errno(IOS_EMFILE);
		return -1;
	}
	fds[slot].host = strdup(host);
	fds[slot].uid = -1;
	if (real_open(slot, first) < 0) {
		free(fds[slot].host);
		fds[slot].host = NULL;
		ios_set_errno(IOS_ENOENT);
		return -1;
	}
	fds[slot].path = strdup(path);
	fds[slot].sflags = sflags;
	fds[slot].append = (flags & IOS_O_APPEND) != 0;
	fds[slot].pos = 0;
	return FD_BASE + slot;
}

static int slot_of(int fd)
{
	int s = fd - FD_BASE;
	return s >= 0 && s < MAX_FDS && fds[s].path ? s : -1;
}

int ios_read(int fd, void *buf, size_t n)
{
	int s = slot_of(fd);
	if (s < 0) {
		ios_set_errno(IOS_EBADF);
		return -1;
	}
	if (real_open(s, fds[s].sflags) < 0) {
		ios_set_errno(IOS_EIO);
		return -1;
	}
	int r = sceIoPread(fds[s].uid, buf, n, fds[s].pos);
	if (r < 0) {
		ios_set_errno(IOS_EIO);
		return -1;
	}
	fds[s].pos += r;
	return r;
}

int ios_write(int fd, const void *buf, size_t n)
{
	if (fd == 1 || fd == 2) {   /* stdout / stderr: the log */
		tlog_raw(buf, (int)n);
		return (int)n;
	}
	int s = slot_of(fd);
	if (s < 0) {
		ios_set_errno(IOS_EBADF);
		return -1;
	}
	if (real_open(s, fds[s].sflags) < 0) {
		ios_set_errno(IOS_EIO);
		return -1;
	}
	if (fds[s].append)
		fds[s].pos = sceIoLseek(fds[s].uid, 0, SCE_SEEK_END);
	int r = sceIoPwrite(fds[s].uid, buf, n, fds[s].pos);
	if (r < 0) {
		ios_set_errno(IOS_EIO);
		return -1;
	}
	fds[s].pos += r;
	return r;
}

int ios_close(int fd)
{
	int s = slot_of(fd);
	if (s < 0) {
		ios_set_errno(IOS_EBADF);
		return -1;
	}
	close_real(s);
	free(fds[s].path);
	free(fds[s].host);
	fds[s].path = NULL;
	fds[s].host = NULL;
	return 0;
}

/* lseek(fd, off_t, whence): the 64-bit offset in r1:r2 (iOS armv7 does not
 * align 64-bit arguments to an even register) */
int64_t ios_lseek(int fd, int64_t off, int whence)
{
	int s = slot_of(fd);
	if (s < 0) {
		ios_set_errno(IOS_EBADF);
		return -1;
	}
	int64_t base = 0;
	if (whence == 1) {
		base = fds[s].pos;
	} else if (whence == 2) {
		if (real_open(s, fds[s].sflags) < 0) {
			ios_set_errno(IOS_EIO);
			return -1;
		}
		base = sceIoLseek(fds[s].uid, 0, SCE_SEEK_END);
	} else if (whence != 0) {
		ios_set_errno(IOS_EINVAL);
		return -1;
	}
	if (base < 0 || base + off < 0) {
		ios_set_errno(IOS_EINVAL);
		return -1;
	}
	fds[s].pos = base + off;
	return fds[s].pos;
}

int ios_lseek_fd(int fd, int64_t off) { return ios_lseek(fd, off, 0) < 0 ? -1 : 0; }

int files_fstat_stream(int fd, void *buf);   /* fs/files.c */

int ios_fstat(int fd, void *buf)
{
	int s = slot_of(fd);
	if (s < 0 && files_fstat_stream(fd, buf) == 0)
		return 0;   /* a stdio stream's descriptor */
	if (s < 0 || files_stat_fill(fds[s].path, buf) < 0) {
		ios_set_errno(IOS_EBADF);
		return -1;
	}
	return 0;
}

/* ---- network: off -------------------------------------------------------------------- */

static int net_off(void)
{
	ios_set_errno(IOS_ENETDOWN);
	return -1;
}

int ios_socket(int domain, int type, int proto) { (void)domain; (void)type; (void)proto; return net_off(); }
int ios_connect(int fd, void *addr, unsigned len) { (void)fd; (void)addr; (void)len; return net_off(); }
int ios_bind(int fd, void *addr, unsigned len) { (void)fd; (void)addr; (void)len; return net_off(); }
int ios_getsockname(int fd, void *addr, void *len) { (void)fd; (void)addr; (void)len; return net_off(); }

int ios_getsockopt(int fd, int level, int name, void *v, void *len)
{
	(void)fd;
	(void)level;
	(void)name;
	(void)v;
	(void)len;
	return net_off();
}

int ios_setsockopt(int fd, int level, int name, void *v, unsigned len)
{
	(void)fd;
	(void)level;
	(void)name;
	(void)v;
	(void)len;
	return net_off();
}

int ios_recv(int fd, void *buf, size_t n, int flags) { (void)fd; (void)buf; (void)n; (void)flags; return net_off(); }
int ios_recvmsg(int fd, void *msg, int flags) { (void)fd; (void)msg; (void)flags; return net_off(); }
int ios_sendmsg(int fd, void *msg, int flags) { (void)fd; (void)msg; (void)flags; return net_off(); }
int ios_shutdown(int fd, int how) { (void)fd; (void)how; return net_off(); }

int ios_ioctl(int fd, unsigned int req, const uint32_t *va)
{
	(void)fd;
	(void)req;
	(void)va;
	ios_set_errno(IOS_ENOTTY);
	return -1;
}

/* nothing is ever ready: clear the sets and time out */
int ios_select(int n, void *r, void *w, void *e, void *timeout)
{
	(void)timeout;
	size_t bytes = n > 0 ? ((size_t)n + 31) / 32 * 4 : 0;
	if (r)
		memset(r, 0, bytes);
	if (w)
		memset(w, 0, bytes);
	if (e)
		memset(e, 0, bytes);
	return 0;
}

int ios_getaddrinfo(void *node, void *service, void *hints, void *res)
{
	(void)node;
	(void)service;
	(void)hints;
	if (res)
		memset(res, 0, 4);
	return 8;   /* EAI_NONAME */
}

void ios_freeaddrinfo(void *ai) { (void)ai; }

int ios_inet_aton(const char *s, void *out)
{
	unsigned a, b, c, d;
	if (!s || sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
		return 0;
	uint8_t ip[4] = { (uint8_t)a, (uint8_t)b, (uint8_t)c, (uint8_t)d };
	if (out)
		memcpy(out, ip, 4);
	return 1;
}

int ios_inet_pton(int af, const char *s, void *out) { return af == 2 ? ios_inet_aton(s, out) : -1; }

void *ios_inet_ntop(int af, const void *src, char *dst, unsigned int size)
{
	if (af != 2 || !src || !dst) {
		ios_set_errno(IOS_EAFNOSUPPORT);
		return NULL;
	}
	const uint8_t *ip = src;
	snprintf(dst, size, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
	return dst;
}

int ios_gethostname(char *name, size_t len)
{
	if (name && len)
		snprintf(name, len, "iPhone");
	return 0;
}

/* only libBSDSocket's network threads: online play is not ported */
/* ---- strings, math, misc -------------------------------------------------------------- */

void *ios_memcpy_chk(void *d, const void *s, size_t n, size_t dlen) { (void)dlen; return memmove(d, s, n); }
void *ios_memset_chk(void *d, int c, size_t n, size_t dlen) { (void)dlen; return memset(d, c, n); }
void *ios_strcat_chk(char *d, const char *s, size_t dlen) { (void)dlen; return strcat(d, s); }
void ios_bzero(void *p, size_t n) { memset(p, 0, n); }
void *ios_memchr(const void *p, int c, size_t n) { return memchr(p, c, n); }
void *ios_strstr(const char *a, const char *b) { return strstr(a, b); }
unsigned int ios_strtoul(const char *s, void *end, int base) { return (unsigned int)strtoul(s, (char **)end, base); }
int ios_strcasecmp(const char *a, const char *b) { return strcasecmp(a, b); }
double ios_fmod(double a, double b) { return fmod(a, b); }
double ios_sin(double a) { return sin(a); }
void *ios_getenv(const char *name) { (void)name; return NULL; }
int ios_getpid(void) { return 1593; }           /* NSProcessInfo's */
unsigned int ios_getuid(void) { return 501; }   /* mobile */

int ios_sigaction(int sig, void *act, void *old)
{
	(void)sig;
	(void)act;
	if (old)
		memset(old, 0, 12);
	return 0;
}

int ios_tcgetattr(int fd, void *t) { (void)fd; (void)t; ios_set_errno(IOS_ENOTTY); return -1; }
int ios_tcsetattr(int fd, int act, void *t) { (void)fd; (void)act; (void)t; ios_set_errno(IOS_ENOTTY); return -1; }
void *ios_setlocale(int cat, const char *loc) { (void)cat; (void)loc; return "C"; }

uint64_t ios_fixunssfdi(float f) { return f <= 0 ? 0 : f >= 18446744073709551616.0f ? UINT64_MAX : (uint64_t)f; }

static char strerror_buf[32];
void *ios_strerror(int e)
{
	snprintf(strerror_buf, sizeof(strerror_buf), "Error %d", e);
	return strerror_buf;
}

/* vsnprintf(buf, n, fmt, va): the va_list is a pointer to iOS argument words */
int ios_vsnprintf(char *buf, size_t n, const char *fmt, const uint32_t *va)
{
	int len = 0;
	char *s = fmt ? fmt_c(fmt, va, &len) : NULL;
	if (!s)
		return -1;
	if (buf && n) {
		size_t k = (size_t)len < n - 1 ? (size_t)len : n - 1;
		memcpy(buf, s, k);
		buf[k] = 0;
	}
	free(s);
	return len;
}

/* the ASCII subset: only the IAP glue uses these */
size_t ios_mbstowcs(uint32_t *dst, const char *src, size_t n)
{
	size_t i = 0;
	for (; src[i] && (!dst || i < n); i++)
		if (dst)
			dst[i] = (uint8_t)src[i];
	if (dst && i < n)
		dst[i] = 0;
	return i;
}

size_t ios_wcsrtombs(char *dst, const uint32_t **src, size_t n, void *ps)
{
	(void)ps;
	const uint32_t *s = *src;
	size_t i = 0;
	for (; s[i] && (!dst || i < n); i++)
		if (dst)
			dst[i] = s[i] < 0x80 ? (char)s[i] : '?';
	if (dst) {
		if (i < n) {
			dst[i] = 0;
			*src = NULL;
		} else {
			*src = s + i;
		}
	}
	return i;
}

/* qsort with the game's comparator: a heap sort (no recursion, in place) */
static void swap_bytes(uint8_t *a, uint8_t *b, size_t size)
{
	for (size_t i = 0; i < size; i++) {
		uint8_t t = a[i];
		a[i] = b[i];
		b[i] = t;
	}
}

static int cmp_guest(uintptr_t cmp, const void *a, const void *b)
{
	return (int)GUEST_CALL(cmp, (uint32_t)(uintptr_t)a, (uint32_t)(uintptr_t)b);
}

static void sift_down(uint8_t *base, size_t size, size_t start, size_t end, uintptr_t cmp)
{
	size_t root = start;
	while (2 * root + 1 < end) {
		size_t child = 2 * root + 1, best = root;
		if (cmp_guest(cmp, base + best * size, base + child * size) < 0)
			best = child;
		if (child + 1 < end && cmp_guest(cmp, base + best * size, base + (child + 1) * size) < 0)
			best = child + 1;
		if (best == root)
			return;
		swap_bytes(base + root * size, base + best * size, size);
		root = best;
	}
}

void ios_qsort(void *base, size_t n, size_t size, void *cmp)
{
	if (n < 2 || !size)
		return;
	uint8_t *b = base;
	for (size_t i = n / 2; i-- > 0;)
		sift_down(b, size, i, n, (uintptr_t)cmp);
	for (size_t end = n - 1; end > 0; end--) {
		swap_bytes(b, b + end * size, size);
		sift_down(b, size, 0, end, (uintptr_t)cmp);
	}
}

/* ---- Fortified _chk variants (object size not checked) ---- */

int hle_vsprintf(void *buf, void *fmt, void *va);

int ios_sprintf_chk(char *buf, int flag, size_t len, const char *fmt, const uint32_t *args)
{
	(void)flag;
	(void)len;
	return hle_vsprintf(buf, (void *)fmt, (void *)args);
}

int ios_vsprintf_chk(char *buf, int flag, size_t len, const char *fmt, const uint32_t *va)
{
	(void)flag;
	(void)len;
	return hle_vsprintf(buf, (void *)fmt, (void *)va);
}

void *ios_strcpy_chk(char *d, const char *s, size_t dlen) { (void)dlen; return strcpy(d, s); }

void *ios_strdup(const char *s) { return s ? strdup(s) : NULL; }
