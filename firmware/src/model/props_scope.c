/*
 * OpenScope 2C53T - scope properties: ch1/ch2, tb, trig, view, il, mask
 *
 * The setters are the key paths of today (input_handler.c KA_*, osc_menu_ui.c
 * *_select / channel_change, scope_apply.c) with one rule changed: a value
 * is stored only once the owner said yes ("report the wire, not the
 * intent"). Where an owner reads the state itself (channel enables, roll,
 * the trigger source) the setter stores, asks, and puts the old value back
 * on a refusal, so the observable result is the same. Getters read
 * scope_state_t and the ui.h globals; hardware is model_hw() only.
 */
#define MODEL_INTERNAL
#include "model.h"
#include "scope_state.h"
#include "scope_cal.h"
#include "scope_timebase.h"
#include "scope_measure.h"
#include "scope_geom.h"
#include "scope_roll.h"
#include "scope_cursor.h"
#include "meas_select.h"
#include "persistence.h"
#include "math_channel.h"
#include "interleave.h"       /* IL_KNOTS_MAX */
#include "ui.h"
#include "view_table.h"
#include "acq_mode.h"         /* acq_mode_t: tb.acq's values */

#include <stdio.h>
#include <string.h>

#define HW model_hw()

_Static_assert(VDIV_COUNT == 10 && TIMEBASE_COUNT == 21, "ch.vdiv 0..9, tb.code 0..20 (model_table.h)");
_Static_assert(SCOPE_ROLL_STEPS == 9u, "tb.rollstep 0..8");
_Static_assert(SCOPE_GEOM_TRIG_COL_MIN == 0 && SCOPE_GEOM_TRIG_COL_MAX == 300 &&
               SCOPE_GEOM_CENTER_COL == 150, "trig.x 0..300, default 150");
_Static_assert(SCOPE_POSITION_MAX == 100 && SCOPE_POSITION_STEP == 5, "chN.pos -100..100 step 5");
_Static_assert(SCOPE_PRM_ALL_MASK == 0x0FFFu, "chN.meas mask 0x0FFF");
_Static_assert(MEAS_SELECT_CH1_DEFAULT == 0x0507u && MEAS_SELECT_CH2_DEFAULT == 0x0507u,
               "chN.meas default (config_init_defaults)");
_Static_assert(CURSOR_OFF == 0 && CURSOR_VERTICAL == 1 && CURSOR_HORIZONTAL == 2 &&
               CURSOR_BOTH == 3, "view.cursor values = cursor_mode_t");
_Static_assert(PERSIST_OFF == 0 && PERSIST_INFINITE == 4, "view.persist values = persist_mode_t");
_Static_assert(MATH_COUNT == 8, "view.math = 0 off, 1 + math_op_t");

static channel_state_t *chan(const prop_desc_t *p)
{
    scope_state_t *ss = scope_state_get();
    return p->arg ? &ss->ch2 : &ss->ch1;
}

/* ═══ ch1 / ch2 ══════════════════════════════════════════════════════ */

int32_t ch_enabled_get(const prop_desc_t *p) { return chan(p)->enabled ? 1 : 0; }
void    ch_enabled_store(const prop_desc_t *p, int32_t v) { chan(p)->enabled = (v != 0); }

/* Long CH1/CH2 / the menu's Enabled row: flip, move the trigger, route; the
 * arrows follow the live channel.
 *
 * THE TRIGGER SOURCE FOLLOWS THE CHANNEL THAT IS ON. A source on a channel
 * that goes off moves to the other one (stock flips ms[0x16] and sends op06
 * for the same reason, 0x080235E8). The rule is this setter's: trig.source
 * is stored here and reg 0x06 written (model_hw_ops_t.trigger_source_follow)
 * BEFORE the routing moves. These are the writes, in the order, that
 * fpga_apply_channel_enables() made when it did this behind the model: reg
 * 0x06 at once in every posture, like the routing itself, and its result
 * not the channel's (a write that did not land is put right when the scope's
 * registers are next sent). */
prop_status_t ch_enabled_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    channel_state_t *c = chan(p);
    scope_state_t *ss = scope_state_get();
    const bool was = c->enabled, want = (v != 0);
    /* A self-cal run (ORIGIN_AUTO) re-applies the routing in force too, as
     * those runs always did, and leaves the active channel alone. */
    if (want == was && origin != ORIGIN_AUTO) return PS_OK;
    c->enabled = want;
    if (!ss->ch1.enabled && !ss->ch2.enabled) {
        c->enabled = was;
        model_note(note, "Keep one CH on");
        return PS_REFUSED;
    }
    const trigger_source_t src_was = ss->trigger.source;
    trigger_source_t src = src_was;
    if (src == TRIG_SRC_CH2 && !ss->ch2.enabled) src = TRIG_SRC_CH1;
    if (src == TRIG_SRC_CH1 && !ss->ch1.enabled) src = TRIG_SRC_CH2;
    if (src != src_was) {
        ss->trigger.source = src;
        if (HW->trigger_source_follow) (void)HW->trigger_source_follow();
    }
    if (HW->channel_enables && !HW->channel_enables()) {
        c->enabled = was;
        if (src != src_was) {
            ss->trigger.source = src_was;
            if (HW->trigger_source_follow) (void)HW->trigger_source_follow();
        }
        model_note(note, "Keep one CH on");
        return PS_REFUSED;
    }
    if (src != src_was) model_changed_also(P(TRIG_SOURCE), origin);
    if (!want && active_channel == p->arg && origin != ORIGIN_AUTO) {
        active_channel = (uint8_t)(1u - p->arg);
        model_touch(PG_UI);                          /* ui.ach */
    }
    if (HW->interleave_active && HW->interleave_active()) {
        char t[24];
        snprintf(t, sizeof t, "CH%u alone: 250 MS/s", (unsigned)(2u - p->arg));
        model_note(note, t);
    }
    return PS_OK;
}

int32_t ch_vdiv_get(const prop_desc_t *p) { return chan(p)->vdiv_idx; }
void    ch_vdiv_store(const prop_desc_t *p, int32_t v) { chan(p)->vdiv_idx = (uint8_t)v; }

/* KA_VDIV_STEP stored first and kept the value on a failed relay apply;
 * here the relays go first and the state follows only on success. */
