/*
 * Additional libSystem (mmap, signals, math) and runtime import adapters.
 */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>

#include <malloc.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>

#include "fs/vfs.h"
#include "hle_lock.h"
#include "imports.h"
#include "libc_extra.h"
#include "log.h"
#include "objc.h"

_Static_assert(sizeof(wchar_t) == 4, "iOS's wchar_t is 4 bytes");

static void fatal(const char *what)
{
	tlog("!! %s", what);
	import_report();
	sceKernelExitProcess(1);
}

/* ---- libc++ ------------------------------------------------------------------------- */

void ios_vec_throw_length_error(void) { fatal("std::vector: length_error (libc++ __throw_length_error)"); }
void ios_vec_throw_out_of_range(void) { fatal("std::vector: out_of_range (libc++ __throw_out_of_range)"); }
void ios_terminate(void) { fatal("std::terminate"); }

/* std::__rs_default: the random device of std::random_shuffle */
void ios_rs_get(void *ret) { (void)ret; }
void ios_rs_default_dtor(void *self) { (void)self; }
unsigned int ios_rs_default_call(void *self)
{
	(void)self;
	return ((unsigned)rand() << 16) ^ (unsigned)rand();
}

/* ---- libobjc ------------------------------------------------------------------------ */

uint32_t ios_autorelease_pool_push(void) { return objc_pool_push(); }
void ios_autorelease_pool_pop(uint32_t token) { objc_pool_pop(token); }

void ios_set_associated_object(id object, const void *key, id value, int policy)
{
	(void)key;
	(void)policy;
	objc_warn_once("assoc", "objc_setAssociatedObject(%s, ..., %s) is not kept", object ? object_class_name(object) : "nil",
	               value ? object_class_name(value) : "nil");
}

/* ---- CommonCrypto HMAC (the analytics SDKs sign their requests; the network is off) ---------- */

void ios_cchmac_init(void *ctx, int alg, const void *key, size_t len) { (void)ctx; (void)alg; (void)key; (void)len; }
void ios_cchmac_update(void *ctx, const void *data, size_t len) { (void)ctx; (void)data; (void)len; }

void ios_cchmac_final(void *ctx, void *mac)
{
	(void)ctx;
	if (mac)
		memset(mac, 0, 20);   /* kCCHmacAlgSHA1: 20 bytes */
}

/* ---- OSAtomic -------------------------------------------------------------------------- */

int32_t ios_osatomic_add32(int32_t amount, volatile int32_t *p) { return __atomic_add_fetch(p, amount, __ATOMIC_SEQ_CST); }

