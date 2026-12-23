/*
 * GCC 4.2 SjLj C++ exception handling runtime.
 */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cxxabi.h"
#include "imports.h"
#include "log.h"
#include "macho.h"

typedef struct sjlj_fc {
	struct sjlj_fc *prev;
	int32_t call_site;
	uint32_t data[4];
	uint32_t personality;
	const uint8_t *lsda;
	uint32_t jbuf[5];
} sjlj_fc;

_Static_assert(__builtin_offsetof(sjlj_fc, jbuf) == 0x20, "the game's prologues put jbuf at +0x20");

/* _Unwind_Exception, then our __cxa_exception header in front of it and the
 * thrown object after both (the game only sees the object and the address of
 * the unwind header, which reaches its landing pads in data[0]) */
typedef struct {
	uint32_t class_lo, class_hi;   /* "GNUCC++\0" */
	uint32_t cleanup;
	uint32_t private_1;            /* 0: not a forced unwind */
	uintptr_t private_2;           /* the handler's function context (phase 1) */
	uint32_t pad;
} unwind_exception;

typedef struct cxa_exception {
	const void *type;              /* the thrown type's typeinfo */
	uint32_t destructor;           /* guest destructor of the thrown object, or 0 */
	struct cxa_exception *next;    /* the per-thread stack of caught exceptions */
	int handler_count;             /* < 0: rethrown */
	int handler_switch_value;
	const uint8_t *action_record, *lsda;
	int32_t landing_pad;           /* phase 1's result, for the handler frame */
	void *adjusted;                /* the object as the handler sees it */
	uint32_t pad[3];
	unwind_exception ue;
} cxa_exception;

_Static_assert(sizeof(cxa_exception) % 8 == 0, "the thrown object follows the header 8-byte aligned");

#define CLASS_LO 0x43554e47u   /* "GNUC" */
#define CLASS_HI 0x002b2b43u   /* "C++\0" */

enum { UA_SEARCH = 1, UA_CLEANUP = 2, UA_HANDLER_FRAME = 4 };
enum { URC_HANDLER_FOUND = 6, URC_INSTALL_CONTEXT = 7, URC_CONTINUE_UNWIND = 8 };

static cxa_exception *header_of(void *ue) { return (cxa_exception *)((uint8_t *)ue - __builtin_offsetof(cxa_exception, ue)); }
static void *object_of(cxa_exception *h) { return h + 1; }
static int is_ours(const unwind_exception *ue) { return ue->class_lo == CLASS_LO && ue->class_hi == CLASS_HI; }

/* ---- per-thread state: the context chain and the caught exceptions ---- */

typedef struct {
	SceUID thread;
	sjlj_fc *head;
	cxa_exception *caught;
	int uncaught;
} eh_thread;

#define MAX_THREADS 32
static eh_thread threads[MAX_THREADS];
static int last;

static eh_thread *self(void)
{
	SceUID me = sceKernelGetThreadId();
	int l = last;
	if (threads[l].thread == me)
		return &threads[l];
	for (int i = 0; i < MAX_THREADS; i++)
		if (threads[i].thread == me) {
			last = i;
			return &threads[i];
		}
	for (int i = 0; i < MAX_THREADS; i++)
		if (__sync_bool_compare_and_swap(&threads[i].thread, 0, me)) {
			last = i;
			return &threads[i];
		}
	cxx_terminate("more than 32 threads run C++ code with exception frames");
}

void ios_cxx_sjlj_register(sjlj_fc *fc)
{
	eh_thread *t = self();
	fc->prev = t->head;
	t->head = fc;
}

void ios_cxx_sjlj_unregister(sjlj_fc *fc) { self()->head = fc->prev; }

/* r7, sp and the dispatch label from the context's jbuf (ARM code: it loads sp) */
void sjlj_jump(sjlj_fc *fc) __attribute__((noreturn));
__asm__("\t.pushsection .text.sjlj_jump, \"ax\", %progbits\n"
        "\t.arm\n"
        "\t.align 2\n"
        "\t.global sjlj_jump\n"
        "\t.type sjlj_jump, %function\n"
        "sjlj_jump:\n"
        "\tldr r7, [r0, #0x20]\n"
        "\tldr sp, [r0, #0x28]\n"
        "\tldr r1, [r0, #0x24]\n"
        "\tbx r1\n"
        "\t.size sjlj_jump, . - sjlj_jump\n"
        "\t.popsection\n");

