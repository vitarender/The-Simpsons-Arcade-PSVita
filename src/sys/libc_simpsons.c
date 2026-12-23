/*
 * Imports of simpsons3_iphone_en that the earlier ports did not have
 * (sys/libc_simpsons.def):
 *
 *   libgcc_s     Apple's VFP helpers (__adddf3vfp, __fixdfsivfp, ...): the
 *                game's armv6 code calls one for every double operation and
 *                float/int conversion. They take and return their values in
 *                core registers like any AAPCS softfp function, so the import
 *                is bound straight to an ARM-mode host function (an X line):
 *                no import adapter, no HLE lock, as cheap as on iOS
 *   libSystem    arc4random, round, flockfile / funlockfile, OSAtomicAdd32
 *   libstdc++    std::cout and the operator<< the game logs with (lines to
 *                the log), std::runtime_error, __cxa_bad_cast
 *   OpenAL       alGetProcAddress (Apple's alBufferDataStatic), alSourcefv,
 *                alSourceRewind
 *   OpenGL ES    the 16.16 fixed-point entry points the game uses
 *                (glClearColorx, glColor4x, glTexEnvx, glFogx), glIsTexture
 *   libobjc      _objc_empty_vtable
 *   classes      NSRecursiveLock (moregames' Lock), NSAssertionHandler,
 *                NSKeyedArchiver / NSKeyedUnarchiver (moregames' product
 *                list: nothing is archived), MPMusicPlayerController (no iPod
 *                music player), MPMediaPickerController (no music library)
 */
#include <psp2/kernel/rng.h>
#include <psp2/kernel/threadmgr.h>

#include <malloc.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gl/gles.h"
#include "log.h"
#include "objc.h"
#include "sys/cxxabi.h"
#include "sys/hle_lock.h"

/* ---- libgcc's VFP helpers (bound straight to these ARM functions) --------------------- */

#define VFP __attribute__((target("arm"), used))

VFP double ios_adddf3vfp(double a, double b) { return a + b; }
VFP double ios_muldf3vfp(double a, double b) { return a * b; }
/* comparisons: 1 when the relation holds (0 when either is a NaN), but ne: 1 for a NaN */
VFP int ios_eqdf2vfp(double a, double b) { return a == b; }
VFP int ios_gedf2vfp(double a, double b) { return a >= b; }
VFP int ios_ledf2vfp(double a, double b) { return a <= b; }
VFP int ios_ltdf2vfp(double a, double b) { return a < b; }
VFP int ios_unorddf2vfp(double a, double b) { return isnan(a) || isnan(b); }
VFP int ios_gesf2vfp(float a, float b) { return a >= b; }
VFP int ios_gtsf2vfp(float a, float b) { return a > b; }
VFP int ios_lesf2vfp(float a, float b) { return a <= b; }
VFP int ios_ltsf2vfp(float a, float b) { return a < b; }
VFP int ios_nesf2vfp(float a, float b) { return !(a == b); }
VFP int ios_unordsf2vfp(float a, float b) { return isnan(a) || isnan(b); }
/* conversions: vcvt (round toward zero, saturating, as on iOS) */
VFP int ios_fixdfsivfp(double a) { return (int)a; }
VFP int ios_fixsfsivfp(float a) { return (int)a; }
VFP unsigned int ios_fixunsdfsivfp(double a) { return (unsigned int)a; }
VFP unsigned int ios_fixunssfsivfp(float a) { return (unsigned int)a; }
VFP double ios_floatsidfvfp(int a) { return a; }
VFP float ios_floatsisfvfp(int a) { return (float)a; }
VFP double ios_floatunssidfvfp(unsigned int a) { return a; }

/* ---- libSystem ------------------------------------------------------------------------- */

unsigned int ios_arc4random(void)
{
	unsigned int v = 0;
	sceKernelGetRandomNumber(&v, sizeof(v));
	return v;
}

/* the game's streams are not shared between threads */
void ios_flockfile(void *fp) { (void)fp; }
void ios_funlockfile(void *fp) { (void)fp; }

/* ---- OpenGL ES fixed point ------------------------------------------------------------- */

void hle_glColor4f(float r, float g, float b, float a);
void hle_glClearColor(float r, float g, float b, float a);
void hle_glTexEnvf(unsigned target, unsigned pname, float param);
void hle_glTexEnvi(unsigned int target, unsigned int pname, int param);
void hle_glFogf(unsigned pname, float param);

static float fx(int v) { return (float)v / 65536.0f; }

void hle_glClearColorx(int r, int g, int b, int a) { hle_glClearColor(fx(r), fx(g), fx(b), fx(a)); }
void hle_glColor4x(int r, int g, int b, int a) { hle_glColor4f(fx(r), fx(g), fx(b), fx(a)); }