int ios_osatomic_cas32(int32_t old, int32_t new_, volatile int32_t *p)
{
	return __atomic_compare_exchange_n(p, &old, new_, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

/* ---- compiler-rt helpers ---------------------------------------------------------------- */

int ios_divmodsi4(int a, int b, int *rem)
{
	if (!b) {
		*rem = a;
		return 0;
	}
	int q = a / b;
	*rem = a - q * b;
	return q;
}

int64_t ios_fixsfdi(float f) { return (int64_t)f; }
uint64_t ios_fixunsdfdi(double d) { return d <= 0.0 ? 0 : (uint64_t)d; }
float ios_floatdisf(int64_t v) { return (float)v; }

/* ___sincosf_stret: the result pointer in r0, the float in r1; sin at +0, cos at +4 */
void ios_sincosf_stret(float *out, float x)
{
	out[0] = sinf(x);
	out[1] = cosf(x);
}

char *ios_strncat_chk(char *d, const char *s, size_t n, size_t dlen)
{
	(void)dlen;
	return strncat(d, s, n);
}

char *ios_strncpy_chk(char *d, const char *s, size_t n, size_t dlen)
{
	(void)dlen;
	return strncpy(d, s, n);
}

/* ---- math (float functions get their own; Darwin's long is 32 bits) ----------------------- */

double ios_frexp(double x, int *e) { return frexp(x, e); }
double ios_ldexp(double x, int e) { return ldexp(x, e); }
double ios_modf(double x, double *ip) { return modf(x, ip); }
float ios_modff(float x, float *ip) { return modff(x, ip); }
int ios_lrintf(float x) { return (int)lrintf(x); }

/* ---- memory: mmap for dlmalloc -------------------------------------------------------------
 *
 * The engine's allocator (dlmalloc behind GMalloc) gets its memory with
 * anonymous mmaps (64 KiB and up) and gives it back with munmap, maybe part
 * of a mapping. Here a mapping is a 4 KiB aligned block of the newlib heap,
 * zero-filled as iOS's fresh pages; a munmap frees the block once all of it
 * was unmapped. A file mapping is read into such a block (private copy). */
#define IOS_MAP_ANON 0x1000
#define IOS_MAP_FAILED ((void *)-1)
#define MAX_MAPS 4096

static struct { uintptr_t start; uint32_t len, left; } maps[MAX_MAPS];
static int nmaps;
static uint32_t mapped_bytes;

int ios_lseek_fd(int fd, int64_t off);
int ios_read(int fd, void *buf, size_t n);

void *ios_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off)
{
	(void)addr;
	(void)prot;
	if (!len)
		return IOS_MAP_FAILED;
	uint32_t size = (len + 0xfff) & ~0xfffu;
	if (nmaps == MAX_MAPS) {
		tlog("mmap: more than %d mappings", MAX_MAPS);
		ios_set_errno(IOS_ENOMEM);
		return IOS_MAP_FAILED;
	}
	void *p = memalign(4096, size);
	if (!p) {
		struct mallinfo mi = mallinfo();
		tlog("mmap: out of memory for %u bytes (%u KiB mapped, heap %u KiB in use)", (unsigned)size,
		     (unsigned)(mapped_bytes >> 10), (unsigned)(mi.uordblks >> 10));
		ios_set_errno(IOS_ENOMEM);
		return IOS_MAP_FAILED;
	}
	memset(p, 0, size);
	if (!(flags & IOS_MAP_ANON) && fd >= 0) {
		if (ios_lseek_fd(fd, off) < 0 || ios_read(fd, p, len) < 0)
			tlog("mmap: reading %u bytes of fd %d at %lld failed", (unsigned)len, fd, (long long)off);
	}
	maps[nmaps].start = (uintptr_t)p;
	maps[nmaps].len = size;
	maps[nmaps].left = size;
	nmaps++;
	mapped_bytes += size;
	return p;
}

int ios_munmap(void *addr, size_t len)
{
	uintptr_t a = (uintptr_t)addr;
	uint32_t size = (len + 0xfff) & ~0xfffu;
	for (int i = 0; i < nmaps; i++) {
		if (a < maps[i].start || a >= maps[i].start + maps[i].len)
			continue;
		maps[i].left = maps[i].left > size ? maps[i].left - size : 0;
		if (!maps[i].left) {
			free((void *)maps[i].start);
			mapped_bytes -= maps[i].len;
			maps[i] = maps[--nmaps];
		}
		return 0;
	}
	ios_set_errno(IOS_EINVAL);
	return -1;
}

uint32_t ios_mapped_bytes(void) { return mapped_bytes; }

int ios_posix_memalign(void **out, size_t align, size_t size)
{
	void *p = memalign(align < 8 ? 8 : align, size ? size : 1);
	if (!p)
		return IOS_ENOMEM;
	*out = p;
	return 0;
}

/* sysconf: _SC_PAGESIZE 29, _SC_NPROCESSORS_CONF 57, _SC_NPROCESSORS_ONLN 58, _SC_PHYS_PAGES 200 */
int ios_sysconf(int name)
{
	switch (name) {
	case 29: return 4096;
	case 57:
	case 58: return 2;
	case 200: return (1024 * 1024 * 1024) / 4096;
	default:
		tlog("sysconf(%d): unknown", name);
		ios_set_errno(IOS_EINVAL);
		return -1;
	}
}

/* ---- mach host and task --------------------------------------------------------------------- */

uint32_t ios_mach_host_self(void) { return 0x103; }

int ios_host_page_size(uint32_t host, uint32_t *size)
{
	(void)host;
	*size = 4096;
	return 0;
}

/* host_statistics(HOST_VM_INFO 2): vm_statistics, natural_t counts of pages:
 * free, active, inactive, wire, then counters. The engine logs the free
 * memory. */
int ios_host_statistics(uint32_t host, int flavor, uint32_t *info, uint32_t *count)
{
	(void)host;
	if (flavor != 2 || !info || !count)
		return 4;   /* KERN_INVALID_ARGUMENT */
	uint32_t n = *count < 15 ? *count : 15;
	memset(info, 0, n * 4);
	struct mallinfo mi = mallinfo();
	extern unsigned int _newlib_heap_size_user;
	uint32_t free_bytes = _newlib_heap_size_user > mi.uordblks ? _newlib_heap_size_user - mi.uordblks : 0;
	if (n > 0)
		info[0] = free_bytes / 4096;
	if (n > 1)
		info[1] = mi.uordblks / 4096;
	if (n > 3)
		info[3] = (37u << 20) / 4096;
	*count = n;
	return 0;
}

/* task_info(TASK_BASIC_INFO 4 or 5): suspend_count, virtual_size, resident_size, ... */
int ios_task_info(uint32_t task, int flavor, uint32_t *info, uint32_t *count)
{
	(void)task;
	if (!info || !count)
		return 4;
	uint32_t n = *count;
	memset(info, 0, n * 4);
	struct mallinfo mi = mallinfo();
	uint32_t resident = mi.uordblks + (37u << 20);
	if (flavor == 5 || flavor == 4) {
		if (n > 1)
			info[1] = resident;
		if (n > 2)
			info[2] = resident;
	}
	return 0;
}

/* mach_wait_until(deadline in mach_absolute_time ticks, which are nanoseconds) */
int ios_mach_wait_until(uint64_t deadline)
{
	uint64_t now = ios_mach_absolute_time();
	if (deadline > now)
		HLE_BLOCKING(sceKernelDelayThread((SceUInt)((deadline - now) / 1000 + 1)));
	return 0;
}

/* ---- files and folders on the VFS ------------------------------------------------------------ */

int ios_mkdir(const char *path, int mode)
{
	(void)mode;
	vfs_stat_t st;
	if (path && vfs_stat(path, &st) == 0) {
		ios_set_errno(IOS_EEXIST);
		return -1;
	}
	if (!path || vfs_mkdir(path, 0) < 0) {
		ios_set_errno(IOS_ENOENT);
		return -1;
	}
	return 0;
}

static int remove_checked(const char *path, int want_dir)
{
	vfs_stat_t st;
	if (!path || vfs_stat(path, &st) < 0) {
		ios_set_errno(IOS_ENOENT);
		return -1;
	}
	if (want_dir >= 0 && (st.type == VFS_DIR) != want_dir) {
		ios_set_errno(want_dir ? IOS_ENOTDIR : IOS_EPERM);
		return -1;
	}
	if (vfs_remove(path) < 0) {
		ios_set_errno(IOS_EACCES);
		return -1;
	}
	return 0;
}

int ios_unlink(const char *path) { return remove_checked(path, 0); }
int ios_rmdir(const char *path) { return remove_checked(path, 1); }
int ios_remove(const char *path) { return remove_checked(path, -1); }

int ios_rename(const char *from, const char *to)
{
	if (!from || !to || vfs_rename(from, to) < 0) {
		ios_set_errno(IOS_ENOENT);
		return -1;
	}
	return 0;
}

int ios_chdir(const char *path) { (void)path; return 0; }

char *ios_getcwd(char *buf, size_t size)
{
	static char own[2] = "/";
	if (!buf)
		return own;
	if (size < 2) {
		ios_set_errno(IOS_ERANGE);
		return NULL;
	}
	strcpy(buf, "/");
	return buf;
}

int ios_chmod(const char *path, int mode) { (void)path; (void)mode; return 0; }
int ios_fsync(int fd) { (void)fd; return 0; }
int ios_fcntl(int fd, int cmd, const uint32_t *va) { (void)fd; (void)cmd; (void)va; return 0; }
int ios_getdtablesize(void) { return 256; }

/* getxattr: no extended attributes (ENOATTR 93) */
int ios_getxattr(const char *path, const char *name, void *v, size_t size, uint32_t pos, int opts)
{
	(void)path; (void)name; (void)v; (void)size; (void)pos; (void)opts;
	ios_set_errno(93);
	return -1;
}

int ios_removexattr(const char *path, const char *name, int opts) { (void)path; (void)name; (void)opts; return 0; }

/* struct rlimit: two 64-bit rlim_t */
int ios_getrlimit(int res, uint64_t *rl)
{
	(void)res;
	rl[0] = rl[1] = 0x7fffffffffffffffull;   /* RLIM_INFINITY */
	return 0;
}

int ios_setrlimit(int res, const uint64_t *rl) { (void)res; (void)rl; return 0; }

/* DIR: our own; struct dirent (64-bit inodes, the only kind iOS has): d_ino u64
 * at 0, d_seekoff u64 at 8, d_reclen u16 at 16, d_namlen u16 at 18, d_type u8
 * at 20, d_name[1024] at 21 */
typedef struct {
	char **names;
	int count, next;
	char *base;
	uint8_t ent[24 + 1024];
} ios_dir;

void *ios_opendir(const char *path)
{
	vfs_stat_t st;
	if (!path || vfs_stat(path, &st) < 0 || st.type != VFS_DIR) {
		ios_set_errno(IOS_ENOENT);
		return NULL;
	}
	ios_dir *d = calloc(1, sizeof(*d));
	d->names = vfs_list(path, &d->count);
	d->base = strdup(path);
	return d;
}

void *ios_readdir(ios_dir *d)
{
	if (!d || d->next >= d->count)
		return NULL;
	const char *name = d->names[d->next++];
	char full[1024];
	snprintf(full, sizeof(full), "%s/%s", d->base, name);
	vfs_stat_t st;
	int dir = vfs_stat(full, &st) == 0 && st.type == VFS_DIR;
	memset(d->ent, 0, sizeof(d->ent));
	uint64_t ino = (uint64_t)d->next + 2;
	uint16_t namlen = (uint16_t)strnlen(name, 1023), reclen = (uint16_t)((21 + namlen + 1 + 3) & ~3);
	memcpy(d->ent, &ino, 8);
	memcpy(d->ent + 16, &reclen, 2);
	memcpy(d->ent + 18, &namlen, 2);
	d->ent[20] = dir ? 4 : 8;   /* DT_DIR, DT_REG */
	memcpy(d->ent + 21, name, namlen);
	return d->ent;
}

int ios_closedir(ios_dir *d)
{
	if (!d)
		return -1;
	vfs_free_list(d->names, d->count);
	free(d->base);
	free(d);
	return 0;
}

/* ---- time -------------------------------------------------------------------------------------- */

/* clock(): CLOCKS_PER_SEC is 1,000,000 on iOS */
uint32_t ios_clock(void) { return (uint32_t)sceKernelGetProcessTimeWide(); }

double ios_difftime(int32_t t1, int32_t t0) { return (double)t1 - (double)t0; }

void *ios_localtime_r(const void *timep, void *out);
void *ios_localtime(const void *timep)
{
	static int32_t tm[11];
	return ios_localtime_r(timep, tm);
}

/* mktime(struct tm *): the iOS struct's nine ints match newlib's */
int32_t ios_mktime(int32_t *t)
{
	struct tm tm;
	memset(&tm, 0, sizeof(tm));
	tm.tm_sec = t[0];
	tm.tm_min = t[1];
	tm.tm_hour = t[2];
	tm.tm_mday = t[3];
	tm.tm_mon = t[4];
	tm.tm_year = t[5];
	tm.tm_isdst = t[8];
	time_t r = mktime(&tm);
	t[6] = tm.tm_wday;
	t[7] = tm.tm_yday;
	return (int32_t)r;
}

size_t ios_strftime(char *s, size_t max, const char *fmt, const int32_t *t)
{
	struct tm tm;
	memset(&tm, 0, sizeof(tm));
	tm.tm_sec = t[0];
	tm.tm_min = t[1];
	tm.tm_hour = t[2];
	tm.tm_mday = t[3];
	tm.tm_mon = t[4];
	tm.tm_year = t[5];
	tm.tm_wday = t[6];
	tm.tm_yday = t[7];
	tm.tm_isdst = t[8];
	return strftime(s, max, fmt, &tm);
}

/* ---- strings ---------------------------------------------------------------------------------- */

unsigned long long ios_strtoull(const char *s, char **end, int base) { return strtoull(s, end, base); }

/* bsearch with a guest comparison function */
void *ios_bsearch(const void *key, const void *base, size_t n, size_t size, uint32_t cmp)
{
	const uint8_t *b = base;
	size_t lo = 0, hi = n;
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		int r = (int)GUEST_CALL(cmp, (uint32_t)(uintptr_t)key, (uint32_t)(uintptr_t)(b + mid * size));
		if (r == 0)
			return (void *)(b + mid * size);
		if (r < 0)
			hi = mid;
		else
			lo = mid + 1;
	}
	return NULL;
}

