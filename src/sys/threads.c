/*
 * Guest POSIX threads, mutexes, condition variables, semaphores, keys,
 * and NSLock backed by PS Vita kernel threads and primitives.
 */
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle_lock.h"
#include "imports.h"
#include "log.h"
#include "macho.h"
#include "objc.h"

void objc_thread_end(void);

enum { IOS_EINVAL = 22, IOS_EBUSY = 16, IOS_EAGAIN = 35, IOS_ESRCH = 3, IOS_EDEADLK = 11 };

#define MUTEX_MAGIC 0x58544d56u      /* "VMTX" */
#define ATTR_MAGIC 0x54484441u       /* "THDA" */

#define CORE_ANY 0
#define CORE_OTHER CORE_ANY
#define THREAD_PRIORITY 0x60         /* the main thread's (main.c) */
#define DEFAULT_STACK (512 * 1024)
#define DETACHED_STACK (4 * 1024 * 1024)
#define MATTR_MAGIC 0x5254414du      /* "MATR" */
#define COND_MAGIC 0x444e4f43u       /* "COND" */
#define IOS_ETIMEDOUT 60

static void keys_thread_end(void);

/* ---- threads ------------------------------------------------------------------------------ */

typedef struct host_thread {
	SceUID uid;
	void (*fn)(struct host_thread *);
	uint32_t start, arg;         /* pthread: the guest start routine and its argument */
	id target, object;           /* NSThread: the message */
	SEL sel;
	uint32_t result;
	int detached;
} host_thread;

static SceUID main_tid;
static int nthreads;

static int thread_entry(SceSize args, void *argp)
{
	(void)args;
	host_thread *t = *(host_thread **)argp;
	hle_enter();
	t->fn(t);
	keys_thread_end();
	objc_thread_end();
	int detached = t->detached;
	hle_leave();
	if (detached)
		free(t);
	return 0;
}

/* Starts t->fn(t) on a new Vita thread; the thread runs host code under the
 * HLE lock. NULL (and t freed) when the thread cannot be made. */
static host_thread *spawn(host_thread *t, const char *name, unsigned int stack, int affinity, int priority)
{
	if (stack < 64 * 1024)
		stack = 64 * 1024;
	t->uid = sceKernelCreateThread(name, thread_entry, priority, (stack + 0xfff) & ~0xfffu, 0, affinity, NULL);
	if (t->uid < 0) {
		tlog("threads: %s: sceKernelCreateThread failed (0x%08x)", name, (unsigned)t->uid);
		free(t);
		return NULL;
	}
	nthreads++;
	host_thread *tp = t;
	sceKernelStartThread(t->uid, sizeof(tp), &tp);
	return t;
}

int threads_is_main(void)
{
	return sceKernelGetThreadId() == main_tid;
}

/* ---- pthread_attr_t: magic, stack size, priority, policy, inherit, detach ------------------ */

int ios_pthread_attr_init(uint32_t *a)
{
	memset(a, 0, 40);
	a[0] = ATTR_MAGIC;
	a[1] = DEFAULT_STACK;
	a[2] = 31;
	a[3] = 1;   /* SCHED_OTHER */
	return 0;
}

int ios_pthread_attr_destroy(uint32_t *a) { a[0] = 0; return 0; }
int ios_pthread_attr_getschedparam(uint32_t *a, uint32_t *param) { param[0] = a[2]; return 0; }
int ios_pthread_attr_setschedparam(uint32_t *a, const uint32_t *param) { a[2] = param[0]; return 0; }
int ios_pthread_attr_setinheritsched(uint32_t *a, int v) { a[4] = (uint32_t)v; return 0; }
int ios_pthread_attr_setschedpolicy(uint32_t *a, int v) { a[3] = (uint32_t)v; return 0; }
int ios_pthread_attr_setstacksize(uint32_t *a, size_t v) { a[1] = (uint32_t)v; return 0; }
int ios_pthread_attr_setdetachstate(uint32_t *a, int v) { a[5] = (uint32_t)(v == 2); return 0; }   /* PTHREAD_CREATE_DETACHED */