prop_status_t ch_vdiv_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin;
    if (HW->vdiv && !HW->vdiv(p->arg, (uint8_t)v)) {
        model_note(note, "relay apply failed");
        return PS_NOT_SET;
    }
    chan(p)->vdiv_idx = (uint8_t)v;
    return PS_OK;
}

bool vdiv_label(const prop_desc_t *p, int32_t v, char *out, size_t n)
{
    if (v < 0 || v >= VDIV_COUNT) return false;
    scope_cal_range_label((uint8_t)(p->arg + 1u), (uint8_t)v, out, (uint32_t)n);
    return out[0] != '\0';
}

int32_t ch_coupling_get(const prop_desc_t *p) { return (int32_t)chan(p)->coupling; }
void    ch_coupling_store(const prop_desc_t *p, int32_t v) { chan(p)->coupling = (coupling_t)v; }

/* scope_apply_coupling_toggle: the label changes only if the relay did.
 * GND (2) is outside the property's range: no ground path is known. */
prop_status_t ch_coupling_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin;
    if (HW->coupling && !HW->coupling(p->arg, (uint8_t)v)) {
        model_note(note, "relay readback failed");
        return PS_NOT_SET;
    }
    chan(p)->coupling = (coupling_t)v;
    return PS_OK;
}

int32_t ch_probe_get(const prop_desc_t *p) { return (int32_t)chan(p)->probe; }
void    ch_probe_store(const prop_desc_t *p, int32_t v) { chan(p)->probe = (probe_t)v; }
prop_status_t ch_probe_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    ch_probe_store(p, v);
    return PS_OK;
}

int32_t ch_bw_get(const prop_desc_t *p) { return chan(p)->bw_limit ? 1 : 0; }
void    ch_bw_store(const prop_desc_t *p, int32_t v) { chan(p)->bw_limit = (v != 0); }
prop_status_t ch_bw_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    ch_bw_store(p, v);
    return PS_OK;
}

int32_t ch_pos_get(const prop_desc_t *p) { return chan(p)->position; }
void    ch_pos_store(const prop_desc_t *p, int32_t v) { chan(p)->position = (int16_t)v; }

/* KA_CHPOS_STEP: the position is the ground marker's even when the offset
 * DAC cannot follow (no usable calibration page), so it is stored either
 * way, as today; the note says when only the marker moved. */
prop_status_t ch_pos_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin;
    chan(p)->position = (int16_t)v;
    if (HW->vpos && !HW->vpos(p->arg, (int16_t)v)) model_note(note, "marker only (no cal page)");
    return PS_OK;
}

int32_t ch_meas_get(const prop_desc_t *p) { return meas_select_get(p->arg); }
void    ch_meas_store(const prop_desc_t *p, int32_t v) { meas_select_set(p->arg, (uint16_t)v); }
prop_status_t ch_meas_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    ch_meas_store(p, v);
    return PS_OK;
}

bool meas_label(const prop_desc_t *p, int32_t bit, char *out, size_t n)
{
    if (bit < 0 || (unsigned)bit >= meas_select_size(p->arg) || !n) return false;
    snprintf(out, n, "%s", meas_select_label(p->arg, (unsigned)bit));
    return out[0] != '\0';
}

/* fft.meas: the same hook under its own name, so a tool that reads the table
 * finds the spectrum's label table (scripts/model_config.py HOOK_TABLES). */
bool fft_meas_label(const prop_desc_t *p, int32_t bit, char *out, size_t n) { return meas_label(p, bit, out, n); }

/* ═══ tb ═════════════════════════════════════════════════════════════ */

int32_t tb_code_get(const prop_desc_t *p) { (void)p; return scope_state_get()->timebase_idx; }
void    tb_code_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->timebase_idx = (uint8_t)v; }

/* KA_TB_STEP's Y-T half. In roll the code is the one to return to: stored
 * without a write, as the key does (was_roll -> no apply). */
prop_status_t tb_code_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)p; (void)origin;
    scope_state_t *ss = scope_state_get();
    if (!ss->roll && HW->timebase && !HW->timebase((uint8_t)v)) {
        model_note(note, "timebase write failed");
        return PS_NOT_SET;
    }
    ss->timebase_idx = (uint8_t)v;
    return PS_OK;
}

bool tb_label(const prop_desc_t *p, int32_t v, char *out, size_t n)
{
    (void)p;
    if (v < 0 || v >= TIMEBASE_COUNT) return false;
    const bool il = HW->interleave_active && HW->interleave_active();
    scope_timebase_view_label((uint8_t)v, il, out, (uint32_t)n);
    return out[0] != '\0';
}

static bool cursor_shows_time(cursor_mode_t m);
static void cursor_pairs_arrive(bool time, bool level);
/* scope_apply_roll: Roll through the FPGA, the old mode kept on refusal.
 * Roll and Y-T keep their own time cursors: the other pair comes on. */
static prop_status_t roll_apply(bool want, uint8_t step, prop_note_t *note)
{
    scope_state_t *ss = scope_state_get();
    const bool was = ss->roll;
    const uint8_t was_step = ss->roll_step;
    ss->roll = want;
    ss->roll_step = step;
    if ((want || was) && HW->roll && !HW->roll()) {
        ss->roll = was;
        ss->roll_step = was_step;
        model_note(note, "Roll NOT SET");
        return PS_NOT_SET;
    }
    /* tb.roll, and PG_VIEW for the picture: another source is a whole
     * redraw of the view (main.c scope_view_tick, chg.whole). */
    if (want != was) {
        model_touch(PG_TB);
        model_touch(PG_VIEW);
        cursor_pairs_arrive(cursor_shows_time(ss->cursor.mode), false);
    }
    return PS_OK;
}

int32_t tb_roll_get(const prop_desc_t *p) { (void)p; return scope_state_get()->roll ? 1 : 0; }
void    tb_roll_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->roll = (v != 0); }
static void view_record_moved(uint8_t origin);
/* Roll is a source only some views take (view_table.h): on is refused
 * while the view on screen does not take it. Roll comes on at the step a
 * load kept for tb.rollstep until that is in force (model_boot_kept), else at
 * the one in RAM: a Restore boot puts tb.roll and tb.rollstep in with one
 * Roll write (tb.roll is first in table order; tb.rollstep then finds its
 * value in force), as the timebase keys do (tb.rollstep first while roll is
 * off, then tb.roll). */
