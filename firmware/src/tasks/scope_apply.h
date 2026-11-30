/*
 * OpenScope 2C53T - the hardware side of a scope setting change
 *
 * The helper library of the scope's property ops (model_hw_fw.c: the only
 * caller since ARCH-1 B7; every key and the shell reach it through a
 * property set): the scope view with the shared memory pool (FFT and
 * persistence take turns on it; full X-Y borrows persistence's buffer for
 * its trail and is brought up here, a half of split too), and persistence
 * on / off. The coupling
 * relay, a trigger change and Roll are in their setters (props_scope.c).
 *
 * Input task only: these write scope state the display task reads. Not host-tested (fpga_* calls); the decisions
 * they apply are (scope_state.c, osc_menu_model.c).
 */
#ifndef SCOPE_APPLY_H
#define SCOPE_APPLY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "ui.h"            /* scope_view_t */
#include "persistence.h"   /* persist_mode_t */

/* The views that need the FFT's half of the shared pool (FFT, split,
 * waterfall). Full X-Y does not: its phosphor trail borrows persistence's
 * (an X-Y half's is the FFT pool's slot). */
bool scope_view_uses_fft(scope_view_t v);

/* Switch the scope's view (time / FFT / split / waterfall / X-Y) with the
 * pool lifecycle: claimed on the way into a spectrum view (persistence, which
 * holds the same pool, is switched off first), released on the way to a view
 * that does not use it. The view is switched off before the pool goes, so the
 * display task never draws a spectrum from a released pool. Entering X-Y
 * claims the persistence buffer for its trail (cleared) and, without the
 * calibration page, brings the offset outputs up. */
void scope_view_select(scope_view_t v);

/* A view (a view.mode value) comes onto the screen as a half of split: its
 * bring-up beyond the pool, which split holds already. X-Y: the offset
 * outputs, as full X-Y, and its trail in the FFT pool's slot starts afresh;
 * the other half views need none. */
void scope_view_half_enter(uint8_t view);
void scope_apply_fft_settings(void);   /* fft.window / fft.avg / fft.maxhold -> the live FFT */

/* THE BUS HOLDS THE POOL. While the Bus instrument's posture is in, the
 * shared pool is its (dsp/bus_pool.h): the scope's views and persistence keep
 * their settings and give their memory up. scope_apply_pool_lend() runs just
 * before the bus takes the pool (the FFT lets it go; persistence's buffer
 * goes with the owner change, its mode stays), scope_apply_pool_restore()
 * just after the bus gave it back (the view and persistence take what their
 * settings say again). Meanwhile scope_view_select and the persistence calls
 * below store only, with the same rules (a spectrum view and persistence
 * still exclude each other), and the op says "stored". */
bool scope_apply_pool_lent(void);
void scope_apply_pool_lend(void);
void scope_apply_pool_restore(void);

/* Persistence on in mode m (or just the mode, if it is on already). The pool
 * is shared: a spectrum view goes back to the time view first. False (and
 * persistence off) if the pool could not be had. */
bool scope_apply_persist_on(persist_mode_t m);
/* Persistence off; the pool is released. */
void scope_apply_persist_off(void);

#endif /* SCOPE_APPLY_H */
