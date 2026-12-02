/*
 * OpenScope 2C53T - the Bus instrument's screen. See bus_screen.h.
 */
#include "bus_screen.h"
#include <stdio.h>
#include "model.h"
#include "theme.h"
#include "softkey.h"
#include "fpga_bus.h"
#include "bus_setup.h"
#include "bus_auto.h"
#include "bus_trig_screen.h"
#include "fpga_can_regs.h"   /* FPGA_CAN_WIN_SLOTS: the edges view's choice */
#include "bus_data.h"        /* the baseline's state and the database: what the lists show */


#define BUS_SCREEN_MIN_FRAMES  5u    /* at most one repaint per 250 ms (50 ms display ticks): counts stay readable */

/* ── the unit the trace shows: the input task moves it, the display task reads it ──────────────────────────────── */

/* LEFT / RIGHT: units (a CAN frame, ...) from the trigger's, kept from one waveform to the next (running, the same
 * unit of the pattern stays on the band). Written by the input task only; the page clamps it to the units there are. */
static volatile int8_t sel_delta;

int bus_screen_sel_delta(void) { return sel_delta; }

/* The edges view: LEFT / RIGHT choose the edge window shown (the page clamps it to the windows there are). */
static volatile uint8_t edge_sel;

int bus_screen_edge_sel(void) { return edge_sel; }

static void edge_step(int dir)
{
    int e = (int)edge_sel + dir;
    if (e < 0) e = 0;
    if (e >= (int)FPGA_CAN_WIN_SLOTS) e = (int)FPGA_CAN_WIN_SLOTS - 1;
    edge_sel = (uint8_t)e;
}

/* the units the trace last showed either side of its trigger's (bus_ui.c sets them as it paints) */
static volatile uint8_t sel_before, sel_after;

void bus_screen_sel_limits(unsigned before, unsigned after)
{
    sel_before = (uint8_t)before;
    sel_after = (uint8_t)after;
}

void bus_screen_sel_reset(void)
{
    sel_delta = 0;
    edge_sel = 0;
}

static void sel_step(int dir)
{
    int d = sel_delta + dir;                    /* within the units the waveform on the screen has */
    if (d < -(int)sel_before) d = -(int)sel_before;
    if (d > (int)sel_after) d = (int)sel_after;
    sel_delta = (int8_t)d;
}

/* ── the softkey bar (status_bar.c draws it, main.c repaints it on bus_softkeys_epoch) ─────────────────────────── */

static void v_view(char *b, uint8_t n)    { prop_format(P(BUS_VIEW), bus_setup_view_shown(&bus_setup), b, n); }
/* the next view this bus has (bus_view_valid), round */
static void p_view(void)
{
    const bool can = bus_setup_is_can(&bus_setup);
    uint8_t v = bus_setup_view_shown(&bus_setup);
    do v = (uint8_t)((v + 1u) % BUS_VIEW_COUNT); while (!bus_view_valid(can, v));
    (void)prop_set_local(P(BUS_VIEW), v, ORIGIN_KEY, NULL);
}
static void v_capture(char *b, uint8_t n) { prop_format(P(BUS_CAPTURE), bus_setup.capture, b, n); }
static void p_single(void)                { (void)prop_set_local(P(BUS_CAPTURE), BUS_CAPTURE_SINGLE, ORIGIN_KEY, NULL); }
static void v_trigger(char *b, uint8_t n)
{
    if (!bus_setup.match) { snprintf(b, n, "off"); return; }
    can_key_text(bus_setup.mid, b, n);
}
static void p_trigger(void)               { (void)screen_push(SCR_BUS_TRIG); }   /* the direct pick */
static void v_mark(char *b, uint8_t n)    { snprintf(b, n, "%u", fpga_bus_marks()); }
/* "I acted now": a mark in the records the computer gets; one not made says so */
static void p_mark(void)
{
    if (!fpga_bus_mark(BUS_MARK_SRC_KEY, NULL, NULL)) scope_show_popup("Mark NOT made (busy)");
}

/* The baseline: off, learn, compare, off again (bus.base wraps); what the step did, in a popup when it says something */
static void v_base(char *b, uint8_t n)   { prop_format(P(BUS_BASE), bus_setup.base, b, n); }   /* the time: the page */
/* bus.base set from the key; what the step said (a refusal, a remark), in a popup with the prefix given */
static prop_status_t base_set(uint8_t to, const char *what)
{
    prop_note_t note = { "" };
    const prop_status_t st = prop_set_local(P(BUS_BASE), to, ORIGIN_KEY, &note);
    if (st != PS_OK || note.text[0] || what) {
        char pop[64];
        snprintf(pop, sizeof pop, "Base: %s%s%s", what ? what : "", st != PS_OK ? "NOT changed: " : "", note.text);
        scope_show_popup(pop);
    }
    return st;
}
/* Base, one key for the whole work (its long press is a global mode shortcut, key_model.c): off -> compare (with the
 * baseline in memory, else the newest saved one; none: learning starts instead); compare -> learn a new one (the
 * baseline in use stays until the new learn ends); learn -> compare with what was learned (a learn too short to keep
 * goes back to the baseline it replaced: bus_data.h). Off: leaving Bus, or bus.base from the shell. */
