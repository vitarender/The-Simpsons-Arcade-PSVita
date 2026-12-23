/*
 * Host run loop interface for timers, deferred selectors, and display links.
 */
#ifndef RUNLOOP_H
#define RUNLOOP_H

#include <stdint.h>

typedef void (*rl_fn)(void *arg);

double rl_now(void);                       /* ms since start (monotonic) */

uint32_t rl_post(rl_fn fn, void *arg);     /* as soon as possible: the next pass */
uint32_t rl_after(double ms, rl_fn fn, void *arg);
/* repeating when interval_ms > 0 */
uint32_t rl_add_timer(double fire_at_ms, double interval_ms, rl_fn fn, void *arg);
/* tick(now_ms, arg) once per frame, in registration order */
uint32_t rl_add_frame_source(void (*tick)(double now_ms, void *arg), void *arg);
/* A cancelled callout that has not started never runs; the owner of `arg`
 * frees it. Returns 0 when the id is unknown. */
int rl_cancel(uint32_t id);
int rl_has(uint32_t id);
double rl_fire_time(uint32_t id);          /* timers: next fire (ms); -1 when not a timer */
int rl_set_fire_time(uint32_t id, double at_ms);
double rl_next_due(void);                  /* earliest due post/timer, or a huge value */

void rl_frame(double now_ms);              /* the frame loop: one frame's passes */

#endif
