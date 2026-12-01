/*
 * OpenScope 2C53T - scope front end (scope_frontend.c)
 *
 * What sits between the two BNC inputs and the converters: the range relays
 * of each channel, the AC/DC coupling relays and the routing of the channels
 * to the two converters. All of it is MCU pins, not the FPGA.
 */
#ifndef SCOPE_FRONTEND_H
#define SCOPE_FRONTEND_H

#include <stdint.h>
#include <stdbool.h>

/* Set channel ch's (1 or 2) range relays for volts/div index idx. The caller
 * updates the stored setting. false = bad argument, relays untouched. */
bool    fpga_apply_vdiv(uint8_t ch, uint8_t idx);

/* Drive one channel's AC/DC coupling relay (PD12 CH1, PD13 CH2, high = DC)
 * and read it back. false = not applied; the caller must not relabel. While
 * an instrument holds the front end (below) the relay stays DC: true, stored. */
bool    fpga_apply_coupling(uint8_t ch, uint8_t coupling);   /* a coupling_t */

/* Which channels reach the converters: a 2-bit code on PC1/PC2 (1 = CH1,
 * 2 = CH2, 3 = both). With one channel routed, both converters sample it. */
enum { FE_ROUTE_CH1 = 1u, FE_ROUTE_CH2 = 2u, FE_ROUTE_BOTH = 3u };
void    fpga_set_channel_mask(uint8_t mask);
uint8_t scope_frontend_channel_mask(void);   /* the code last applied: 1 = CH1, 2 = CH2, 3 = both */
/* The same from the stored channel enables; false if both channels are off. */
bool    fpga_apply_channel_enables(void);

/* Apply the stored ranges and coupling. main() calls it at boot once the
 * settings are loaded. A stored GND coupling becomes DC. */
void    fpga_reconcile_frontend_after_arm(void);

/* For calibration from the shell: set the range relays for index range_idx
 * (clamped to VDIV_COUNT-1) on both channels, or on one (ch 0 = CH1,
 * 1 = CH2, anything else = both). */
void fpga_scope_set_range_diag(uint8_t range_idx);
void fpga_scope_set_range_diag_ch(uint8_t ch, uint8_t range_idx);

/* ── An instrument holding the front end (Bus) ──
 * While held, the ranges, positions (offset references), coupling and routing in force are the holder's: both channels
 * routed (converter A = CH1, B = CH2), DC coupled, and each channel on the range and position given. The scope's own settings stay in
 * scope_state, untouched: a chN.vdiv or chN.coupling set meanwhile is stored only (model_hw_fw.c), and the release
 * puts the scope's back. Every writer of the relays and the offset references reads what is in force (scope_frontend_range / _pos),
 * so a re-apply from anywhere (the meter link going off, the acquisition's recovery, a timebase's bank) keeps the
 * holder's. The hold waits FE_SETTLE_MS when a range or a position moved. */
/* The analog front end's settling after a relay, an offset code or the routing moves: stock reopens its servo gate
 * after 39-40 ticks of ~10 ms (0x08040580), the bench measured ~350 ms (ADDENDUM_B S15); the self-calibration and
 * Bus wait this. */
#define FE_SETTLE_MS        450u
void    scope_frontend_hold(const uint8_t range[2], const int8_t pos[2]);
void    scope_frontend_release(void);
bool    scope_frontend_held(void);
uint8_t scope_frontend_range(uint8_t ch);    /* ch 1 or 2: the range in force */
int     scope_frontend_pos(uint8_t ch);      /* ch 1 or 2: the position in force */

/* Moves each time the scope's front-end settings are put back after the
 * meter held the front end (meter_link.h, fpga_meter_holds_fe). The model
 * watches it to re-send the scope registers stored meanwhile. Read only. */
extern volatile uint8_t fpga_scope_posture_gen;

#endif /* SCOPE_FRONTEND_H */