prop_status_t tb_roll_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)p;
    const scope_state_t *ss = scope_state_get();
    if (v && !view_takes_roll((uint8_t)view_mode_get(P(VIEW_MODE)))) {
        model_note(note, "Roll: Y-T only");
        return PS_REFUSED;
    }
    int32_t step = ss->roll_step;
    if (v) (void)model_boot_kept(P(TB_ROLLSTEP), &step);
    const uint8_t was_step = ss->roll_step;
    if ((v != 0) != ss->roll) {
        const prop_status_t s = roll_apply(v != 0, (uint8_t)step, note);
        if (s != PS_OK) return s;
    }
    view_record_moved(origin);
    if (ss->roll_step != was_step) model_changed_also(P(TB_ROLLSTEP), origin);
    return PS_OK;
}

int32_t tb_rollstep_get(const prop_desc_t *p) { (void)p; return scope_state_get()->roll_step; }
void    tb_rollstep_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->roll_step = (uint8_t)v; }
prop_status_t tb_rollstep_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)p; (void)origin;
    const scope_state_t *ss = scope_state_get();
    if (!ss->roll) { tb_rollstep_store(p, v); return PS_OK; }   /* used on the next roll */
    return roll_apply(true, (uint8_t)v, note);
}

/* The acquisition mode (dsp/acq_mode.h): the user's wish, normal or peak
 * records. Nothing is applied here: the acquisition task asks the core for
 * peak records while the wish, the view and the users allow it, and only a
 * core with op 0B (CAP_PEAK) is asked; without one the Oscilloscope
 * Settings page shows the row dimmed (osc_menu_ui.c), and a wish for peak
 * is kept and says so (the page's footer, the shell's answer). */
const char *const lbl_tb_acq[ACQ_MODE_COUNT] = { "Normal", "Peak" };
int32_t tb_acq_get(const prop_desc_t *p) { (void)p; return scope_state_get()->acq_mode; }
void    tb_acq_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->acq_mode = (uint8_t)v; }
bool model_acq_acts(void) { return HW->acq_core_peak == NULL || HW->acq_core_peak(); }
prop_status_t tb_acq_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin;
    tb_acq_store(p, v);
    if (v == ACQ_MODE_PEAK && !model_acq_acts())
        model_note(note, "Kept: core has no peak");
    return PS_OK;
}

/* ═══ scope entry: the stored SPI3 registers (model.h) ════════════════ */

bool model_scope_reapply(void (*between)(void))
{
    const scope_state_t *ss = scope_state_get();
    if (ss->roll) { if (HW->roll && !HW->roll()) return false; }
    else if (HW->timebase && !HW->timebase(ss->timebase_idx)) return false;
    if (between) between();
    if (HW->trigger_source && !HW->trigger_source()) return false;
    if (between) between();
    if (HW->trigger_level && !HW->trigger_level(ss->trigger.level)) return false;
    return true;
}

/* ═══ trig ═══════════════════════════════════════════════════════════ */

int32_t trig_mode_get(const prop_desc_t *p) { (void)p; return (int32_t)scope_state_get()->trigger.mode; }
void    trig_mode_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->trigger.mode = (trigger_mode_t)v; }

/* scope_apply_trigger_change, mode: selecting Single arms the one-shot. */
prop_status_t trig_mode_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    scope_state_t *ss = scope_state_get();
    trig_mode_store(p, v);
    /* Not for a self-cal run putting the user's mode back (ORIGIN_AUTO):
     * those runs wrote the mode alone. */
    if (v == TRIG_SINGLE && origin != ORIGIN_AUTO) {
        if (!ss->running) model_touch(PG_VIEW);      /* view.run */
        ss->running = true;
        if (HW->single_rearm) HW->single_rearm();
        model_note(note, "Await Trigger...");
    }
    return PS_OK;
}

int32_t trig_edge_get(const prop_desc_t *p) { (void)p; return (int32_t)scope_state_get()->trigger.edge; }
void    trig_edge_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->trigger.edge = (trigger_edge_t)v; }
prop_status_t trig_edge_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    trig_edge_store(p, v);      /* the MCU edge filter and the soft trigger: no register */
    return PS_OK;
}

int32_t trig_source_get(const prop_desc_t *p) { (void)p; return (int32_t)scope_state_get()->trigger.source; }
void    trig_source_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->trigger.source = (trigger_source_t)v; }

/* A channel that is off is refused (stock keeps the source on a live
 * channel too); then reg 0x06. */
prop_status_t trig_source_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin;
    scope_state_t *ss = scope_state_get();
    const bool on = (v == TRIG_SRC_CH2) ? ss->ch2.enabled : ss->ch1.enabled;
    if (!on) {
        model_note(note, v == TRIG_SRC_CH2 ? "CH2 is off" : "CH1 is off");
        return PS_REFUSED;
    }
    const trigger_source_t was = ss->trigger.source;
    trig_source_store(p, v);
    if (HW->trigger_source && !HW->trigger_source()) {
        ss->trigger.source = was;
        model_note(note, "reg 0x06 NOT SET");
        return PS_NOT_SET;
    }
    return PS_OK;
}

int32_t trig_level_get(const prop_desc_t *p) { (void)p; return scope_state_get()->trigger.level; }
void    trig_level_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->trigger.level = (int16_t)v; }

/* KA_TRIGLVL_STEP stored first; the one writer of reg 0x08 goes first here. */
prop_status_t trig_level_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin;
    if (HW->trigger_level && !HW->trigger_level((int16_t)v)) {
        model_note(note, "reg 0x08 NOT SET");
        return PS_NOT_SET;
    }
    trig_level_store(p, v);
    return PS_OK;
}

int32_t trig_code_get(const prop_desc_t *p) { (void)p; return HW->trigger_code ? HW->trigger_code() : 0; }

int32_t trig_held_get(const prop_desc_t *p) { (void)p; return (HW->single_done && HW->single_done()) ? 1 : 0; }

int32_t trig_x_get(const prop_desc_t *p) { (void)p; return scope_state_get()->trig_x; }
void    trig_x_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->trig_x = (int16_t)v; }
prop_status_t trig_x_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    trig_x_store(p, v);
    return PS_OK;
}

int32_t trig_soft_get(const prop_desc_t *p) { (void)p; return scope_state_get()->soft_trigger ? 1 : 0; }
void    trig_soft_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->soft_trigger = (v != 0); }
prop_status_t trig_soft_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    trig_soft_store(p, v);
    return PS_OK;
}