/* GL ES 1.1: an enum-valued parameter goes through the fixed-point call unchanged;
 * only GL_RGB_SCALE and GL_ALPHA_SCALE are numbers */
void hle_glTexEnvx(unsigned int target, unsigned int pname, int param)
{
	if (pname == 0x8573 || pname == 0x0d1c)
		hle_glTexEnvf(target, pname, fx(param));
	else
		hle_glTexEnvi(target, pname, param);
}

/* GL_FOG_MODE takes an enum, the others (density, start, end) numbers */
void hle_glFogx(unsigned int pname, int param)
{
	hle_glFogf(pname, pname == 0x0b65 ? (float)param : fx(param));
}

unsigned char hle_glIsTexture(unsigned int tex) { return gles_is_texture(tex); }

void hle_glCompressedTexSubImage2D(void)
{
	objc_warn_once("gl.ctsi", "gl: glCompressedTexSubImage2D (not supported)");
}

/* ---- OpenAL: Apple's extensions and the vector setters -------------------------------- */

void hle_alBufferData(unsigned int name, int format, void *data, int size, int freq);   /* audio/openal.c */
void hle_alSourcef(unsigned int name, int p, float v);
void hle_alSource3f(unsigned int name, int p, float x, float y, float z);

/* midp::PlayerIPhoneOpenAL::createShared gets alBufferDataStatic and
 * alcMacOSXMixerOutputRate from alGetProcAddress and calls them directly
 * (SharedALBuffer::realize, 0x24084, without a NULL check): host functions
 * with the AAPCS registers, taking the HLE lock as an import adapter would.
 * The static buffer is copied like alBufferData's (the game keeps its PCM
 * anyway). */
static void al_buffer_data_static(unsigned int name, int format, void *data, int size, int freq)
{
	hle_enter();
	hle_alBufferData(name, format, data, size, freq);
	hle_leave();
}

static void alc_mixer_output_rate(double rate) { (void)rate; }   /* the mixer's rate is fixed */

void *hle_alGetProcAddress(void *name)
{
	const char *n = name;
	if (n && !strcmp(n, "alBufferDataStatic"))
		return (void *)al_buffer_data_static;
	if (n && !strcmp(n, "alcMacOSXMixerOutputRate"))
		return (void *)alc_mixer_output_rate;
	tlog("al: alGetProcAddress(\"%s\"): none", n ? n : "(null)");
	return NULL;
}

/* AL_POSITION / AL_VELOCITY / AL_DIRECTION take three floats, the rest one */
void hle_alSourcefv(unsigned int name, int p, void *v)
{
	const float *f = v;
	if (!f)
		return;
	if (p == 0x1004 || p == 0x1006 || p == 0x1005)
		hle_alSource3f(name, p, f[0], f[1], f[2]);
	else
		hle_alSourcef(name, p, f[0]);
}

/* ---- libstdc++: std::cout, runtime_error, bad_cast ------------------------------------- */

/* std::cout as std::clog is laid out (libstdcxx.c): the operators below never look
 * inside it, they only collect text into lines for the log */
uint32_t cxx_cout[64], cxx_cout_vtable[8];
static char cout_line[256];
static int cout_len;

static void cout_put(const char *s)
{
	for (; *s; s++) {
		if (*s == '\n' || cout_len == (int)sizeof(cout_line) - 1) {
			cout_line[cout_len] = 0;
			tlog("game: %s", cout_line);
			cout_len = 0;
			if (*s == '\n')
				continue;
		}
		cout_line[cout_len++] = *s;
	}
}

void *ios_ostream_put_int(void *os, int v)
{
	char b[16];
	snprintf(b, sizeof(b), "%d", v);
	cout_put(b);
	return os;
}

void *ios_ostream_put_uint(void *os, unsigned int v)
{
	char b[16];
	snprintf(b, sizeof(b), "%u", v);
	cout_put(b);
	return os;
}

void *ios_ostream_put_cstr(void *os, const char *s)
{
	cout_put(s ? s : "(null)");
	return os;
}

/* std::runtime_error: { vptr, std::string (one COW pointer) }. Thrown by
 * BoxAllocator::alloc when its pool is full; its what() is the message. */
uint32_t cxx_runtime_error_typeinfo[2];
static uint32_t runtime_error_vtable[6];
static const char runtime_error_name[] = "St13runtime_error";

void *ios_ss_ctor_copy(void *s, const void *from);   /* libstdcxx.c */
void *ios_ss_dtor(void *s);