unsigned long ios_wcstoul(const wchar_t *s, wchar_t **end, int base) { return wcstoul(s, end, base); }

/* wprintf: to the log, as narrow text (the engine formats with its own code) */
int ios_wprintf(const wchar_t *fmt, const uint32_t *va)
{
	(void)va;
	char buf[512];
	size_t n = wcstombs(buf, fmt, sizeof(buf) - 1);
	if (n == (size_t)-1)
		n = 0;
	buf[n] = 0;
	tlog_raw(buf, (int)n);
	return (int)n;
}

/* swscanf: the string and the format narrowed to bytes, then sscanf (the engine
 * scans numbers with it) */
int hle_sscanf(void *str, void *fmt, const uint32_t *va);
int ios_swscanf(const wchar_t *str, const wchar_t *fmt, const uint32_t *va)
{
	char s[1024], f[256];
	size_t i;
	for (i = 0; str[i] && i < sizeof(s) - 1; i++)
		s[i] = str[i] < 0x80 ? (char)str[i] : '?';
	s[i] = 0;
	for (i = 0; fmt[i] && i < sizeof(f) - 1; i++)
		f[i] = fmt[i] < 0x80 ? (char)fmt[i] : '?';
	f[i] = 0;
	if (strstr(f, "%s") || strstr(f, "%ls") || strstr(f, "%c"))
		objc_warn_once("swscanf", "swscanf(\"%s\"): its strings are scanned as bytes", f);
	return hle_sscanf(s, f, va);
}