/* ═══ view ═══════════════════════════════════════════════════════════ */

/* view.mode: the scope's view (what the Display pane sets), values yt, xy,
 * fft, split, waterfall (view_mode_t, view_table.h). Roll is not one of
 * them: it is tb.roll, a source the views that take it draw. */
_Static_assert(VIEW_MODE_COUNT == MODEL_VIEW_MODE_MAX + 1u, "view.mode values = view_mode_t");
const char *const lbl_view_mode[VIEW_MODE_COUNT] = { "yt", "xy", "fft", "split", "waterfall" };

int32_t view_mode_get(const prop_desc_t *p)
{
    (void)p;
    switch (scope_view) {
    case SCOPE_VIEW_XY:        return VIEW_MODE_XY;
    case SCOPE_VIEW_FFT:       return VIEW_MODE_FFT;
    case SCOPE_VIEW_SPLIT:     return VIEW_MODE_SPLIT;
    case SCOPE_VIEW_WATERFALL: return VIEW_MODE_WATERFALL;
    default:                   return VIEW_MODE_YT;
    }
}

/* view.mode -> scope_view_t. */
static const uint8_t k_view_of[VIEW_MODE_COUNT] = {
    SCOPE_VIEW_TIME, SCOPE_VIEW_XY, SCOPE_VIEW_FFT, SCOPE_VIEW_SPLIT, SCOPE_VIEW_WATERFALL,
};

/* The settings record's view byte (offset 23, config.h) is the pair
 * (view.mode, tb.roll): 0 yt, 1 yt with roll, 2 xy, 3 fft, 4 split,
 * 5 waterfall. Older firmware reads the same byte with the same meaning (its
 * view.mode had roll as value 1), so a record means the same to both. */
#define VIEW_RECORD_YT_ROLL  1u     /* the byte of Y-T with the roll source */
static const uint8_t k_record_of_view[VIEW_MODE_COUNT] = {
    [VIEW_MODE_YT] = 0u, [VIEW_MODE_XY] = 2u, [VIEW_MODE_FFT] = 3u, [VIEW_MODE_SPLIT] = 4u,
    [VIEW_MODE_WATERFALL] = 5u,
};
static const uint8_t k_view_of_record[MODEL_VIEW_RECORD_MAX + 1u] = {
    [0] = VIEW_MODE_YT, [VIEW_RECORD_YT_ROLL] = VIEW_MODE_YT, [2] = VIEW_MODE_XY, [3] = VIEW_MODE_FFT,
    [4] = VIEW_MODE_SPLIT, [5] = VIEW_MODE_WATERFALL,
};
_Static_assert(sizeof k_view_of_record == MODEL_VIEW_RECORD_MAX + 1u, "one view per record byte");

uint8_t model_view_record_of(int32_t view, int32_t roll)
{
    if (view < 0 || view >= (int32_t)VIEW_MODE_COUNT) view = VIEW_MODE_YT;
    return (roll && view_takes_roll((uint8_t)view)) ? (uint8_t)VIEW_RECORD_YT_ROLL : k_record_of_view[view];
}

/* The record's view across a power cycle (model.h): both properties of the
 * byte are sticky keeps of the general boot apply (model_boot_keep). */
void model_view_boot_load(uint8_t raw)
{
    if (raw > MODEL_VIEW_RECORD_MAX) raw = 0u;
    model_boot_keep(P(TB_ROLL), raw == VIEW_RECORD_YT_ROLL, true);
    model_boot_keep(P(VIEW_MODE), k_view_of_record[raw], true);
}
void model_view_boot_forget(void)
{
    model_boot_forget(P(TB_ROLL));
    model_boot_forget(P(VIEW_MODE));
}
uint8_t model_view_record(void)
{
    int32_t v, r;
    if (!model_boot_kept(P(VIEW_MODE), &v)) v = view_mode_get(P(VIEW_MODE));
    if (!model_boot_kept(P(TB_ROLL), &r))   r = tb_roll_get(P(TB_ROLL));
    return model_view_record_of(v, r);
}
/* In table order, as model_boot_apply: tb.roll, then view.mode. */
bool model_view_boot_apply(void)
{
    const bool roll = model_boot_apply_one(P(TB_ROLL));
    const bool view = model_boot_apply_one(P(VIEW_MODE));
    return roll && view;
}

/* The record's view byte is one field of two properties: a change of
 * either (by its own setter, or by another setter moving view.mode) is the
 * user's view from then on, and drops the boot's keep of both
 * (model_view_boot_forget; not during the boot apply, whose verdict is read
 * at the end). */
static void view_record_moved(uint8_t origin)
{
    if (origin != ORIGIN_BOOT) model_view_boot_forget();
}

void view_mode_store(const prop_desc_t *p, int32_t v)
{
    (void)p;
    scope_view = (scope_view_t)k_view_of[v];
}

/* The pair in one word, so a reader on another task (the display) never
 * sees half a swap: a set builds the new pair and stores it once. */
typedef union {
    uint16_t word;
    uint8_t  half[VIEW_HALF_COUNT];
} view_pair_t;
_Static_assert(sizeof(view_pair_t) == sizeof(uint16_t), "the pair is one halfword store");
static volatile view_pair_t g_view_pair = { .half = { VIEW_HALF_UPPER_DEFAULT, VIEW_HALF_LOWER_DEFAULT } };

static view_pair_t view_pair_now(void)
{
    return (view_pair_t){ .word = g_view_pair.word };
}

/* The halves of split that came onto the screen with a change of view.mode
 * or of the pair (was_split, was: what was on screen before): each one's
 * bring-up beyond the pool split holds (HW->view_half_enter: X-Y's offset
 * outputs), on the input task as every view change. The one path of both
 * ways a half arrives: split coming on (view_mode_apply) and a half set to
 * another view while split is on (view_half_set). */
static void view_halves_arrive(bool was_split, view_pair_t was)
{
    if (!view_entry((uint8_t)view_mode_get(P(VIEW_MODE)))->pair || !HW->view_half_enter) return;
    const view_pair_t now = view_pair_now();
    for (uint8_t h = 0; h < VIEW_HALF_COUNT; h++) {
        const uint8_t v = now.half[h];
        const bool shown = was_split && (was.half[VIEW_HALF_UPPER] == v || was.half[VIEW_HALF_LOWER] == v);
        if (!shown) HW->view_half_enter(v);
    }
}

