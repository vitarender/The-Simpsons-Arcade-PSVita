/*
 * Additional Darwin libc import adapters.
 */
#include <psp2/kernel/processmgr.h>

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cg/cg.h"
#include "log.h"
#include "objc.h"

/* ---- libgcc VFP helpers ---- */

float ios_addsf3vfp(float a, float b) { return a + b; }
float ios_subsf3vfp(float a, float b) { return a - b; }
float ios_mulsf3vfp(float a, float b) { return a * b; }
float ios_divsf3vfp(float a, float b) { return a / b; }
double ios_divdf3vfp(double a, double b) { return a / b; }
int ios_eqsf2vfp(float a, float b) { return a == b; }   /* compiler-rt: nonzero when equal */
double ios_extendsfdf2vfp(float a) { return a; }
float ios_truncdfsf2vfp(double a) { return (float)a; }

/* ---- libc ---- */

float ios_sqrtf(float x) { return sqrtf(x); }
char *ios_strncat(char *d, const char *s, size_t n) { return strncat(d, s, n); }
long ios_strtol(const char *s, char **end, int base) { return strtol(s, end, base); }

/* ---- pthread scheduling ---- */

int ios_pthread_getschedparam(uint32_t thread, int *policy, int *param)
{
	(void)thread;
	if (policy)
		*policy = 1;        /* SCHED_OTHER on Darwin */
	if (param)
		param[0] = 31;      /* sched_priority: the default */
	return 0;
}

int ios_pthread_setschedparam(uint32_t thread, int policy, const int *param)
{
	(void)thread;
	(void)policy;
	(void)param;
	return 0;
}

/* ---- sqlite3 stubs ---- */

enum { SQLITE_ERROR = 1, SQLITE_MISUSE = 21, SQLITE_CANTOPEN = 14 };

int ios_sqlite3_open(const char *name, uint32_t *db)
{
	(void)name;
	if (db)
		*db = 0;
	objc_warn_once("sqlite", "sqlite3_open: sqlite3 not implemented");
	return SQLITE_CANTOPEN;
}

int ios_sqlite3_error(void) { return SQLITE_MISUSE; }
int ios_sqlite3_zero(void) { return 0; }
const char *ios_sqlite3_errmsg(void) { return "no database in the port"; }

/* ---- CommonCrypto (clSnsCrypto) ---- */

int ios_CCCrypt(void)
{
	objc_warn_once("cccrypt", "CCCrypt: not available in the port (SNS tokens)");
	return -4300;          /* kCCParamError */
}

/* ---- C++ ---- */

void ios_cxa_bad_typeid(void)
{
	tlog("!! __cxa_bad_typeid");
	abort();
}

/* ---- CoreFoundation, CoreGraphics, QuartzCore, UIKit ---- */

void ios_CFArrayRemoveAllValues(id array)
{
	if (array)
		MSG(array, S("removeAllObjects"));
}

void ios_CGContextSetRGBFillColor(id c, float r, float g, float b, float a) { cg_set_fill_rgba(c, r, g, b, a); }

float ios_CGRectGetMaxY(CGRect r) { return r.size.height < 0 ? r.origin.y : r.origin.y + r.size.height; }

double ios_CACurrentMediaTime(void) { return sceKernelGetProcessTimeWide() / 1e6; }

/* UIRectFill: the current UIGraphics context's fill color over r */
void ios_UIRectFill(CGRect r)
{
	id c = uigraphics_current();
	if (c)
		hle_CGContextFillRect(c, r);
}

/* NSHTTPCookieValue (X line) */
uint32_t hle_NSHTTPCookieValue;

void libc_dr_init(void) { hle_NSHTTPCookieValue = nsstr_const("Value"); }