void *ios_runtime_error_ctor(uint32_t *self, const void *msg)
{
	self[0] = (uint32_t)(uintptr_t)&runtime_error_vtable[2];
	ios_ss_ctor_copy(&self[1], msg);
	const char *text = (const char *)(uintptr_t)self[1];
	tlog("libstdc++: runtime_error(\"%s\")", text ? text : "");
	return self;
}

void *ios_runtime_error_dtor(uint32_t *self)
{
	ios_ss_dtor(&self[1]);
	return self;
}

void ios_cxx_bad_cast(void) { cxx_terminate("std::bad_cast"); }

/* ---- Objective-C ------------------------------------------------------------------------ */

uint32_t ios_UIApplicationLaunchOptionsRemoteNotificationKey;

/* NSRecursiveLock: a recursive LwMutex in the object's HLE state. lock / unlock /
 * tryLock run without the HLE lock (nolock), as a thread may wait here while the
 * owner calls into the HLE. */
static void lock_free(void *st)
{
	sceKernelDeleteLwMutex(st);
	free(st);
}

static SceKernelLwMutexWork *lock_of(id self)
{
	SceKernelLwMutexWork *m = objc_state(self);
	if (!m)
		objc_fatal("NSRecursiveLock 0x%08x used before -init", (unsigned)self);
	return m;
}

id rlock_m_init(id self, SEL _cmd)
{
	(void)_cmd;
	SceKernelLwMutexWork *m = memalign(8, sizeof(*m));
	if (!m || sceKernelCreateLwMutex(m, "NSRecursiveLock", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL) < 0)
		objc_fatal("NSRecursiveLock: no mutex");
	objc_set_state(self, m, lock_free);
	return self;
}

void rlock_m_lock(id self, SEL _cmd)
{
	(void)_cmd;
	sceKernelLockLwMutex(lock_of(self), 1, NULL);
}

void rlock_m_unlock(id self, SEL _cmd)
{
	(void)_cmd;
	sceKernelUnlockLwMutex(lock_of(self), 1);
}

signed char rlock_m_try_lock(id self, SEL _cmd)
{
	(void)_cmd;
	return sceKernelTryLockLwMutex(lock_of(self), 1) >= 0;
}

/* NSAssertionHandler: the game's SBJSON asserts; a failure is logged, as a
 * release build of the game would go on */
id assert_c_current_handler(id self, SEL _cmd)
{
	(void)_cmd;
	static id handler;
	if (!handler) {
		handler = MSG(objc_alloc(self), S("init"));
		objc_make_immortal(handler);
	}
	return handler;
}

void assert_m_failure_in_method(id self, SEL _cmd, SEL sel, id obj, id file, int line, id desc, const uint32_t *va)
{
	(void)self;
	(void)_cmd;
	(void)obj;
	(void)va;
	const char *f = file ? nsstr_utf8(file) : NULL, *d = desc ? nsstr_utf8(desc) : NULL;
	tlog("objc: assertion failed in %s (%s:%d): %s", sel_name(sel), f ? f : "?", line, d ? d : "");
}

/* nothing is archived: moregames finds no saved product list */
id archiver_c_data_with_root(id self, SEL _cmd, id root)
{
	(void)self;
	(void)_cmd;
	(void)root;
	objc_warn_once("objc.archive", "objc: +[NSKeyedArchiver archivedDataWithRootObject:] (nothing archived)");
	return 0;
}

id unarchiver_c_object_with_data(id self, SEL _cmd, id data)
{
	(void)self;
	(void)_cmd;
	(void)data;
	return 0;
}

/* no iPod music player: midp::RuntimeIPhone::isOtherAudioPlaying then asks the
 * audio session (no other audio) */
id mpmusic_c_ipod_player(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return 0;
}

/* no music library to pick from */
id mppicker_m_init_with_types(id self, SEL _cmd, unsigned int types)
{
	(void)_cmd;
	(void)types;
	objc_warn_once("objc.picker", "objc: MPMediaPickerController (no music library on the Vita)");
	objc_release(self);
	return 0;
}

/* ---- setup ------------------------------------------------------------------------------ */

void libc_simpsons_init(void)
{
	cxx_cout_vtable[0] = 4;   /* vptr[-3]: where basic_ios starts, as for std::clog */
	cxx_cout[0] = (uint32_t)(uintptr_t)&cxx_cout_vtable[3];
	cxx_runtime_error_typeinfo[0] = (uint32_t)(uintptr_t)&cxx_vt_class_type_info[2];
	cxx_runtime_error_typeinfo[1] = (uint32_t)(uintptr_t)runtime_error_name;
	runtime_error_vtable[1] = (uint32_t)(uintptr_t)cxx_runtime_error_typeinfo;
	ios_UIApplicationLaunchOptionsRemoteNotificationKey = nsstr_const("UIApplicationLaunchOptionsRemoteNotificationKey");
}