/* The scope view through its owner (scope_view_select claims or releases
 * the shared pool); with no owner bound, the pure part. */
static bool view_switch(uint8_t view)
{
    if (HW->view_select) return HW->view_select(view);
    scope_view = (scope_view_t)view;
    return true;
}

/* The Display pane's selection (osc_menu_ui.c display_select calls this
 * setter), in two steps, the first undone if the second is refused, so a
 * failure leaves the old view: roll off first when the new view does not
 * take it (split needs it off, as channel_change does), then the view. */
static prop_status_t view_mode_apply(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    scope_state_t *ss = scope_state_get();
    const int32_t was = view_mode_get(p);
    if (v == was) return PS_OK;
    const bool roll_off = ss->roll && !view_takes_roll((uint8_t)v);
    const view_pair_t pair = view_pair_now();

    if (roll_off && roll_apply(false, ss->roll_step, note) != PS_OK)
        return PS_NOT_SET;
    if (!view_switch(k_view_of[v])) {
        if (roll_off) (void)roll_apply(true, ss->roll_step, NULL);
        model_note(note, "view NOT SET");
        return PS_NOT_SET;
    }
    if (roll_off) model_changed_also(P(TB_ROLL), origin);
    view_halves_arrive(view_entry((uint8_t)was)->pair, pair);
    return PS_OK;
}
prop_status_t view_mode_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    /* The user's own choice (the view in force included) replaces a view the
     * boot kept but could not show. */
    const prop_status_t s = view_mode_apply(p, v, origin, note);
    if (s == PS_OK) view_record_moved(origin);
    return s;
}

/* view.upper, view.lower (arg = view_half_t): the views of split's two
 * halves, values those of view.mode. Only a view that can be a half
 * (view_table.h: it has a drawer for a pane of any height). The two halves
 * never show the same view: a view keeps one set of state for what it drew
 * (the Y-T bands the cursors read, the trigger placement, the window
 * columns, the popup hole), so a half set to the other half's view swaps
 * them, and either pair is one set away from the other. Split on screen
 * redraws when its pair changes (the pair is in the scope's layout epoch). */
_Static_assert(VIEW_HALF_UPPER_DEFAULT == VIEW_MODE_YT && VIEW_HALF_LOWER_DEFAULT == VIEW_MODE_FFT,
               "view.upper / view.lower defaults = model_table.h's def column");
_Static_assert(VIEW_HALF_UPPER == 0 && VIEW_HALF_LOWER == 1, "view.upper arg 0, view.lower arg 1");
void model_view_pair(uint8_t half[2])
{
    const view_pair_t pr = view_pair_now();
    half[VIEW_HALF_UPPER] = pr.half[VIEW_HALF_UPPER];
    half[VIEW_HALF_LOWER] = pr.half[VIEW_HALF_LOWER];
}

int32_t view_half_get(const prop_desc_t *p) { return view_pair_now().half[p->arg]; }
void    view_half_store(const prop_desc_t *p, int32_t v)
{
    view_pair_t pr = view_pair_now();
    pr.half[p->arg] = (uint8_t)v;
    g_view_pair.word = pr.word;
}
prop_status_t view_half_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    if (!view_is_half((uint8_t)v)) {
        model_note(note, "not a view for a half");
        return PS_REFUSED;
    }
    const view_pair_t was = view_pair_now();
    view_pair_t pr = was;
    const uint8_t other = (uint8_t)(VIEW_HALF_COUNT - 1u - p->arg);
    const bool swap = pr.half[other] == (uint8_t)v;
    if (swap) pr.half[other] = pr.half[p->arg];
    pr.half[p->arg] = (uint8_t)v;
    g_view_pair.word = pr.word;
    if (swap) model_changed_also(other == VIEW_HALF_UPPER ? P(VIEW_UPPER) : P(VIEW_LOWER), origin);
    view_halves_arrive(view_entry((uint8_t)view_mode_get(P(VIEW_MODE)))->pair, was);
    return PS_OK;
}

const char *const lbl_view_persist[5] = { "off", "500ms", "1s", "2s", "inf" };

int32_t view_persist_get(const prop_desc_t *p)
{
    (void)p;
    if (!persist_enabled) return PERSIST_OFF;
    return HW->persist_mode ? HW->persist_mode() : PERSIST_OFF;
}
void view_persist_store(const prop_desc_t *p, int32_t v)
{
    (void)p; (void)v;
    /* Not restored at boot on purpose (settings_store.c): turning
     * persistence on claims the shared pool and evicts the FFT. A store
     * leaves it off; only the setter turns it on. */
}
/* persist_select: off releases the pool; on claims it (a spectrum view
 * goes back to Y-T first). */
prop_status_t view_persist_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)p;
    if (v == PERSIST_OFF) {
        if (HW->persist_off) HW->persist_off();
        return PS_OK;
    }
    const int32_t view_was = view_mode_get(P(VIEW_MODE));
    const bool on = HW->persist_on && HW->persist_on((uint8_t)v);
    if (view_mode_get(P(VIEW_MODE)) != view_was) {               /* a spectrum view went back to Y-T */
        model_changed_also(P(VIEW_MODE), origin);
        view_record_moved(origin);
    }
    if (!on) {
        model_note(note, "No memory for persistence");
        return PS_NOT_SET;
    }
    return PS_OK;
}

/* view.math: 0 = off, 1 + math_op_t. Off keeps math_op (the Math pane does). */
const char *const lbl_view_math[1 + MATH_COUNT] = {
    "off", "A+B", "A-B", "A*B", "A/B", "-A", "-B", "|A|", "|B|",
};
int32_t view_math_get(const prop_desc_t *p) { (void)p; return math_enabled ? 1 + (int32_t)math_op : 0; }
void view_math_store(const prop_desc_t *p, int32_t v)
{
    (void)p;
    if (v == 0) { math_enabled = false; return; }
    math_op = (uint8_t)(v - 1);
    math_enabled = true;
}
prop_status_t view_math_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    view_math_store(p, v);
    return PS_OK;
}

const char *const lbl_view_cursor[CURSOR_MODE_COUNT] = { "off", "time", "volt", "both" };

/* The pairs of lines mode m shows: the time pair, the level pair. */
static bool cursor_shows_time(cursor_mode_t m)  { return m == CURSOR_VERTICAL || m == CURSOR_BOTH; }
static bool cursor_shows_level(cursor_mode_t m) { return m == CURSOR_HORIZONTAL || m == CURSOR_BOTH; }

