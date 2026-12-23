/*
 * Shared declarations for services modules and native function hooks.
 */
#ifndef SERVICES_H
#define SERVICES_H

#include <stdint.h>

#include "objc.h"

/* ---- setup once the image is loaded -------------------------------------- */

/* Puts the game's changes (simpsons.c) on the loaded image. Idempotent.
 * main.c calls it right after objc_load_image(). */
void services_image_loaded(void);

/* simpsons.c (called by services_image_loaded): the debug switches */
void simpsons_install(void);

/* ---- logging and switches (misc.c) ---------------------------------------- */

/* One log line per (prefix, key): "prefix: message". */
void svc_note(const char *prefix, const char *key, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* A failing import's first call: "prefix: name -> value (not available in the port)". */
void svc_fail(const char *prefix, const char *name, int value);

/* Clear an out-pointer argument (CFErrorRef *, CFTypeRef *, ...) of `words` words. */
static inline void svc_clear_out(void *p, int words)
{
	uint32_t *w = p;
	for (int i = 0; w && i < words; i++)
		w[i] = 0;
}

/* ---- Foundation values (misc.c) ---------------------------------------------
 * Messages to Foundation classes. Results are autoreleased; 0 when the class or selector is missing. */
id svc_number_int(int v);                        /* NSNumber numberWithInt: */
id svc_number_ll(int64_t v);                     /* NSNumber numberWithLongLong: */
id svc_array(const id *objs, int n);             /* NSArray of objs */
/* The objects of an NSArray or NSSet: a malloc'ed array (free it) and their
 * number; NULL and 0 for nil or a non-collection. */
id *svc_items(id coll, int *count);
/* NSError domain/code with userInfo {NSLocalizedDescription: desc}; desc NULL: no userInfo. */
id svc_error(const char *domain, int code, const char *desc);

/* ---- hooks on the image's native functions (hook.c) -------------------------
 *
 * Since guest code runs natively on the CPU, a hooked
 * function's first instructions are replaced by `ldr.w pc, [pc, #0]` and the
 * address of a host stub (8 bytes; the function must start 4-byte aligned).
 * The stub saves r0-r3, r4 and lr, calls the C `before` handler, and either
 * answers at once (r0:r1 from the handler) or runs the original function
 * through a trampoline: the instructions the patch replaced, re-executed in
 * host code, and a jump back into the function after them. With an `after`
 * handler, lr is replaced by a host thunk that runs the handler when the
 * function returns, then returns to the real caller.
 *
 * SVC_HOOK_CODE emits the per-hook code (an ARM entry stub that loads the
 * hook into r12, and the Thumb trampoline). Its `relocated` instructions
 * must be the ones the patch covers (nreloc bytes, none PC-relative), as
 * the build's signature check guarantees.
 */

typedef struct svc_hook svc_hook;

/* The registers at the hooked function's entry, as the entry stub pushed
 * them (hook.c's svc_hook_entry): r4 is still the caller's r4, lr the return
 * address (runtime, Thumb bit set). A before handler may change r[0..3]: the
 * original function gets the changed arguments. */
typedef struct {
	uint32_t r4, r5, hook, lr;
	uint32_t r[4];
} svc_regs;

enum { SVC_RUN = 0, SVC_ANSWER = 1 };

/* SVC_ANSWER: return to the caller at once with r0:r1 = regs->r[0], r[1].
 * SVC_RUN: run the original function, then `after` when it is set; *user (0
 * on entry) is handed to `after`. */
typedef int (*svc_before_fn)(svc_hook *h, svc_regs *regs, uint32_t *user);
/* res[0], res[1]: the original function's r0:r1 (they may be changed). */
typedef void (*svc_after_fn)(svc_hook *h, uint32_t res[2], uint32_t user);

struct svc_hook {
	uint32_t resume;        /* +0, read by the trampoline: runtime address after the relocated code | 1 */
	uint32_t tramp;         /* +4, read by svc_hook_entry: the trampoline (Thumb) | 1 */
	uint32_t addr;          /* link address of the function (Thumb code, 4-byte aligned) */
	uint32_t nreloc;        /* bytes the trampoline re-executes (8 or 10) */
	const char *name;
	svc_before_fn before;
	svc_after_fn after;
	void (*entry)(void);    /* SVC_HOOK_CODE's ARM entry stub */
	void (*tramp_fn)(void); /* SVC_HOOK_CODE's trampoline */
	int installed;
};

/* Runtime address of a link address of the image. */
uint32_t svc_rt(uint32_t link);
/* 1 when the 12 bytes at a link address of the image are `hex` (24 digits). */
int svc_code_matches(uint32_t link, const char *hex);
/* Patch the function's entry (after a signature check by the caller). 0 or -1. */
int svc_hook_install(svc_hook *h);
/* Call the original function of an installed hook, bypassing the hook. */
uint32_t svc_hook_call_original(svc_hook *h, const uint32_t *args, int n);

/* The assembler mode the C compiler is in, restored after each asm block. */
#ifdef __thumb__
#define SVC_ASM_MODE "\t.thumb\n"
#else
#define SVC_ASM_MODE "\t.arm\n"
#endif

/* Declares var##_entry / var##_tramp and emits their code. `var` is the
 * (global) svc_hook the code belongs to; define it with
 * .entry = var##_entry, .tramp_fn = var##_tramp. The jump back keeps every
 * register and the flags: it puts the resume address below sp and pops it. */
#define SVC_HOOK_CODE(var, relocated)                                           \
	void var##_entry(void);                                                 \
	void var##_tramp(void);                                                 \
	__asm__("\t.pushsection .text." #var ", \"ax\", %progbits\n"            \
	        "\t.syntax unified\n"                                           \
	        "\t.arm\n"                                                      \
	        "\t.align 2\n"                                                  \
	        "\t.global " #var "_entry\n"                                    \
	        "\t.type " #var "_entry, %function\n"                           \
	        #var "_entry:\n"                                                \
	        "\tldr\tr12, =" #var "\n"                                       \
	        "\tb\tsvc_hook_entry\n"                                         \
	        "\t.ltorg\n"                                                    \
	        "\t.size " #var "_entry, . - " #var "_entry\n"                  \
	        "\t.thumb\n"                                                    \
	        "\t.align 2\n"                                                  \
	        "\t.global " #var "_tramp\n"                                    \
	        "\t.type " #var "_tramp, %function\n"                           \
	        "\t.thumb_func\n"                                               \
	        #var "_tramp:\n"                                                \
	        relocated                                                       \
	        "\tsub\tsp, sp, #8\n"                                           \
	        "\tstr\tr0, [sp]\n"                                             \
	        "\tldr\tr0, =" #var "\n"                                        \
	        "\tldr\tr0, [r0]\n"                                             \
	        "\tstr\tr0, [sp, #4]\n"                                         \
	        "\tpop\t{r0, pc}\n"                                             \
	        "\t.ltorg\n"                                                    \
	        "\t.size " #var "_tramp, . - " #var "_tramp\n"                  \
	        "\t.popsection\n" SVC_ASM_MODE)

#endif