/* ---- pthreads ----------------------------------------------------------------------------- */

static void run_pthread(host_thread *t)
{
	t->result = (uint32_t)GUEST_CALL(t->start, t->arg);
}

int ios_pthread_create(uint32_t *thread, const uint32_t *attr, uint32_t start, uint32_t arg)
{
	int ours = attr && attr[0] == ATTR_MAGIC;
	unsigned int stack = ours ? attr[1] : DEFAULT_STACK;
	char name[32], where[96];
	macho_describe(start, where, sizeof(where));
	snprintf(name, sizeof(name), "pthread %d", nthreads + 1);
	int affinity = CORE_ANY;
	int priority = THREAD_PRIORITY + 1;
	host_thread *t = calloc(1, sizeof(*t));
	t->fn = run_pthread;
	t->start = start;
	t->arg = arg;
	t->detached = ours && attr[5];
	tlog("threads: pthread_create %s -> %s (stack %u KiB, priority %u, cores 0x%x, Vita priority 0x%x)", where, name,
	     stack >> 10, ours ? (unsigned)attr[2] : 31u, (unsigned)affinity, (unsigned)priority);
	if (thread)
		*thread = (uint32_t)(uintptr_t)t;
	if (!spawn(t, name, stack, affinity, priority)) {
		if (thread)
			*thread = 0;
		return IOS_EAGAIN;
	}
	return 0;
}

int ios_pthread_join(host_thread *t, uint32_t *value)
{
	if (!t)
		return IOS_ESRCH;
	int stat = 0;
	HLE_BLOCKING(sceKernelWaitThreadEnd(t->uid, &stat, NULL));
	if (value)
		*value = t->result;
	sceKernelDeleteThread(t->uid);
	free(t);
	return 0;
}

int ios_pthread_detach(host_thread *t)
{
	if (t)
		t->detached = 1;
	return 0;
}

void *ios_pthread_self(void) { return (void *)(uintptr_t)sceKernelGetThreadId(); }

/* ---- mutexes ------------------------------------------------------------------------------ */

/*
 * A guest mutex is a count of the threads that hold or want it, and a Vita
 * semaphore the waiters sleep on: taking a free mutex or giving back an
 * uncontended one is one atomic operation, with no system call. Nothing
 * records an owner, because the game unlocks some of its mutexes on another
 * thread than the one that locked them: a lightweight mutex
 * refuses that, and its owner's next lock then fails at once instead of
 * waiting. The functions are nolock imports (threads.def): they run without
 * the HLE lock, except to make a mutex.
 */
typedef struct {
	volatile int count;          /* 0 free, 1 held, n > 1: held with n - 1 waiters */
	SceUID sema;
	int recursive;
	volatile SceUID owner;       /* recursive mutexes only */
	int depth;
} guest_mutex;

static guest_mutex *mutex_of_type(uint32_t *m, int recursive)
{
	if (!m)
		return NULL;
	/* m[1] is written once, after the mutex is made, and before m[0] */
	guest_mutex *g = (guest_mutex *)(uintptr_t)m[1];
	if (g && m[0] == MUTEX_MAGIC)
		return g;
	/* zero-filled, PTHREAD_MUTEX_INITIALIZER: made now, by one thread */
	hle_enter();
	if (m[0] != MUTEX_MAGIC) {
		g = memalign(8, sizeof(*g));
		memset(g, 0, sizeof(*g));
		g->recursive = recursive;
		g->sema = sceKernelCreateSema("guest mutex", 0, 0, 0x7fffffff, NULL);
		__sync_synchronize();
		m[1] = (uint32_t)(uintptr_t)g;
		__sync_synchronize();
		m[0] = MUTEX_MAGIC;
	}
	g = (guest_mutex *)(uintptr_t)m[1];
	hle_leave();
	return g;
}