/* A pair that comes onto the screen (view.cursor shows it now, or roll
 * swaps the time pair): each of its lines that is off the plot, or has no
 * place on it, goes to its default place at the scale on the screen
 * (scope_cursor_place). */
static void cursor_pairs_arrive(bool time, bool level)
{
    if (!(time || level) || !HW->cursor_axes) return;
    scope_cursor_axes_t ax;
    HW->cursor_axes(&ax);
    cursor_state_t *c = &scope_state_get()->cursor;
    if (time)  scope_cursor_place(&ax, CURSOR_SEL_V1, ax.roll ? c->roll_ms : c->t_tick);
    if (level) scope_cursor_place(&ax, CURSOR_SEL_H1, c->level_uv);
}
int32_t view_cursor_get(const prop_desc_t *p) { (void)p; return (int32_t)scope_state_get()->cursor.mode; }
/* cursor_select: the horizontal pair starts on H1, the others on V1. */
void view_cursor_store(const prop_desc_t *p, int32_t v)
{
    (void)p;
    cursor_state_t *c = &scope_state_get()->cursor;
    c->mode   = (cursor_mode_t)v;
    c->active = (c->mode == CURSOR_HORIZONTAL) ? CURSOR_SEL_H1 : CURSOR_SEL_V1;
}
prop_status_t view_cursor_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    const cursor_mode_t was = scope_state_get()->cursor.mode;
    view_cursor_store(p, v);
    const cursor_mode_t now = scope_state_get()->cursor.mode;
    cursor_pairs_arrive(!cursor_shows_time(was) && cursor_shows_time(now),
                        !cursor_shows_level(was) && cursor_shows_level(now));
    return PS_OK;
}

int32_t view_ts_get(const prop_desc_t *p) { (void)p; return scope_state_get()->true_scale ? 1 : 0; }
void    view_ts_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->true_scale = (v != 0); }
prop_status_t view_ts_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    view_ts_store(p, v);
    return PS_OK;
}

int32_t view_mh_get(const prop_desc_t *p) { (void)p; return scope_state_get()->prm_hidden ? 1 : 0; }
void    view_mh_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->prm_hidden = (v != 0); }
prop_status_t view_mh_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    view_mh_store(p, v);
    return PS_OK;
}

/* view.splithide: split's own long PRM (view_table.h view_results_t); hidden
 * by default. */
_Static_assert(VIEW_SPLIT_RESULTS_HIDDEN_DEFAULT == 1, "view.splithide default = model_table.h's def column");
int32_t view_sh_get(const prop_desc_t *p) { (void)p; return scope_state_get()->split_prm_hidden ? 1 : 0; }
void    view_sh_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->split_prm_hidden = (v != 0); }
prop_status_t view_sh_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    view_sh_store(p, v);
    return PS_OK;
}

int32_t view_run_get(const prop_desc_t *p) { (void)p; return scope_state_get()->running ? 1 : 0; }
void    view_run_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->running = (v != 0); }
/* The OK key's RUN/STOP, for every route (`set view.run off` is the key):
 *   - on, in SINGLE with the scope stopped or its one record taken: stock's
 *     SINGLE is STOPPED after the capture (0x0802163E) and RUN re-arms it;
 *     the value may already be on (the key path: a set of the value in
 *     force still runs the setter);
 *   - off: the ranges of the record on screen are latched for the zoom of
 *     the held record (scope_ui_paused_latch, C14).
 * ORIGIN_AUTO (a self-cal run starting or putting the user's state back)
 * is the plain flag: no re-arm, no latch, as those runs always wrote it. */
prop_status_t view_run_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)p;
    scope_state_t *ss = scope_state_get();
    const bool was = ss->running;
    if (origin == ORIGIN_AUTO) { ss->running = (v != 0); return PS_OK; }
    if (v != 0) {
        const bool rearm = ss->trigger.mode == TRIG_SINGLE &&
                           (!was || (HW->single_done && HW->single_done()));
        ss->running = true;
        if (rearm) {
            if (HW->single_rearm) HW->single_rearm();
            model_note(note, "Await Trigger...");
        }
    } else {
        ss->running = false;
        if (was && HW->paused_latch) HW->paused_latch();
    }
    return PS_OK;
}

/* The cursor the arrows move. It must be a line of the pair view.cursor
 * shows: v1 / v2 with the time pair, h1 / h2 with the level pair, any of
 * the four with both. */
const char *const lbl_view_cursel[4] = { "v1", "v2", "h1", "h2" };
_Static_assert(CURSOR_SEL_V1 == 0 && CURSOR_SEL_V2 == 1 && CURSOR_SEL_H1 == 2 && CURSOR_SEL_H2 == 3,
               "view.cursel values = cursor_sel_t");
int32_t view_cursel_get(const prop_desc_t *p) { (void)p; return (int32_t)scope_state_get()->cursor.active; }
void    view_cursel_store(const prop_desc_t *p, int32_t v) { (void)p; scope_state_get()->cursor.active = (cursor_sel_t)v; }
prop_status_t view_cursel_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin;
    const cursor_mode_t m = scope_state_get()->cursor.mode;
    if (v == view_cursel_get(p)) return PS_OK;      /* get then set is the identity (a profile replays) */
    const bool is_v = (v == CURSOR_SEL_V1 || v == CURSOR_SEL_V2);
    const bool ok = (m == CURSOR_BOTH) || (m == CURSOR_VERTICAL && is_v) || (m == CURSOR_HORIZONTAL && !is_v);
    if (!ok) {
        model_note(note, m == CURSOR_OFF ? "cursors are off" : "not in view.cursor");
        return PS_REFUSED;
    }
    view_cursel_store(p, v);
    return PS_OK;
}

/* The time views' cursor lines, each in the unit of what it marks
 * (cursor_state_t, scope_cursor.h): view.curt1 / curt2 the Y-T times in
 * ticks, view.curr1 / curr2 roll's in ms, view.cury1 / cury2 the levels in
 * microvolts; arg = the line of the pair. Kept whatever view.cursor is (a
 * line keeps its place while the cursors are off); a shell set takes any
 * value in range, on the plot or not. */
