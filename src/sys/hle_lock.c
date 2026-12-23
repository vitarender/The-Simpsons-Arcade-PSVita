/*
 * The HLE lock (hle_lock.h): a lightweight mutex tracking owner and nesting
 * depth so the lock can be released completely around guest code and blocking
 * calls.
 */
#include <psp2/kernel/threadmgr.h>

#include "hle_lock.h"

static SceKernelLwMutexWork lock_work __attribute__((aligned(8)));
static volatile SceUID owner;
static int depth;
static int ready;

void hle_lock_init(void)
{
	if (ready)
		return;
	sceKernelCreateLwMutex(&lock_work, "hle_lock", 0, 0, NULL);
	ready = 1;
}

void hle_enter(void)
{
	if (!ready)
		return;
	SceUID me = sceKernelGetThreadId();
	if (owner == me) {
		depth++;
		return;
	}
	sceKernelLockLwMutex(&lock_work, 1, NULL);
	owner = me;
	depth = 1;
}

void hle_leave(void)
{
	if (!ready || owner != sceKernelGetThreadId())
		return;
	if (--depth > 0)
		return;
	owner = 0;
	sceKernelUnlockLwMutex(&lock_work, 1);
}

int hle_release_all(void)
{
	if (!ready || owner != sceKernelGetThreadId())
		return 0;
	int d = depth;
	depth = 0;
	owner = 0;
	sceKernelUnlockLwMutex(&lock_work, 1);
	return d;
}

void hle_reacquire(int d)
{
	if (!ready || d <= 0)
		return;
	SceUID me = sceKernelGetThreadId();
	sceKernelLockLwMutex(&lock_work, 1, NULL);
	owner = me;
	depth = d;
}

int hle_held(void)
{
	return ready && owner == sceKernelGetThreadId();
}