static guest_mutex *mutex_of(uint32_t *m) { return mutex_of_type(m, 0); }

/* pthread_mutexattr_t (12 bytes): magic, type */
int ios_pthread_mutexattr_init(uint32_t *a)
{
	if (!a)
		return IOS_EINVAL;
	a[0] = MATTR_MAGIC;
	a[1] = 0;
	return 0;
}

int ios_pthread_mutexattr_settype(uint32_t *a, int type)
{
	if (!a || type < 0 || type > 2)
		return IOS_EINVAL;
	a[0] = MATTR_MAGIC;
	a[1] = (uint32_t)type;   /* PTHREAD_MUTEX_NORMAL 0, ERRORCHECK 1, RECURSIVE 2 */
	return 0;
}

int ios_pthread_mutexattr_destroy(uint32_t *a)
{
	if (a)
		a[0] = 0;
	return 0;
}

int ios_pthread_mutex_init(uint32_t *m, const uint32_t *attr)
{
	if (!m)
		return IOS_EINVAL;
	m[0] = 0;
	m[1] = 0;
	mutex_of_type(m, attr && attr[0] == MATTR_MAGIC && attr[1] == 2);
	return 0;
}

int ios_pthread_mutex_destroy(uint32_t *m)
{
	if (!m || m[0] != MUTEX_MAGIC)
		return IOS_EINVAL;
	guest_mutex *g = (guest_mutex *)(uintptr_t)m[1];
	m[0] = 0;
	m[1] = 0;
	sceKernelDeleteSema(g->sema);
	free(g);
	return 0;
}

static void mutex_acquire(guest_mutex *g)
{
	if (__atomic_fetch_add(&g->count, 1, __ATOMIC_ACQUIRE) > 0)
		HLE_BLOCKING(sceKernelWaitSema(g->sema, 1, NULL));
}

static void mutex_release(guest_mutex *g)
{
	if (__atomic_fetch_sub(&g->count, 1, __ATOMIC_RELEASE) > 1)
		sceKernelSignalSema(g->sema, 1);
}

int ios_pthread_mutex_lock(uint32_t *m)
{
	guest_mutex *g = mutex_of(m);
	if (!g)
		return IOS_EINVAL;
	if (g->recursive) {
		SceUID me = sceKernelGetThreadId();
		if (g->owner == me) {
			g->depth++;
			return 0;
		}
		mutex_acquire(g);
		g->owner = me;
		g->depth = 1;
		return 0;
	}
	mutex_acquire(g);
	return 0;
}