/* ---- the LSDA ------------------------------------------------------------------- */

static const uint8_t *uleb(const uint8_t *p, uint32_t *v)
{
	uint32_t r = 0;
	int shift = 0;
	uint8_t b;
	do {
		b = *p++;
		if (shift < 32)
			r |= (uint32_t)(b & 0x7f) << shift;
		shift += 7;
	} while (b & 0x80);
	*v = r;
	return p;
}

static const uint8_t *sleb(const uint8_t *p, int32_t *v)
{
	uint32_t r = 0;
	int shift = 0;
	uint8_t b;
	do {
		b = *p++;
		if (shift < 32)
			r |= (uint32_t)(b & 0x7f) << shift;
		shift += 7;
	} while (b & 0x80);
	if (shift < 32 && (b & 0x40))
		r |= ~0u << shift;
	*v = (int32_t)r;
	return p;
}

static int enc_size(uint8_t enc)
{
	switch (enc & 7) {
	case 2: return 2;
	case 4: return 8;
	default: return 4;   /* absptr, udata4, sdata4 */
	}
}

/* DW_EH_PE value at p: absptr, udata/sdata 2/4, uleb/sleb, + pcrel, indirect */
static const uint8_t *read_encoded(uint8_t enc, const uint8_t *p, uintptr_t *out)
{
	const uint8_t *start = p;
	uintptr_t v = 0;
	switch (enc & 0x0f) {
	case 0x00: { uint32_t w; memcpy(&w, p, 4); v = w; p += 4; break; }
	case 0x01: { uint32_t w; p = uleb(p, &w); v = w; break; }
	case 0x02: { uint16_t h; memcpy(&h, p, 2); v = h; p += 2; break; }
	case 0x03: { uint32_t w; memcpy(&w, p, 4); v = w; p += 4; break; }
	case 0x09: { int32_t s; p = sleb(p, &s); v = (uintptr_t)s; break; }
	case 0x0a: { int16_t h; memcpy(&h, p, 2); v = (uintptr_t)(int32_t)h; p += 2; break; }
	case 0x0b: { int32_t w; memcpy(&w, p, 4); v = (uintptr_t)w; p += 4; break; }
	default: cxx_terminate("unsupported DW_EH_PE encoding in an LSDA");
	}
	if (v) {
		if ((enc & 0x70) == 0x10)   /* pcrel */
			v += (uintptr_t)start;
		if (enc & 0x80)             /* indirect */
			memcpy(&v, (const void *)v, 4);
	}
	*out = v;
	return p;
}

typedef struct {
	uint8_t ttype_enc;
	const uint8_t *ttype;          /* end of the type table */
	const uint8_t *actions;
} lsda_info;

/* returns the start of the call-site table */
static const uint8_t *parse_lsda(const uint8_t *p, lsda_info *info)
{
	uintptr_t tmp;
	uint32_t len;
	uint8_t lpstart_enc = *p++;
	if (lpstart_enc != 0xff)
		p = read_encoded(lpstart_enc, p, &tmp);
	info->ttype_enc = *p++;
	info->ttype = NULL;
	if (info->ttype_enc != 0xff) {
		p = uleb(p, &len);
		info->ttype = p + len;
	}
	p++;   /* call-site encoding: SjLj tables are uleb128 whatever it says */
	p = uleb(p, &len);
	info->actions = p + len;
	return p;
}

static const void *ttype_entry(const lsda_info *info, int32_t i)
{
	uintptr_t ti;
	if (!info->ttype)
		cxx_terminate("a catch clause in an LSDA without a type table");
	read_encoded(info->ttype_enc, info->ttype - i * enc_size(info->ttype_enc), &ti);
	return (const void *)ti;
}

/* exception specification at filter < 0: is the thrown type allowed by it? */
static int spec_allows(const lsda_info *info, int32_t filter, const void *thrown, void *obj)
{
	const uint8_t *e = info->ttype - filter - 1;
	for (;;) {
		uint32_t i;
		e = uleb(e, &i);
		if (!i)
			return 0;
		void *adj = obj;
		if (cxx_catch_matches(ttype_entry(info, (int32_t)i), thrown, &adj))
			return 1;
	}
}

/* ---- the personality (__gxx_personality_sj0) ------------------------------------- */

static uintptr_t gxx_personality, objc_personality;

