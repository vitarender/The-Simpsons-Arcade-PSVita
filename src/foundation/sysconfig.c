/*
 * SystemConfiguration SCNetworkReachability HLE stubs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "objc.h"

typedef struct {
	const char *kind;     /* "address" or "name" */
	char *what;
	uint32_t callout, info;
	int scheduled;
} reach_state;

static void reach_free(void *p)
{
	reach_state *st = p;
	free(st->what);
	free(st);
}

static reach_state *RS(id r) { return r && objc_is_kind(r, CLS("__SCNetworkReachability")) ? objc_state(r) : NULL; }

/* +1 */
static id reach_new(const char *kind, char *what)
{
	id r = objc_alloc(CLS("__SCNetworkReachability"));
	reach_state *st = calloc(1, sizeof(*st));
	st->kind = kind;
	st->what = what;
	objc_set_state(r, st, reach_free);
	return r;
}

/* sockaddr (BSD layout: sa_len, sa_family, data) -> text for -description */
static char *sockaddr_text(const uint8_t *p)
{
	char buf[32];
	if (p[1] == 2 && p[0] >= 8)   /* AF_INET */
		snprintf(buf, sizeof(buf), "%u.%u.%u.%u", p[4], p[5], p[6], p[7]);
	else
		snprintf(buf, sizeof(buf), "family %u", p[1]);
	return strdup(buf);
}

id reach_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	reach_state *st = RS(self);
	char buf[400];
	if (st)
		snprintf(buf, sizeof(buf), "<SCNetworkReachability 0x%x> {%s = %s, flags = 0x00000000, if_index = 0}",
		         (unsigned)self, st->kind, st->what ? st->what : "(null)");
	else
		snprintf(buf, sizeof(buf), "<SCNetworkReachability 0x%x> {, flags = 0x00000000, if_index = 0}", (unsigned)self);
	return nsstr(buf);
}

/* SCNetworkReachabilityCreateWithAddress(CFAllocatorRef, const struct sockaddr *) */
id hle_SCNetworkReachabilityCreateWithAddress(void *alloc, void *addr)
{
	(void)alloc;
	return addr ? reach_new("address", sockaddr_text(addr)) : 0;
}

/* SCNetworkReachabilityCreateWithName(CFAllocatorRef, const char *nodename) */
id hle_SCNetworkReachabilityCreateWithName(void *alloc, void *name)
{
	(void)alloc;
	return name ? reach_new("name", strdup(name)) : 0;
}

/* Boolean SCNetworkReachabilityGetFlags(target, SCNetworkReachabilityFlags *flags) */
unsigned char hle_SCNetworkReachabilityGetFlags(id target, void *flags)
{
	if (!RS(target) || !flags)
		return 0;
	uint32_t none = 0;
	memcpy(flags, &none, 4);
	return 1;
}

/* Boolean SCNetworkReachabilitySetCallback(target, callout, SCNetworkReachabilityContext *context):
 * the context is {version, info, retain, release, copyDescription} */
unsigned char hle_SCNetworkReachabilitySetCallback(id target, void *callout, void *context)
{
	reach_state *st = RS(target);
	if (!st)
		return 0;
	st->callout = (uint32_t)(uintptr_t)callout;
	st->info = 0;
	if (context)
		memcpy(&st->info, (const uint8_t *)context + 4, 4);
	return 1;
}

unsigned char hle_SCNetworkReachabilityScheduleWithRunLoop(id target, id run_loop, id mode)
{
	(void)run_loop;
	(void)mode;
	reach_state *st = RS(target);
	if (!st)
		return 0;
	st->scheduled++;
	return 1;
}

unsigned char hle_SCNetworkReachabilityUnscheduleFromRunLoop(id target, id run_loop, id mode)
{
	(void)run_loop;
	(void)mode;
	reach_state *st = RS(target);
	if (!st)
		return 0;
	if (st->scheduled > 0)
		st->scheduled--;
	return 1;
}