_Static_assert(SCOPE_CURSOR_TIME_MAX == 1505000000 && SCOPE_CURSOR_ROLL_MIN_MS == -240800 &&
               SCOPE_CURSOR_LEVEL_MAX == 2048000000,
               "view.curt +-1505000000, view.curr -240800..0, view.cury +-2048000000, each starting at "
               "its low end (scope_state_init): model_table.h holds literals");
int32_t view_curt_get(const prop_desc_t *p) { return scope_state_get()->cursor.t_tick[p->arg]; }
void    view_curt_store(const prop_desc_t *p, int32_t v) { scope_state_get()->cursor.t_tick[p->arg] = v; }
prop_status_t view_curt_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    view_curt_store(p, v);
    return PS_OK;
}
int32_t view_curr_get(const prop_desc_t *p) { return scope_state_get()->cursor.roll_ms[p->arg]; }
void    view_curr_store(const prop_desc_t *p, int32_t v) { scope_state_get()->cursor.roll_ms[p->arg] = v; }
prop_status_t view_curr_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    view_curr_store(p, v);
    return PS_OK;
}
int32_t view_cury_get(const prop_desc_t *p) { return scope_state_get()->cursor.level_uv[p->arg]; }
void    view_cury_store(const prop_desc_t *p, int32_t v) { scope_state_get()->cursor.level_uv[p->arg] = v; }
prop_status_t view_cury_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    view_cury_store(p, v);
    return PS_OK;
}

/* view.curf1 / curf2 (bin of the transform) and curl1 / curl2 (tenths of a
 * dB): the same four lines on a spectrum, arg = cursor_sel_t. */
_Static_assert(SPECTRUM_CURSOR_BIN_MIN == 1 && SPECTRUM_CURSOR_BIN_MAX == 2047 &&
               SPECTRUM_CURSOR_LEVEL_MAX == 2000 &&
               SPECTRUM_CURSOR_BIN1_DEFAULT == 683 && SPECTRUM_CURSOR_BIN2_DEFAULT == 1365 &&
               SPECTRUM_CURSOR_LEVEL1_DEFAULT == 400 && SPECTRUM_CURSOR_LEVEL2_DEFAULT == 200,
               "view.curf 1..2047 (683, 1365), view.curl +-2000 (400, 200): model_table.h holds literals");
int32_t view_scurpos_get(const prop_desc_t *p)
{
    const spectrum_cursor_t *c = &scope_state_get()->spectrum_cursor;
    switch (p->arg) {
    case CURSOR_SEL_V1: return c->bin[0];
    case CURSOR_SEL_V2: return c->bin[1];
    case CURSOR_SEL_H1: return c->level[0];
    default:            return c->level[1];
    }
}
void view_scurpos_store(const prop_desc_t *p, int32_t v)
{
    spectrum_cursor_t *c = &scope_state_get()->spectrum_cursor;
    switch (p->arg) {
    case CURSOR_SEL_V1: c->bin[0] = (uint16_t)v; break;
    case CURSOR_SEL_V2: c->bin[1] = (uint16_t)v; break;
    case CURSOR_SEL_H1: c->level[0] = (int16_t)v; break;
    default:            c->level[1] = (int16_t)v; break;
    }
}
prop_status_t view_scurpos_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    view_scurpos_store(p, v);
    return PS_OK;
}

/* ═══ il (fpga.c keeps the state; typed at the ops boundary) ═════════ */

int32_t il_enabled_get(const prop_desc_t *p) { (void)p; return (HW->il_enabled && HW->il_enabled()) ? 1 : 0; }
void    il_enabled_store(const prop_desc_t *p, int32_t v) { (void)p; if (HW->il_enable) (void)HW->il_enable(v != 0); }
prop_status_t il_enabled_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)p; (void)origin;
    if (!HW->il_enable || !HW->il_enable(v != 0)) { model_note(note, "interleave NOT SET"); return PS_NOT_SET; }
    return PS_OK;
}

static void il_corr(gain_e6_t *g, int32_t *o)
{
    g->e6 = 1000000;
    *o = 0;
    if (HW->il_corr_get) HW->il_corr_get(g, o);
}

int32_t il_gain_get(const prop_desc_t *p)   { (void)p; gain_e6_t g; int32_t o; il_corr(&g, &o); return g.e6; }
int32_t il_offset_get(const prop_desc_t *p) { (void)p; gain_e6_t g; int32_t o; il_corr(&g, &o); return o; }

/* fpga_interleave_corr_set replaces the whole level map: it drops the
 * piecewise knots (`fpga interleave cal piecewise`, a usercal record). So a
 * set never calls it for the value the pair already has (get then set is the
 * identity, a readable profile round-trips), and a change is refused while
 * knots are active rather than reducing the map to a line without a word:
 * `cal user clear` (or `set il.knots 0`) first. */
static prop_status_t il_corr_apply(gain_e6_t g, int32_t o, prop_note_t *note)
{
    gain_e6_t g0; int32_t o0;
    il_corr(&g0, &o0);
    if (g.e6 == g0.e6 && o == o0) return PS_OK;
    if (HW->il_knots && HW->il_knots()) { model_note(note, "piecewise cal: clear it"); return PS_REFUSED; }
    if (!HW->il_corr_set || !HW->il_corr_set(g, o)) { model_note(note, "correction NOT SET"); return PS_NOT_SET; }
    return PS_OK;
}
void il_gain_store(const prop_desc_t *p, int32_t v)
{
    (void)p; gain_e6_t g; int32_t o; il_corr(&g, &o); g.e6 = v; (void)il_corr_apply(g, o, NULL);
}
void il_offset_store(const prop_desc_t *p, int32_t v)
{
    (void)p; gain_e6_t g; int32_t o; il_corr(&g, &o); (void)il_corr_apply(g, v, NULL);
}
prop_status_t il_gain_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)p; (void)origin; gain_e6_t g; int32_t o; il_corr(&g, &o); g.e6 = v;
    return il_corr_apply(g, o, note);
}
prop_status_t il_offset_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)p; (void)origin; gain_e6_t g; int32_t o; il_corr(&g, &o);
    return il_corr_apply(g, v, note);
}

/* il.knots: how many knots the piecewise level map has (0 = the line
 * il.gain / il.offset alone). The map itself is made by `fpga interleave cal
 * piecewise` and saved with `cal user save`; it has no value a set could
 * give it. A set of 0 drops it and keeps the line, through the owner's own
 * call (fpga_interleave_corr_set replaces the whole map), so that il.gain
 * and il.offset can be set afterwards (set il.knots=0 il.gain=.. il.offset=..:
 * what the retired `fpga interleave corr` did in one step). The value
 * it has is accepted and does nothing; any other is refused. The store is
 * empty on purpose: loading defaults or a
 * profile must never drop a calibration. */