static int personality(int actions, unwind_exception *ue, sjlj_fc *fc)
{
	cxa_exception *xh = header_of(ue);
	if ((actions & UA_HANDLER_FRAME) && is_ours(ue)) {
		/* phase 2 at the handler found in phase 1: its saved results */
		fc->call_site = xh->landing_pad;
		fc->data[0] = (uint32_t)(uintptr_t)ue;
		fc->data[1] = (uint32_t)xh->handler_switch_value;
		return URC_INSTALL_CONTEXT;
	}
	if (!fc->lsda)
		return URC_CONTINUE_UNWIND;
	lsda_info info;
	const uint8_t *p = parse_lsda(fc->lsda, &info);
	int32_t ip = fc->call_site;
	if (ip < 0)
		return URC_CONTINUE_UNWIND;   /* no action at this call */
	if (ip == 0)
		cxx_terminate("exception thrown through a call that must not throw (call-site index 0)");
	uint32_t cs_lp = 0, cs_action = 0;
	while (ip--) {
		p = uleb(p, &cs_lp);
		p = uleb(p, &cs_action);
	}
	int32_t landing_pad = (int32_t)cs_lp;   /* the dispatch index the frame jumps on */
	const uint8_t *action = cs_action ? info.actions + cs_action - 1 : NULL;

	int found_handler = 0, saw_cleanup = !action;
	int32_t switch_value = 0;
	void *adjusted = is_ours(ue) ? object_of(xh) : NULL;
	while (action) {
		int32_t filter, disp;
		const uint8_t *q = sleb(action, &filter);
		sleb(q, &disp);
		if (filter == 0) {
			saw_cleanup = 1;
		} else if (filter > 0) {
			const void *catch_ti = ttype_entry(&info, filter);
			void *obj = adjusted;
			if (!catch_ti || (is_ours(ue) && cxx_catch_matches(catch_ti, xh->type, &obj))) {
				adjusted = obj;
				found_handler = 1;
				switch_value = filter;
				break;
			}
		} else if (!is_ours(ue) || !spec_allows(&info, filter, xh->type, adjusted)) {
			found_handler = 1;   /* violated exception specification: __cxa_call_unexpected */
			switch_value = filter;
			break;
		}
		if (!disp)
			break;
		action = q + disp;
	}

	if (actions & UA_SEARCH) {
		if (!found_handler)
			return URC_CONTINUE_UNWIND;
		if (is_ours(ue)) {
			xh->handler_switch_value = switch_value;
			xh->landing_pad = landing_pad;
			xh->adjusted = adjusted;
		}
		return URC_HANDLER_FOUND;
	}
	if (!found_handler && !saw_cleanup)
		return URC_CONTINUE_UNWIND;
	fc->call_site = landing_pad;
	fc->data[0] = (uint32_t)(uintptr_t)ue;
	fc->data[1] = (uint32_t)(found_handler ? switch_value : 0);
	return URC_INSTALL_CONTEXT;
}

static int call_personality(int actions, unwind_exception *ue, sjlj_fc *fc)
{
	if (!fc->personality)
		return URC_CONTINUE_UNWIND;
	if (fc->personality != gxx_personality && fc->personality != objc_personality) {
		static int warned;
		if (!warned++)
			tlog("!! sjlj: a frame with an unknown personality 0x%08x (handled as C++)", (unsigned)fc->personality);
	}
	return personality(actions, ue, fc);
}

/* ---- the unwinder (libgcc unwind-sjlj.c) ------------------------------------------ */

static void phase2(unwind_exception *ue) __attribute__((noreturn));
static void phase2(unwind_exception *ue)
{
	eh_thread *t = self();
	for (sjlj_fc *fc = t->head; fc; fc = fc->prev) {
		int handler = (uintptr_t)fc == ue->private_2 ? UA_HANDLER_FRAME : 0;
		if (call_personality(UA_CLEANUP | handler, ue, fc) == URC_INSTALL_CONTEXT) {
			t->head = fc;   /* the frames above it are gone */
			sjlj_jump(fc);
		}
		if (handler)
			cxx_terminate("the handler frame found by the search phase did not take the exception");
	}
	cxx_terminate("no frame took the exception in the cleanup phase");
}

/* returns only when no frame handles the exception (_URC_END_OF_STACK) */
static void raise_exception(unwind_exception *ue)
{
	for (sjlj_fc *fc = self()->head; fc; fc = fc->prev)
		if (call_personality(UA_SEARCH, ue, fc) == URC_HANDLER_FOUND) {
			ue->private_1 = 0;
			ue->private_2 = (uintptr_t)fc;
			phase2(ue);
		}
}