/* struct lconv (Darwin): ten char * then fourteen chars */
void *ios_localeconv(void)
{
	static uint32_t lc[16];
	static int done;
	if (!done) {
		done = 1;
		lc[0] = (uint32_t)(uintptr_t)".";
		for (int i = 1; i < 10; i++)
			lc[i] = (uint32_t)(uintptr_t)"";
		memset(&lc[10], 0x7f, 24);   /* CHAR_MAX: not available */
	}
	return lc;
}

/* ---- processes and signals ----------------------------------------------------------------- */

int ios_raise(int sig) { tlog("raise(%d)", sig); return 0; }
uint32_t ios_signal(int sig, uint32_t handler) { (void)sig; (void)handler; return 0; }
int ios_system(const char *cmd) { tlog("system(\"%s\"): not available", cmd ? cmd : ""); return -1; }
void ios_perror(const char *s) { tlog("perror: %s (errno %d)", s ? s : "", *ios_errno_ptr()); }

char *ios_tmpnam(char *buf)
{
	static char own[128];
	static int n;
	char *b = buf ? buf : own;
	snprintf(b, buf ? 64 : sizeof(own), IOS_HOME "/tmp/tmp%d", n++);
	return b;
}

int ios_backtrace(void **buf, int size) { (void)buf; (void)size; return 0; }
void *ios_backtrace_symbols(void *const *buf, int size) { (void)buf; (void)size; return NULL; }

