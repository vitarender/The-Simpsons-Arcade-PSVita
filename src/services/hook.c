/*
 * Native ARM/Thumb function hook trampoline helper.
 */
#include <kubridge.h>

#include <stdlib.h>
#include <string.h>

#include "imports.h"
#include "log.h"
#include "macho.h"
#include "objc.h"
#include "services.h"
#include "sys/hle_lock.h"

_Static_assert(__builtin_offsetof(svc_hook, resume) == 0, "the trampolines read svc_hook.resume at +0");
_Static_assert(__builtin_offsetof(svc_hook, tramp) == 4, "svc_hook_entry reads svc_hook.tramp at +4");
_Static_assert(sizeof(svc_regs) == 32, "svc_hook_entry pushes 8 words");

void svc_hook_entry(void);
void svc_hook_after_thunk(void);

/* ---- the shared assembly: entry and return ----------------------------------- */

__asm__("\t.pushsection .text.svc_hook, \"ax\", %progbits\n"
        "\t.syntax unified\n"
        "\t.arm\n"
        "\t.align 2\n"
        /* r12 = the svc_hook, r0-r3 = the arguments, lr = the return address */
        "\t.global svc_hook_entry\n"
        "\t.type svc_hook_entry, %function\n"
        "svc_hook_entry:\n"
        "\tpush\t{r0-r3}\n"                 /* svc_regs.r[0..3] */
        "\tpush\t{r4, r5, r12, lr}\n"       /* svc_regs.r4, r5, hook, lr */
        "\tmov\tr5, sp\n"                   /* the frame (callee-saved) */
        "\tbic\tr4, r5, #7\n"
        "\tmov\tsp, r4\n"
        "\tmov\tr0, r12\n"
        "\tmov\tr1, r5\n"
        "\tbl\tsvc_hook_before\n"           /* 1: answer at once */
        "\tmov\tsp, r5\n"
        "\tcmp\tr0, #0\n"
        "\tpop\t{r4, r5, r12, lr}\n"
        "\tpop\t{r0-r3}\n"
        "\tbxne\tlr\n"
        "\tldr\tr12, [r12, #4]\n"           /* svc_hook.tramp */
        "\tbx\tr12\n"
        "\t.size svc_hook_entry, . - svc_hook_entry\n"
        /* the hooked function returned here: r0:r1 its result */
        "\t.global svc_hook_after_thunk\n"
        "\t.type svc_hook_after_thunk, %function\n"
        "svc_hook_after_thunk:\n"
        "\tpush\t{r0, r1, r4, r5}\n"
        "\tmov\tr5, sp\n"
        "\tbic\tr4, r5, #7\n"
        "\tmov\tsp, r4\n"
        "\tmov\tr0, r5\n"                   /* res[0], res[1] */
        "\tbl\tsvc_hook_returned\n"         /* the real return address */
        "\tmov\tr12, r0\n"
        "\tmov\tsp, r5\n"
        "\tpop\t{r0, r1, r4, r5}\n"
        "\tbx\tr12\n"
        "\t.size svc_hook_after_thunk, . - svc_hook_after_thunk\n"
        "\t.popsection\n" SVC_ASM_MODE);

/* ---- the C side ---------------------------------------------------------------- */

#define MAX_PENDING 64

typedef struct {
	svc_hook *h;
	uint32_t lr;      /* the real return address */
	uint32_t sp;      /* sp at the call (and at the return) */
	uint32_t user;
} pending_return;

static pending_return pending[MAX_PENDING];
static int npending;

int svc_hook_before(svc_hook *h, svc_regs *f) __attribute__((used));
uint32_t svc_hook_returned(uint32_t *res) __attribute__((used));

int svc_hook_before(svc_hook *h, svc_regs *f)
{
	uint32_t user = 0;
	hle_enter();
	if (h->before && h->before(h, f, &user) == SVC_ANSWER) {
		hle_leave();
		return 1;
	}
	if (h->after) {
		if (npending == MAX_PENDING)
			objc_fatal("services: %d nested hooked calls (%s)", MAX_PENDING, h->name);
		pending_return *p = &pending[npending++];
		p->h = h;
		p->lr = f->lr;
		p->sp = (uint32_t)(uintptr_t)f + sizeof(*f);
		p->user = user;
		f->lr = (uint32_t)(uintptr_t)svc_hook_after_thunk;
	}
	hle_leave();
	return 0;
}

uint32_t svc_hook_returned(uint32_t *res)
{
	uint32_t sp = (uint32_t)(uintptr_t)res + 16;   /* the thunk pushed 4 words */
	hle_enter();
	while (npending && pending[npending - 1].sp < sp) {
		tlog("services: %s never returned normally (an exception?); its after hook is skipped",
		     pending[npending - 1].h->name);
		npending--;
	}
	if (!npending || pending[npending - 1].sp != sp)
		objc_fatal("services: a hooked function returned with sp 0x%08x and no matching call", (unsigned)sp);
	pending_return p = pending[--npending];
	p.h->after(p.h, res, p.user);
	hle_leave();
	return p.lr;
}

/* ---- installing ------------------------------------------------------------------ */

uint32_t svc_rt(uint32_t link) { return link + (uint32_t)g_image.slide; }

int svc_code_matches(uint32_t link, const char *hex)
{
	if (!g_image.text_start || svc_rt(link) < g_image.text_start || svc_rt(link) + 12 > g_image.text_end)
		return 0;
	const uint8_t *code = (const uint8_t *)(uintptr_t)svc_rt(link);
	for (int i = 0; i < 12; i++) {
		char byte[3] = { hex[2 * i], hex[2 * i + 1], 0 };
		if (!byte[0] || !byte[1])
			return 0;
		if (code[i] != (uint8_t)strtoul(byte, NULL, 16))
			return 0;
	}
	return 1;
}

int svc_hook_install(svc_hook *h)
{
	if (h->installed)
		return 0;
	uint32_t at = svc_rt(h->addr);
	if ((at & 3) || h->nreloc < 8) {
		tlog("services: cannot hook %s at 0x%x (not 4-byte aligned or too short)", h->name, (unsigned)h->addr);
		return -1;
	}
	h->tramp = (uint32_t)(uintptr_t)h->tramp_fn | 1;
	h->resume = (at + h->nreloc) | 1;
	/* ldr.w pc, [pc, #0] (Thumb-2: f8df f000) and the entry stub's address */
	const uint32_t patch[2] = { 0xf000f8dfu, (uint32_t)(uintptr_t)h->entry & ~1u };
	int r = kuKernelCpuUnrestrictedMemcpy((void *)(uintptr_t)at, patch, sizeof(patch));
	kuKernelFlushCaches((void *)(uintptr_t)at, sizeof(patch));
	if (r < 0 || memcmp((const void *)(uintptr_t)at, patch, sizeof(patch)) != 0) {
		tlog("services: patching %s at 0x%08x failed (0x%08x)", h->name, (unsigned)at, (unsigned)r);
		return -1;
	}
	h->installed = 1;
	return 0;
}

uint32_t svc_hook_call_original(svc_hook *h, const uint32_t *args, int n)
{
	uintptr_t fn = h->installed ? h->tramp : (svc_rt(h->addr) | 1);
	return (uint32_t)guest_call_n(fn, args, n);
}

/* ---- setup ------------------------------------------------------------------------- */

void services_image_loaded(void)
{
	static int done;
	if (done || !g_image.text_start)
		return;
	done = 1;
	simpsons_install();
}
