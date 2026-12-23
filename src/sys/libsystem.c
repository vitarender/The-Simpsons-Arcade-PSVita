/*
 * libSystem.B.dylib core import adapters.
 */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <math.h>
#include <stdint.h>
#include <string.h>
#include <sys/time.h>

#include "imports.h"
#include "log.h"

static void fatal(const char *what)
{
	tlog("!! %s", what);
	import_report();
	sceKernelExitProcess(1);
}

/* ---- ctype: Darwin masks and the FreeBSD/Darwin C-locale table ---- */

enum {
	CT_A = 0x100, CT_C = 0x200, CT_D = 0x400, CT_G = 0x800, CT_L = 0x1000, CT_P = 0x2000, CT_S = 0x4000,
	CT_U = 0x8000, CT_X = 0x10000, CT_B = 0x20000, CT_R = 0x40000, CT_SW1 = 0x40000000,
};

/* _RuneLocale: magic[8], encoding[32], sgetrune, sputrune, invalid_rune,
 * runetype[256] @52, maplower[256] @1076, mapupper[256] @2100, then the
 * extended ranges and char classes: 3164 bytes */
uint32_t ios_rune_locale[3164 / 4];
static uint32_t runetype[256];

static void build_runes(void)
{
	for (int c = 0; c < 128; c++) {
		uint32_t f = 0;
		if (c < 0x20 || c == 0x7f)
			f = CT_C;
		if (c == 9)
			f |= CT_S | CT_B;
		if (c >= 10 && c <= 13)
			f |= CT_S;
		if (c == 0x20)
			f = CT_S | CT_B | CT_R | CT_SW1;
		else if (c > 0x20 && c < 0x7f) {
			f = CT_R | CT_G | CT_SW1;
			if (c >= '0' && c <= '9')
				f |= CT_D | CT_X | (uint32_t)(c - '0');
			else if (c >= 'A' && c <= 'Z') {
				f |= CT_U | CT_A;
				if (c <= 'F')
					f |= CT_X | (uint32_t)(c - 'A' + 10);
			} else if (c >= 'a' && c <= 'z') {
				f |= CT_L | CT_A;
				if (c <= 'f')
					f |= CT_X | (uint32_t)(c - 'a' + 10);
			} else
				f |= CT_P;
		}
		runetype[c] = f;
	}
	uint8_t *r = (uint8_t *)ios_rune_locale;
	memcpy(r, "RuneMagA", 8);
	memcpy(r + 8, "NONE", 4);
	ios_rune_locale[48 / 4] = 0xfffd;
	for (int c = 0; c < 256; c++) {
		ios_rune_locale[52 / 4 + c] = runetype[c];
		ios_rune_locale[1076 / 4 + c] = c >= 'A' && c <= 'Z' ? (uint32_t)c + 32 : (uint32_t)c;
		ios_rune_locale[2100 / 4 + c] = c >= 'a' && c <= 'z' ? (uint32_t)c - 32 : (uint32_t)c;
	}
}

unsigned int ios_maskrune(int c, unsigned int mask) { return c >= 0 && c < 256 ? runetype[c] & mask : 0; }

/* ---- compiler-rt: division by zero gives 0, as on the A6's sdiv/udiv ---- */

int ios_divsi3(int a, int b) { return b ? (b == -1 ? (int)(0u - (unsigned)a) : a / b) : 0; }
int ios_modsi3(int a, int b) { return b ? (b == -1 ? 0 : a % b) : 0; }
unsigned int ios_udivsi3(unsigned int a, unsigned int b) { return b ? a / b : 0; }
unsigned int ios_umodsi3(unsigned int a, unsigned int b) { return b ? a % b : 0; }
int64_t ios_divdi3(int64_t a, int64_t b) { return b ? (b == -1 ? (int64_t)(0ull - (uint64_t)a) : a / b) : 0; }
uint64_t ios_udivdi3(uint64_t a, uint64_t b) { return b ? a / b : 0; }
uint64_t ios_umoddi3(uint64_t a, uint64_t b) { return b ? a % b : 0; }

/* double -> int64 toward zero; NaN gives 0, out of range saturates */
int64_t ios_fixdfdi(double x)
{
	if (isnan(x))
		return 0;
	if (x >= 9223372036854775808.0)
		return INT64_MAX;
	if (x <= -9223372036854775808.0)
		return INT64_MIN;
	return (int64_t)x;
}

double ios_floatdidf(int64_t v) { return (double)v; }
double ios_floatundidf(uint64_t v) { return (double)v; }

/* uint64 -> float with one rounding: round to odd at 53 bits, then to float */
float ios_floatundisf(uint64_t v)
{
	if (v < (1ull << 53))
		return (float)(double)v;
	int shift = 64 - __builtin_clzll(v) - 53;
	uint64_t q = v >> shift;
	if (v & ((1ull << shift) - 1))
		q |= 1;
	return (float)ldexp((double)q, shift);
}

/* struct __double2 { double sin, cos; } through the hidden pointer (4-byte aligned) */
void ios_sincos_stret(void *out, double x)
{
	double sc[2] = { sin(x), cos(x) };
	memcpy(out, sc, sizeof(sc));
}

/* ---- memory / strings that newlib lacks ---- */

void ios_memset_pattern16(void *dst, const void *pattern, size_t n)
{
	uint8_t *d = dst;
	const uint8_t *p = pattern;
	for (size_t i = 0; i < n; i++)
		d[i] = p[i & 15];
}

void *ios_strnstr(const char *s, const char *find, size_t slen)
{
	size_t n = strlen(find);
	if (!n)
		return (void *)s;
	for (size_t i = 0; i + n <= slen && s[i]; i++)
		if (s[i] == find[0] && strncmp(s + i, find, n) == 0)
			return (void *)(s + i);
	return NULL;
}

/* ---- process ---- */

void ios_assert_rtn(const char *fn, const char *file, int line, const char *expr)
{
	tlog("!! Assertion failed: (%s), function %s, file %s, line %d.", expr ? expr : "?", fn ? fn : "?",
	     file ? file : "?", line);
	import_report();
	sceKernelExitProcess(134);
}


int ios_zero(void) { return 0; }

/* ---- SjLj exception frames: a list through fc->prev (offset 0) ---- */

static uint32_t sjlj_head;
void ios_sjlj_register(void *fc)
{
	memcpy(fc, &sjlj_head, 4);
	sjlj_head = (uint32_t)(uintptr_t)fc;
}
void ios_sjlj_unregister(void *fc) { memcpy(&sjlj_head, fc, 4); }
void ios_sjlj_resume(void *exc)
{
	(void)exc;
	fatal("C++ exception unwinding (_Unwind_SjLj_Resume): unexpected C++ exception");
}

/* ---- dispatch_once(predicate, block): the block's invoke is at +12 ---- */

void ios_dispatch_once(void *pred, void *block)
{
	int32_t v;
	memcpy(&v, pred, 4);
	if (v == -1)
		return;
	v = -1;
	memcpy(pred, &v, 4);
	uint32_t invoke;
	memcpy(&invoke, (uint8_t *)block + 12, 4);
	GUEST_CALL(invoke, (uint32_t)(uintptr_t)block);
}

/* ---- CoreFoundation clock: seconds since 2001-01-01 00:00 UTC ---- */

double ios_cfabsolute_time(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (double)tv.tv_sec - 978307200.0 + tv.tv_usec / 1e6;
}

void libsystem_init(void)
{
	build_runes();
}