/* ---- networking: off ------------------------------------------------------------------------ */

static int net_off(void)
{
	ios_set_errno(IOS_ENETDOWN);
	return -1;
}

int ios_accept(int fd, void *addr, void *len) { (void)fd; (void)addr; (void)len; return net_off(); }
int ios_listen(int fd, int n) { (void)fd; (void)n; return net_off(); }
int ios_send(int fd, const void *b, size_t n, int f) { (void)fd; (void)b; (void)n; (void)f; return net_off(); }
void *ios_gethostbyname(const char *name) { (void)name; return NULL; }

int ios_getifaddrs(void **out)
{
	if (out)
		*out = NULL;
	return net_off();
}

void ios_freeifaddrs(void *p) { (void)p; }
uint32_t ios_inet_addr(const char *s) { (void)s; return 0xffffffffu; }   /* INADDR_NONE */
const char *ios_inet_ntoa(uint32_t a) { (void)a; return "0.0.0.0"; }

/* ---- dispatch ------------------------------------------------------------------------------- */

void *hle_dispatch_get_global_queue(int identifier, unsigned int flags);
void *ios_dispatch_get_current_queue(void) { return hle_dispatch_get_global_queue(0, 0); }

/* dispatch_sync(queue, block): the block now, on this thread (+12: invoke) */
void ios_dispatch_sync(void *queue, const uint32_t *block)
{
	(void)queue;
	if (block)
		GUEST_CALL(block[3], (uint32_t)(uintptr_t)block);
}

/* ---- wide strings (newlib's, behind prototypes the generated table sees) ---------------------- */

wchar_t *ios_wcscat(wchar_t *d, const wchar_t *s) { return wcscat(d, s); }
wchar_t *ios_wcschr(const wchar_t *s, unsigned c) { return wcschr(s, (wchar_t)c); }
int ios_wcscmp(const wchar_t *a, const wchar_t *b) { return wcscmp(a, b); }
wchar_t *ios_wcscpy(wchar_t *d, const wchar_t *s) { return wcscpy(d, s); }
size_t ios_wcslen(const wchar_t *s) { return wcslen(s); }
wchar_t *ios_wcsncpy(wchar_t *d, const wchar_t *s, size_t n) { return wcsncpy(d, s, n); }
wchar_t *ios_wcspbrk(const wchar_t *s, const wchar_t *set) { return wcspbrk(s, set); }
wchar_t *ios_wcsstr(const wchar_t *s, const wchar_t *f) { return wcsstr(s, f); }
