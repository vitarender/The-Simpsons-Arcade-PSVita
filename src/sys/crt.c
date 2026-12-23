/*
 * Core C runtime and allocator import adapters.
 */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <ctype.h>
#include <malloc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "imports.h"
#include "log.h"
#include "macho.h"

/* ---- memory ---- */

/* Zero-filled, as fresh pages handed out at startup. */
void *ios_malloc(size_t n)
{
	return calloc(1, n ? n : 1);
}

void *ios_new(size_t n)
{
	void *p = calloc(1, n ? n : 1);
	if (!p) {
		tlog("!! operator new(%u): out of memory", (unsigned)n);
		import_report();
		sceKernelExitProcess(1);
	}
	return p;
}

/*
 * free() as iOS's libmalloc does it for the game: the most recently freed
 * tiny (<= 496 bytes) and small (<= 127 KB) blocks are parked in a one-entry
 * "last free" slot per region (mag_last_free) and only released on the next
 * free of that region, so their bytes stay intact until then. newlib writes
 * its free-list links into the first 8 bytes at once instead.
 *
 * The game relies on it: sub_5867c builds the save key in a std::string and
 * returns the string's buffer after destroying it; sub_587e8 then copies the
 * key from that freed buffer. With newlib the first 8 characters became heap
 * pointers, a different key every run, and the next launch decrypted its own
 * save into garbage; clamp invalid lengths safely (
 * saw it: its heap keeps all metadata outside guest memory.
 */
static void *last_tiny, *last_small;

void ios_free(void *p)
{
	if (!p || p == last_tiny || p == last_small)
		return;   /* nothing, or a double free of a parked block */
	size_t n = malloc_usable_size(p);
	void **slot = n <= 496 ? &last_tiny : n <= 127 * 1024 ? &last_small : NULL;
	if (!slot) {
		free(p);
		return;
	}
	void *old = *slot;
	*slot = p;
	free(old);
}

/* ---- ctype (the iOS __tolower/__toupper take and return ints) ---- */

int ios_tolower(int c) { return c >= 0 && c < 256 ? tolower(c) : c; }
int ios_toupper(int c) { return c >= 0 && c < 256 ? toupper(c) : c; }

/* ---- random: iOS random() returns 0 .. 2^31-1 ---- */

int ios_random(void) { return rand() & 0x7fffffff; }
void ios_srandom(unsigned int seed) { srand(seed); }

/* ---- process ---- */

void ios_abort(void)
{
	tlog("!! the game called abort()");
	import_report();
	sceKernelExitProcess(1);
}

void ios_exit(int code)
{
	tlog("the game called exit(%d)", code);
	import_report();
	sceKernelExitProcess(code);
}


/* time_t is 32-bit on iOS armv7 */
int ios_time(void *out)
{
	int32_t now = (int32_t)time(NULL);
	if (out)
		memcpy(out, &now, 4);
	return now;
}

/* ---- C++ runtime ---- */

/* Destructors registered by the static initializers. iOS runs them at exit;
 * a game process never exits normally, so they are kept but not run. */
#define MAX_ATEXIT 256
static struct { void *fn, *arg; } atexits[MAX_ATEXIT];
static int natexit;

int ios_cxa_atexit(void *fn, void *arg, void *dso)
{
	(void)dso;
	if (natexit < MAX_ATEXIT) {
		atexits[natexit].fn = fn;
		atexits[natexit].arg = arg;
		natexit++;
	}
	return 0;
}

/* ARM C++ ABI guard: 32-bit, bit 0 = initialized. One thread runs the game's
 * initializers, so no lock is needed yet. */
int ios_guard_acquire(void *g) { return !(*(volatile uint32_t *)g & 1); }
void ios_guard_release(void *g) { *(volatile uint32_t *)g = 1; }
void ios_guard_abort(void *g) { (void)g; }

void ios_pure_virtual(void)
{
	tlog("!! pure virtual function called");
	import_report();
	sceKernelExitProcess(1);
}

void ios_stack_chk_fail(void)
{
	tlog("!! stack smashing detected (__stack_chk_fail)");
	import_report();
	sceKernelExitProcess(1);
}