static void p_base(void)
{
    if (bus_setup.base == BUS_BASE_COMPARE) { (void)base_set(BUS_BASE_LEARN, "learning (Base when done) "); return; }
    if (bus_setup.base == BUS_BASE_LEARN)   { (void)base_set(BUS_BASE_COMPARE, NULL); return; }
    prop_note_t note = { "" };
    if (prop_set_local(P(BUS_BASE), BUS_BASE_COMPARE, ORIGIN_KEY, &note) != PS_OK)
        (void)base_set(BUS_BASE_LEARN, "none to compare with: learning (Base when done) ");
    else scope_show_popup("Base: comparing (Base again: learn a new one)");
}

/* CAN: the trace (Single takes one frame) and the lists of IDs and signals (Base: learn the bus, then compare); another
 * bus: its trace (Single) and its status page; no trigger to pick (the bus core matches CAN frames only), so no label
 * for it (a label must do something visible: softkey.h) */
static const softkey_bar_t bus_bar_can = { {
    { "View",    v_view,    p_view,    NULL },
    { "Single",  v_capture, p_single,  NULL },
    { "Trigger", v_trigger, p_trigger, NULL },
    { "Mark",    v_mark,    p_mark,    NULL },
} };
static const softkey_bar_t bus_bar_can_list = { {
    { "View",    v_view,    p_view,    NULL },
    { "Base",    v_base,    p_base,    NULL },
    { "Trigger", v_trigger, p_trigger, NULL },
    { "Mark",    v_mark,    p_mark,    NULL },
} };
static const softkey_bar_t bus_bar_other = { {
    { "View",    v_view,    p_view,    NULL },
    { "Single",  v_capture, p_single,  NULL },
    { NULL, NULL, NULL, NULL },
    { "Mark",    v_mark,    p_mark,    NULL },
} };
static const softkey_bar_t bus_bar_other_list = { {
    { "View",    v_view,    p_view,    NULL },
    { NULL, NULL, NULL, NULL },
    { NULL, NULL, NULL, NULL },
    { "Mark",    v_mark,    p_mark,    NULL },
} };

/* any bus.view: one this bus has not (bus_view_valid) shows the trace (bus_setup_view_shown), so it has the trace's bar */
const softkey_bar_t *bus_screen_bar_for(bool can, uint8_t view)
{
    if (!can) return view == BUS_VIEW_IDS ? &bus_bar_other_list : &bus_bar_other;
    return view == BUS_VIEW_IDS || view == BUS_VIEW_SIGNALS ? &bus_bar_can_list : &bus_bar_can;
}

const softkey_bar_t *bus_screen_bar(void)
{
    if (screen_is_open(SCR_BUS_TRIG)) return bus_trig_bar();
    return bus_screen_bar_for(bus_setup_is_can(&bus_setup), bus_setup.view);
}
uint32_t bus_softkeys_epoch(void) { return softkey_bar_epoch(bus_screen_bar()); }   /* it hashes the labels too */

/* ── input task ────────────────────────────────────────────────────── */

/* The lists (the IDs, the signals): the display task places them (bus_ui.c); the keys only say what they want: a
 * page on (LEFT / RIGHT). The trigger's row comes into view by itself when the trigger changes. */
static volatile int32_t list_pages;
int32_t  bus_screen_list_pages(void) { return list_pages; }

/* UP / DOWN: the match trigger to the previous / next ID of the catalog (past either end: off); the ID is set
 * before the match is turned on, so the core never takes a stale ID. */
static void step(int dir)
{
    can_step_t to;
    if (!fpga_bus_catalog_step(bus_setup.match, bus_setup.mid, dir, &to)) return;   /* no catalog */
    if (to.on && to.key != bus_setup.mid) (void)prop_set_local(P(BUS_MID), (int32_t)to.key, ORIGIN_KEY, NULL);
    if (to.on != bus_setup.match) (void)prop_set_local(P(BUS_MATCH), to.on, ORIGIN_KEY, NULL);
}

/* LEFT / RIGHT: the edge (edges view), a page of the list (IDs, signals), else the frame on the trace */
static void side_step(int dir)
{
    const uint8_t view = bus_setup_view_shown(&bus_setup);
    if (view == BUS_VIEW_EDGES) edge_step(dir);
    else if (view == BUS_VIEW_IDS || view == BUS_VIEW_SIGNALS) list_pages += dir;
    else sel_step(dir);
}

/* AUTO: the levels of every probe, the CAN wire of every CAN probe (bus_auto); what came of it in a popup. */
static void auto_level(void)
{
    char msg[96];
    (void)bus_auto(true, msg, sizeof msg);
    char pop[104];
    snprintf(pop, sizeof pop, "AUTO:%s", msg[0] ? msg : " nothing to measure");
    scope_show_popup(pop);
}

