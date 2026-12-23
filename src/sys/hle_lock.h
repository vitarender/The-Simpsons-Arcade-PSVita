/*
 * Recursive HLE lock: held whenever host (port) code runs for guest code.
 * import_dispatch takes it on every guest->host call, objc_msg_lookup on a
 * cache miss, and guest_call lets it go while guest code runs. Guest code
 * itself never holds it, so the game's threads run in parallel and only the
 * framework code is serialized.
 *
 * Host code that blocks (sleeps, waits for a vertical blank, a guest mutex,
 * a thread's end) must let the lock go meanwhile: HLE_BLOCKING.
 */
#ifndef HLE_LOCK_H
#define HLE_LOCK_H

void hle_lock_init(void);
void hle_enter(void);
void hle_leave(void);
/* Lets the lock go completely when this thread holds it; returns the depth
 * to give back to hle_reacquire (0 when it did not hold it). */
int hle_release_all(void);
void hle_reacquire(int depth);
/* 1 when this thread holds the lock. */
int hle_held(void);

#define HLE_BLOCKING(stmt)                       \
	do {                                     \
		int hle_depth_ = hle_release_all(); \
		stmt;                            \
		hle_reacquire(hle_depth_);       \
	} while (0)

#endif