int ios_pthread_mutex_trylock(uint32_t *m)
{
	guest_mutex *g = mutex_of(m);
	if (!g)
		return IOS_EINVAL;
	SceUID me = g->recursive ? sceKernelGetThreadId() : 0;
	if (g->recursive && g->owner == me) {
		g->depth++;
		return 0;
	}
	int free_ = 0;
	if (!__atomic_compare_exchange_n(&g->count, &free_, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
		return IOS_EBUSY;
	if (g->recursive) {
		g->owner = me;
		g->depth = 1;
	}
	return 0;
}

int ios_pthread_mutex_unlock(uint32_t *m)
{
	guest_mutex *g = mutex_of(m);
	if (!g)
		return IOS_EINVAL;
	if (g->recursive) {
		if (--g->depth > 0)
			return 0;
		g->owner = 0;
	}
	mutex_release(g);
	return 0;
}

/* ---- condition variables ------------------------------------------------------------------ */

/*
 * A count of waiters and a semaphore. A waiter counts itself in before it
 * lets the mutex go, so a signal between the two is kept by the semaphore.
 * A waiter that times out takes itself out of the count again, or, when a
 * signal already counted it out, eats that signal's token (it may also wake
 * a later waiter early: a spurious wakeup, which pthread allows).
 */
typedef struct {
	volatile int waiters;
	SceUID sema;
} guest_cond;

static guest_cond *cond_of(uint32_t *c)
{
	if (!c)
		return NULL;
	guest_cond *g = (guest_cond *)(uintptr_t)c[1];
	if (g && c[0] == COND_MAGIC)
		return g;
	hle_enter();
	if (c[0] != COND_MAGIC) {
		g = memalign(8, sizeof(*g));
		g->waiters = 0;
		g->sema = sceKernelCreateSema("guest cond", 0, 0, 0x7fffffff, NULL);
		__sync_synchronize();
		c[1] = (uint32_t)(uintptr_t)g;
		__sync_synchronize();
		c[0] = COND_MAGIC;
	}
	g = (guest_cond *)(uintptr_t)c[1];
	hle_leave();
	return g;
}

int ios_pthread_cond_init(uint32_t *c, const void *attr)
{
	(void)attr;
	if (!c)
		return IOS_EINVAL;
	c[0] = 0;
	c[1] = 0;
	cond_of(c);
	return 0;
}

int ios_pthread_cond_destroy(uint32_t *c)
{
	if (!c || c[0] != COND_MAGIC)
		return IOS_EINVAL;
	guest_cond *g = (guest_cond *)(uintptr_t)c[1];
	c[0] = 0;
	c[1] = 0;
	sceKernelDeleteSema(g->sema);
	free(g);
	return 0;
}

int ios_pthread_cond_signal(uint32_t *c)
{
	guest_cond *g = cond_of(c);
	if (!g)
		return IOS_EINVAL;
	int w = g->waiters;
	while (w > 0) {
		if (__atomic_compare_exchange_n(&g->waiters, &w, w - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			sceKernelSignalSema(g->sema, 1);
			break;
		}
	}
	return 0;
}

int ios_pthread_cond_broadcast(uint32_t *c)
{
	guest_cond *g = cond_of(c);
	if (!g)
		return IOS_EINVAL;
	int w = __atomic_exchange_n(&g->waiters, 0, __ATOMIC_ACQ_REL);
	if (w > 0)
		sceKernelSignalSema(g->sema, w);
	return 0;
}

static int cond_wait(uint32_t *c, uint32_t *m, SceUInt *timeout)
{
	guest_cond *g = cond_of(c);
	guest_mutex *gm = mutex_of(m);
	if (!g || !gm)
		return IOS_EINVAL;
	__atomic_fetch_add(&g->waiters, 1, __ATOMIC_ACQ_REL);
	int depth = 1;
	if (gm->recursive) {
		depth = gm->depth;
		gm->depth = 0;
		gm->owner = 0;
	}
	mutex_release(gm);
	int r;
	HLE_BLOCKING(r = sceKernelWaitSema(g->sema, 1, timeout));
	int timed_out = r < 0;
	if (timed_out) {
		int w = g->waiters, retracted = 0;
		while (w > 0 && !retracted)
			retracted = __atomic_compare_exchange_n(&g->waiters, &w, w - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
		if (!retracted)
			sceKernelPollSema(g->sema, 1);   /* a signal counted this waiter out: its token */
	}
	mutex_acquire(gm);
	if (gm->recursive) {
		gm->owner = sceKernelGetThreadId();
		gm->depth = depth;
	}
	return timed_out ? IOS_ETIMEDOUT : 0;
}

int ios_pthread_cond_wait(uint32_t *c, uint32_t *m) { return cond_wait(c, m, NULL); }

int ios_gettimeofday(void *tv, void *tz);

/* abstime: struct timespec (32-bit tv_sec, 32-bit tv_nsec) on gettimeofday's clock */
int ios_pthread_cond_timedwait(uint32_t *c, uint32_t *m, const int32_t *abstime)
{
	int32_t now[2];
	ios_gettimeofday(now, NULL);
	int64_t us = abstime ? ((int64_t)abstime[0] - now[0]) * 1000000 + (abstime[1] / 1000 - now[1]) : 0;
	SceUInt t = us <= 0 ? 0 : us > 0x7fffffff ? 0x7fffffff : (SceUInt)us;
	return cond_wait(c, m, &t);
}

/* ---- pthread keys -------------------------------------------------------------------------- */

#define MAX_KEYS 256
#define MAX_KEY_THREADS 64

static struct { volatile int used; uint32_t destructor; } keys[MAX_KEYS];
static struct { volatile SceUID thread; uint32_t value[MAX_KEYS]; } key_values[MAX_KEY_THREADS];

static uint32_t *my_values(int make)
{
	SceUID me = sceKernelGetThreadId();
	for (int i = 0; i < MAX_KEY_THREADS; i++)
		if (key_values[i].thread == me)
			return key_values[i].value;
	if (!make)
		return NULL;
	for (int i = 0; i < MAX_KEY_THREADS; i++)
		if (__sync_bool_compare_and_swap(&key_values[i].thread, 0, me)) {
			memset(key_values[i].value, 0, sizeof(key_values[i].value));
			return key_values[i].value;
		}
	tlog("threads: more than %d threads use pthread keys", MAX_KEY_THREADS);
	return NULL;
}

int ios_pthread_key_create(uint32_t *key, uint32_t destructor)
{
	for (int i = 1; i < MAX_KEYS; i++)
		if (__sync_bool_compare_and_swap(&keys[i].used, 0, 1)) {
			keys[i].destructor = destructor;
			for (int t = 0; t < MAX_KEY_THREADS; t++)
				key_values[t].value[i] = 0;
			*key = (uint32_t)i;
			return 0;
		}
	return IOS_EAGAIN;
}

int ios_pthread_key_delete(uint32_t key)
{
	if (key == 0 || key >= MAX_KEYS)
		return IOS_EINVAL;
	keys[key].used = 0;
	return 0;
}

uint32_t ios_pthread_getspecific(uint32_t key)
{
	uint32_t *v = key < MAX_KEYS ? my_values(0) : NULL;
	return v ? v[key] : 0;
}

int ios_pthread_setspecific(uint32_t key, uint32_t value)
{
	uint32_t *v = key < MAX_KEYS ? my_values(1) : NULL;
	if (!v)
		return IOS_EINVAL;
	v[key] = value;
	return 0;
}

/* at a thread's end: the destructors of its non-null values, then its slot back */
static void keys_thread_end(void)
{
	SceUID me = sceKernelGetThreadId();
	for (int i = 0; i < MAX_KEY_THREADS; i++) {
		if (key_values[i].thread != me)
			continue;
		for (int pass = 0; pass < 4; pass++) {
			int again = 0;
			for (int k = 1; k < MAX_KEYS; k++) {
				uint32_t v = key_values[i].value[k];
				if (v && keys[k].used && keys[k].destructor) {
					key_values[i].value[k] = 0;
					GUEST_CALL(keys[k].destructor, v);
					again = 1;
				}
			}
			if (!again)
				break;
		}
		key_values[i].thread = 0;
	}
}

/* ---- mach semaphores (semaphore_t is a port name: here the Vita semaphore's UID) ------------ */

int ios_semaphore_create(uint32_t task, uint32_t *sem, int policy, int value)
{
	(void)task;
	(void)policy;
	SceUID s = sceKernelCreateSema("mach semaphore", 0, value, 0x7fffffff, NULL);
	if (s < 0)
		return 3;   /* KERN_NO_SPACE */
	*sem = (uint32_t)s;
	return 0;
}

int ios_semaphore_destroy(uint32_t task, uint32_t sem)
{
	(void)task;
	sceKernelDeleteSema((SceUID)sem);
	return 0;
}

int ios_semaphore_signal(uint32_t sem)
{
	sceKernelSignalSema((SceUID)sem, 1);
	return 0;
}

int ios_semaphore_wait(uint32_t sem)
{
	HLE_BLOCKING(sceKernelWaitSema((SceUID)sem, 1, NULL));
	return 0;
}

/* ---- thread names and ids ------------------------------------------------------------------ */

int ios_pthread_setname_np(const char *name)
{
	tlog("threads: thread 0x%x is \"%s\"", (unsigned)sceKernelGetThreadId(), name ? name : "");
	return 0;
}

int ios_pthread_threadid_np(uint32_t thread, uint64_t *id)
{
	if (id)
		*id = thread ? thread : (uint64_t)sceKernelGetThreadId();
	return 0;
}

uint32_t ios_pthread_mach_thread_np(uint32_t thread) { return thread; }
int ios_thread_policy_set(void) { return 0; }

/* ---- sleeping ----------------------------------------------------------------------------- */

int ios_sched_yield(void)
{
	HLE_BLOCKING(sceKernelDelayThread(100));
	return 0;
}

int ios_usleep(unsigned int us)
{
	HLE_BLOCKING(sceKernelDelayThread(us ? us : 1));
	return 0;
}

unsigned int ios_sleep(unsigned int s)
{
	HLE_BLOCKING(sceKernelDelayThread(s * 1000000u));
	return 0;
}

/* ---- NSThread +detachNewThreadSelector:toTarget:withObject: (foundation/thread.c) ---------- */

static void run_detached(host_thread *t)
{
	uint32_t pool = objc_pool_push();
	MSG(t->target, t->sel, t->object);
	objc_pool_pop(pool);
	objc_release(t->target);
	objc_release(t->object);
}

void threads_detach(SEL sel, id target, id object)
{
	host_thread *t = calloc(1, sizeof(*t));
	t->fn = run_detached;
	t->target = objc_retain(target);
	t->object = objc_retain(object);
	t->sel = sel;
	t->detached = 1;
	char name[32];
	snprintf(name, sizeof(name), "NSThread %d", nthreads + 1);
	tlog("threads: -[%s %s] on %s", object_class_name(target), sel_name(sel), name);
	/* detached game threads may allocate large
	 * buffers on its stack (TStringBase::Printf), and host code runs on it too */
	spawn(t, name, DETACHED_STACK, CORE_OTHER, THREAD_PRIORITY);
}

/* ---- NSLock ------------------------------------------------------------------------------- */

static SceKernelLwMutexWork *lock_of(id self)
{
	SceKernelLwMutexWork *w = objc_state(self);
	if (!w) {
		w = memalign(8, sizeof(*w));
		sceKernelCreateLwMutex(w, "NSLock", 0, 0, NULL);
		objc_set_state(self, w, NULL);
	}
	return w;
}

id lock_m_init(id self, SEL _cmd) { (void)_cmd; lock_of(self); return self; }

void lock_m_lock(id self, SEL _cmd)
{
	(void)_cmd;
	SceKernelLwMutexWork *w = lock_of(self);
	if (sceKernelTryLockLwMutex(w, 1) < 0)
		HLE_BLOCKING(sceKernelLockLwMutex(w, 1, NULL));
}

void lock_m_unlock(id self, SEL _cmd) { (void)_cmd; sceKernelUnlockLwMutex(lock_of(self), 1); }
signed char lock_m_try(id self, SEL _cmd) { (void)_cmd; return sceKernelTryLockLwMutex(lock_of(self), 1) >= 0; }

signed char lock_m_before_date(id self, SEL _cmd, id date)
{
	(void)date;
	lock_m_lock(self, _cmd);
	return 1;
}

void lock_m_dealloc(id self, SEL _cmd)
{
	SceKernelLwMutexWork *w = objc_state(self);
	if (w) {
		objc_set_state(self, NULL, NULL);
		sceKernelDeleteLwMutex(w);
		free(w);
	}
	SUPER("NSLock", self, _cmd);
}

/* ---- setup -------------------------------------------------------------------------------- */

void threads_init(void)
{
	main_tid = sceKernelGetThreadId();
}