static scr_res_t b_key(scr_key_t k)
{
    if (k.is_long) return SCR_HANDLED;
    const int8_t slot = softkey_slot_for_button(k.btn);   /* the four keys under the screen do what the bar says */
    if (slot >= 0) { (void)softkey_bar_press(bus_screen_bar(), slot); return SCR_DRAW_FULL; }   /* a page may open */
    switch (k.btn) {
    case BTN_MENU:
        (void)prop_set_local(P(SYS_MODE), (int32_t)MODE_HOME, ORIGIN_KEY, NULL);
        break;                                  /* the mode switch repaints */
    case BTN_UP:    step(-1); break;
    case BTN_DOWN:  step(+1); break;
    case BTN_LEFT:  side_step(-1); return SCR_DRAW;
    case BTN_RIGHT: side_step(+1); return SCR_DRAW;
    case BTN_OK:                                /* run / stop (a single taken or waiting: run) */
        (void)prop_set_local(P(BUS_CAPTURE), bus_setup.capture == BUS_CAPTURE_RUN ? BUS_CAPTURE_STOP : BUS_CAPTURE_RUN,
                             ORIGIN_KEY, NULL);
        break;
    case BTN_AUTO:  auto_level(); break;
    default: break;
    }
    return SCR_HANDLED;
}

/* ── display task ──────────────────────────────────────────────────── */

static uint32_t b_epoch(void);
static uint32_t s_tick_frame, s_painted_epoch;
static bool s_painted;

static void b_draw(scr_paint_t how, uint32_t frame)
{
    (void)frame;
    bus_ui_draw(how != SCR_PAINT_UPDATE);
    s_painted = true;
    s_painted_epoch = b_epoch();
}

/* Everything the page shows: the bus.* values (their epoch), the driver's counts, the newest record, the catalog,
 * the waveform and the frame chosen on it. */
static uint32_t b_epoch(void)
{
    fpga_bus_stats_t st;
    fpga_bus_stats(&st);
    bus_rec_t r;
    uint32_t seq = 0;
    (void)fpga_bus_last(&r, &seq);
    fpga_bus_wave_info_t wi;
    fpga_bus_wave_info(&wi);
    uint32_t h = REDRAW_EPOCH_SEED;
    h = redraw_epoch_mix(h, (uint32_t)theme_get_id());
    h = redraw_epoch_mix(h, prop_group_epoch(PG_BUS));
    h = redraw_epoch_mix(h, (uint32_t)bus_setup.found[0] | ((uint32_t)bus_setup.found[1] << 8));
    h = redraw_epoch_mix(h, fpga_bus_marks());
    h = redraw_epoch_mix(h, wi.count ^ ((uint32_t)wi.single_done << 30) ^ ((uint32_t)wi.on << 29) ^
                            ((uint32_t)(wi.age_ms >= FPGA_BUS_WAVE_STALE_MS) << 28));
    h = redraw_epoch_mix(h, wi.trig_gen);
    h = redraw_epoch_mix(h, (uint32_t)bus_screen_sel_delta() ^ ((uint32_t)edge_sel << 16));
    bus_base_state_t bs;
    bus_data_base_state(&bs);
    h = redraw_epoch_mix(h, bs.seq ^ ((uint32_t)bs.mode << 28) ^ ((uint32_t)bs.have << 27));
    h = redraw_epoch_mix(h, bs.mode_ms / BUS_MS_PER_S);   /* the learn's seconds; comparing, an ID stops by time alone */
    h = redraw_epoch_mix(h, bus_data_dbc_seq());
    h = redraw_epoch_mix(h, (uint32_t)list_pages);
    const uint8_t view = bus_setup_view_shown(&bus_setup);
    if (view == BUS_VIEW_IDS || view == BUS_VIEW_SIGNALS) {   /* the trace view does not show the
                                                                                     counts: it repaints by waveform */
        h = redraw_epoch_mix(h, fpga_bus_catalog_seq());
        h = redraw_epoch_mix(h, st.records ^ (st.lost << 8) ^ (st.ring_overflow << 16) ^ (st.desyncs << 24));
        h = redraw_epoch_mix(h, seq);
    }
    h = redraw_epoch_mix(h, ((uint32_t)st.running << 31) ^ ((uint32_t)fpga_bus_active() << 30) ^
                            ((uint32_t)fpga_bus_attached() << 29) ^ st.bad_counts);
    return h;
}

static redraw_action_t b_tick(uint32_t frame)
{
    if (s_painted && b_epoch() == s_painted_epoch) return REDRAW_SKIP;
    if (s_painted && frame - s_tick_frame < BUS_SCREEN_MIN_FRAMES) return REDRAW_SKIP;
    s_tick_frame = frame;
    return REDRAW_INCREMENTAL;
}

static void b_open(screen_id_t from) { (void)from; s_painted = false; }

/* The page shows bus.*; the bars add sys and ui (theme, mode). */
#define B_GROUPS ((uint16_t)((1u << PG_BUS) | (1u << PG_SYS) | (1u << PG_UI)))

const screen_t bus_screen = {
    .name = "bus", .id = SCR_BUS, .mode = MODE_BUS, .instrument = MODE_BUS,
    .flags = 0,
    .open = b_open, .close = NULL, .key = b_key,
    .draw = b_draw, .tick = b_tick, .epoch = b_epoch,
    .describe = NULL, .groups = B_GROUPS,
};