_Static_assert(IL_KNOTS_MAX == 5u, "il.knots 0..5");
int32_t il_knots_get(const prop_desc_t *p) { (void)p; return HW->il_knots ? HW->il_knots() : 0; }
void    il_knots_store(const prop_desc_t *p, int32_t v) { (void)p; (void)v; }
prop_status_t il_knots_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin;
    if (v == il_knots_get(p)) return PS_OK;         /* get then set is the identity (a profile replays) */
    if (v != 0) { model_note(note, "only 0: drop the map"); return PS_REFUSED; }
    gain_e6_t g; int32_t o;
    il_corr(&g, &o);
    if (!HW->il_corr_set || !HW->il_corr_set(g, o)) { model_note(note, "map NOT dropped"); return PS_NOT_SET; }
    return PS_OK;
}

int32_t il_skew_get(const prop_desc_t *p) { (void)p; return HW->il_skew_get ? HW->il_skew_get().ppm : 0; }
void il_skew_store(const prop_desc_t *p, int32_t v)
{
    (void)p; ppm_period_t s = { v }; if (HW->il_skew_set) (void)HW->il_skew_set(s);
}
prop_status_t il_skew_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)p; (void)origin;
    ppm_period_t s = { v };
    if (!HW->il_skew_set || !HW->il_skew_set(s)) { model_note(note, "skew NOT SET"); return PS_NOT_SET; }
    return PS_OK;
}

/* ═══ mask (the acquisition task applies posted requests) ══════════ */

static void mask_now(uint8_t *v, uint8_t *h, bool *sf)
{
    *v = 8u; *h = 2u; *sf = true;     /* scope_mask.c's initial values */
    if (HW->mask_get) HW->mask_get(v, h, sf);
}

/* The two tolerances are ONE request (SCOPE_MASK_REQ_TOL carries both), and
 * the acquisition task applies it later. So the pair a set builds on is the
 * newest one asked for, not the applied one:
 *   - staged: set in this request and not posted yet (a `set mask.tolv=3
 *     mask.tolh=2` posts once, after its last pair: model_mask_commit);
 *   - wanted: posted and not acknowledged yet (a second set, or a second
 *     key press, builds on the request in flight; the mailbox keeps only
 *     the newest request, so posting on top of it is exactly right);
 *   - else what the mask reports.
 * Until 2026-11-14 each set read the applied pair: with a slow acquisition
 * task the second post carried the old first value. */
static struct { bool staged, wanted; uint8_t v, h; } g_mask_tol;

static void mask_tol_base(uint8_t *v, uint8_t *h)
{
    bool sf;
    if (g_mask_tol.wanted && !(HW->mask_tol_pending && HW->mask_tol_pending()))
        g_mask_tol.wanted = false;                   /* acknowledged: the mask has it */
    if (g_mask_tol.staged || g_mask_tol.wanted) { *v = g_mask_tol.v; *h = g_mask_tol.h; return; }
    mask_now(v, h, &sf);
}

int32_t mask_tolv_get(const prop_desc_t *p) { (void)p; uint8_t v, h; mask_tol_base(&v, &h); return v; }
int32_t mask_tolh_get(const prop_desc_t *p) { (void)p; uint8_t v, h; mask_tol_base(&v, &h); return h; }
int32_t mask_stopfail_get(const prop_desc_t *p) { (void)p; uint8_t v, h; bool s; mask_now(&v, &h, &s); return s; }

prop_status_t model_mask_commit(prop_note_t *note)
{
    if (!g_mask_tol.staged) return PS_OK;
    g_mask_tol.staged = false;
    if (!HW->mask_tol || !HW->mask_tol(g_mask_tol.v, g_mask_tol.h)) {
        model_note(note, "mask request NOT posted");
        return PS_NOT_SET;
    }
    g_mask_tol.wanted = true;
    model_note(note, "posted");
    return PS_OK;
}

static prop_status_t mask_post_tol(int32_t tv, int32_t th, prop_note_t *note)
{
    g_mask_tol.staged = true;
    g_mask_tol.v = (uint8_t)tv;
    g_mask_tol.h = (uint8_t)th;
    if (model_in_batch()) { model_note(note, "posted"); return PS_OK; }
    return model_mask_commit(note);
}
void mask_tolv_store(const prop_desc_t *p, int32_t x) { (void)p; (void)mask_post_tol(x, mask_tolh_get(p), NULL); }
void mask_tolh_store(const prop_desc_t *p, int32_t x) { (void)p; (void)mask_post_tol(mask_tolv_get(p), x, NULL); }
/* mask_adjust_tol: tolerances are kept for the next teach even with no mask. */
prop_status_t mask_tolv_set(const prop_desc_t *p, int32_t x, uint8_t origin, prop_note_t *note)
{
    (void)origin; return mask_post_tol(x, mask_tolh_get(p), note);
}
prop_status_t mask_tolh_set(const prop_desc_t *p, int32_t x, uint8_t origin, prop_note_t *note)
{
    (void)origin; return mask_post_tol(mask_tolv_get(p), x, note);
}
void mask_stopfail_store(const prop_desc_t *p, int32_t x) { (void)p; if (HW->mask_stopfail) (void)HW->mask_stopfail(x != 0); }
prop_status_t mask_stopfail_set(const prop_desc_t *p, int32_t x, uint8_t origin, prop_note_t *note)
{
    (void)p; (void)origin;
    if (!HW->mask_stopfail || !HW->mask_stopfail(x != 0)) { model_note(note, "mask request NOT posted"); return PS_NOT_SET; }
    model_note(note, "posted");
    return PS_OK;
}

const char *const lbl_mask_state[3] = { "empty", "teaching", "ready" };
int32_t mask_state_get(const prop_desc_t *p)   { (void)p; return HW->mask_state ? HW->mask_state() : 0; }
int32_t mask_hold_get(const prop_desc_t *p)    { (void)p; return (HW->mask_hold && HW->mask_hold()) ? 1 : 0; }
int32_t mask_pending_get(const prop_desc_t *p) { (void)p; return (HW->mask_pending && HW->mask_pending()) ? 1 : 0; }