/* _Unwind_SjLj_Resume: the end of a cleanup landing pad (the frame set its
 * call_site to a call with no action, so the walk goes on past it) */
void ios_cxx_sjlj_resume(void *ue)
{
	phase2(ue);
}

/* ---- __cxa_* ---------------------------------------------------------------------- */

void *ios_cxx_allocate_exception(size_t size)
{
	cxa_exception *h = calloc(1, sizeof(*h) + size);
	if (!h)
		cxx_terminate("out of memory for an exception object");
	return object_of(h);
}

static void free_exception(cxa_exception *h)
{
	if (h->destructor)
		GUEST_CALL(h->destructor, (uint32_t)(uintptr_t)object_of(h));
	free(h);
}

/* __cxa_free_exception: an object __cxa_allocate_exception made that is never
 * thrown (its constructor threw); no destructor runs */
void ios_cxx_free_exception(void *obj)
{
	if (obj)
		free((cxa_exception *)obj - 1);
}

void ios_cxx_throw(void *obj, const void *type, uint32_t destructor)
{
	cxa_exception *h = (cxa_exception *)obj - 1;
	h->type = type;
	h->destructor = destructor;
	h->ue.class_lo = CLASS_LO;
	h->ue.class_hi = CLASS_HI;
	self()->uncaught++;
	raise_exception(&h->ue);
	char why[160];
	snprintf(why, sizeof(why), "uncaught C++ exception of type %s", cxx_typeinfo_name(type));
	cxx_terminate(why);
}

void *ios_cxx_begin_catch(void *ue_)
{
	unwind_exception *ue = ue_;
	if (!is_ours(ue))
		cxx_terminate("a foreign exception reached a C++ catch");
	cxa_exception *h = header_of(ue);
	eh_thread *t = self();
	h->handler_count = h->handler_count < 0 ? -h->handler_count + 1 : h->handler_count + 1;
	if (t->caught != h) {
		h->next = t->caught;
		t->caught = h;
	}
	t->uncaught--;
	return h->adjusted;
}

void ios_cxx_end_catch(void)
{
	eh_thread *t = self();
	cxa_exception *h = t->caught;
	if (!h)
		return;
	if (h->handler_count < 0) {
		/* rethrown: still alive, only leaves the caught stack */
		if (++h->handler_count == 0)
			t->caught = h->next;
	} else if (--h->handler_count == 0) {
		t->caught = h->next;
		free_exception(h);
	}
}

void ios_cxx_rethrow(void)
{
	eh_thread *t = self();
	cxa_exception *h = t->caught;
	if (!h)
		cxx_terminate("throw; with no exception being handled");
	h->handler_count = -h->handler_count;
	t->uncaught++;
	raise_exception(&h->ue);
	char why[160];
	snprintf(why, sizeof(why), "uncaught rethrown C++ exception of type %s", cxx_typeinfo_name(h->type));
	cxx_terminate(why);
}

void ios_cxx_call_unexpected(void *ue)
{
	char why[160];
	snprintf(why, sizeof(why), "C++ exception of type %s violates an exception specification (std::unexpected)",
	         is_ours(ue) ? cxx_typeinfo_name(header_of(ue)->type) : "(foreign)");
	cxx_terminate(why);
}

/* the guest never calls the personality itself (its frames only store the address) */
void ios_cxx_personality_called(void) { cxx_terminate("__gxx_personality_sj0 called by the game"); }

void cxx_terminate(const char *why)
{
	tlog("!! std::terminate: %s", why);
	/* the game's return addresses on this thread's stack: who got here */
	volatile uint32_t here = 0;
	const uint32_t *sp = (const uint32_t *)(uintptr_t)&here;
	char where[96];
	for (int i = 0, shown = 0; i < 1024 && shown < 12; i++) {
		uint32_t v = sp[i];
		if (v >= g_image.text_start && v < g_image.text_end) {
			tlog("   [sp+%03x] %s", i * 4, macho_describe(v, where, sizeof(where)));
			shown++;
		}
	}
	import_report();
	sceKernelExitProcess(1);
	for (;;)
		;
}

void cxx_sjlj_init(void)
{
	gxx_personality = import_lookup("___gxx_personality_sj0");
	objc_personality = import_lookup("___objc_personality_v0");
}
