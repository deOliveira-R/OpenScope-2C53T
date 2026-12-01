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

#define BUS_SCREEN_MIN_FRAMES  5u
#define BUS_BAR_OTHER_EPOCH    0x5A5A5A5Au   /* mixed in when the other bus's bar is up: a switch repaints the bar */    /* at most one repaint per 250 ms (50 ms display ticks): counts stay readable */

/* ── the frame the trace shows: the input task moves it, the display task reads it ─────────────────────────────── */

/* LEFT / RIGHT: frames from the trigger's frame, kept from one waveform to the next (running, the same frame of
 * the pattern stays on the band). Written by the input task only; the page clamps it to the frames there are. */
static volatile int8_t sel_delta;

int bus_screen_sel_delta(void) { return sel_delta; }

static void sel_step(int dir)
{
    fpga_bus_wave_info_t in;
    fpga_bus_wave_info(&in);
    int d = sel_delta + dir;                    /* within the frames the newest waveform has */
    if (d < -(int)in.can_before) d = -(int)in.can_before;
    if (d > (int)in.can_after) d = (int)in.can_after;
    sel_delta = (int8_t)d;
}

/* ── the softkey bar (status_bar.c draws it, main.c repaints it on bus_softkeys_epoch) ─────────────────────────── */

static void v_view(char *b, uint8_t n)    { prop_format(P(BUS_VIEW), bus_setup.view, b, n); }
static void p_view(void)                  { (void)prop_step_local(P(BUS_VIEW), +1, ORIGIN_KEY, NULL); }
static void v_capture(char *b, uint8_t n) { prop_format(P(BUS_CAPTURE), bus_setup.capture, b, n); }
static void p_single(void)                { (void)prop_set_local(P(BUS_CAPTURE), BUS_CAPTURE_SINGLE, ORIGIN_KEY, NULL); }
static void v_trigger(char *b, uint8_t n)
{
    if (!bus_setup.match) { snprintf(b, n, "off"); return; }
    can_key_text(bus_setup.mid, b, n);
}
static void p_trigger(void)               { (void)prop_set_local(P(BUS_MATCH), !bus_setup.match, ORIGIN_KEY, NULL); }
static void v_mark(char *b, uint8_t n)    { snprintf(b, n, "%u", fpga_bus_marks()); }
/* "I acted now": a mark in the records the computer gets; one not made says so */
static void p_mark(void)
{
    if (!fpga_bus_mark(BUS_MARK_SRC_KEY, NULL, NULL)) scope_show_popup("Mark NOT made (busy)");
}

/* CAN: the trace and the catalog; another bus has only its status page, so only the mark (a label must do something
 * visible: softkey.h) */
static const softkey_bar_t bus_bar_can = { {
    { "View",    v_view,    p_view,    NULL },
    { "Single",  v_capture, p_single,  NULL },
    { "Trigger", v_trigger, p_trigger, NULL },
    { "Mark",    v_mark,    p_mark,    NULL },
} };
static const softkey_bar_t bus_bar_other = { {
    { NULL, NULL, NULL, NULL },
    { NULL, NULL, NULL, NULL },
    { NULL, NULL, NULL, NULL },
    { "Mark",    v_mark,    p_mark,    NULL },
} };

const softkey_bar_t *bus_screen_bar_for(bool can) { return can ? &bus_bar_can : &bus_bar_other; }

const softkey_bar_t *bus_screen_bar(void) { return bus_screen_bar_for(bus_setup_is_can(&bus_setup)); }
uint32_t bus_softkeys_epoch(void)
{
    const softkey_bar_t *b = bus_screen_bar();
    return softkey_bar_epoch(b) ^ (b == &bus_bar_can ? 0u : BUS_BAR_OTHER_EPOCH);   /* the bar itself changes too */
}

/* ── input task ────────────────────────────────────────────────────── */

/* UP / DOWN: the match trigger to the previous / next ID of the catalog (past either end: off); the ID is set
 * before the match is turned on, so the core never takes a stale ID. */
static void step(int dir)
{
    can_step_t to;
    if (!fpga_bus_catalog_step(bus_setup.match, bus_setup.mid, dir, &to)) return;   /* no catalog */
    if (to.on && to.key != bus_setup.mid) (void)prop_set_local(P(BUS_MID), (int32_t)to.key, ORIGIN_KEY, NULL);
    if (to.on != bus_setup.match) (void)prop_set_local(P(BUS_MATCH), to.on, ORIGIN_KEY, NULL);
}

/* AUTO: each probe that is on a bus line measured, its thresholds set from it (low then high, in the order that
 * never has lo >= hi on the way); what came of it in a popup. */
static void auto_level(void)
{
    char msg[64];
    int k = snprintf(msg, sizeof msg, "Levels:");
    for (uint8_t ch = 0; ch < BUS_PROBES; ch++) {
        if (bus_setup.line[ch] == BUS_LINE_OFF) continue;
        bus_level_t lv;
        const char *why = "";
        if (!fpga_bus_level(ch, &lv, &why)) {
            k += snprintf(msg + k, sizeof msg - (size_t)k, " CH%u NOT measured", ch + 1u);
            continue;
        }
        const prop_desc_t *lo = ch ? P(BUS_LO2) : P(BUS_LO1), *hi = ch ? P(BUS_HI2) : P(BUS_HI1);
        bool ok;
        if (lv.th_lo >= bus_setup.th_hi[ch])
            ok = prop_set_local(hi, lv.th_hi, ORIGIN_KEY, NULL) == PS_OK && prop_set_local(lo, lv.th_lo, ORIGIN_KEY, NULL) == PS_OK;
        else
            ok = prop_set_local(lo, lv.th_lo, ORIGIN_KEY, NULL) == PS_OK && prop_set_local(hi, lv.th_hi, ORIGIN_KEY, NULL) == PS_OK;
        k += snprintf(msg + k, sizeof msg - (size_t)k, ok ? " CH%u %u..%u" : " CH%u NOT set", ch + 1u, lv.th_lo, lv.th_hi);
        if (k >= (int)sizeof msg) break;
    }
    scope_show_popup(msg);
}

static scr_res_t b_key(scr_key_t k)
{
    if (k.is_long) return SCR_HANDLED;
    const int8_t slot = softkey_slot_for_button(k.btn);   /* the four keys under the screen do what the bar says */
    if (slot >= 0) { (void)softkey_bar_press(bus_screen_bar(), slot); return SCR_DRAW; }
    switch (k.btn) {
    case BTN_MENU:
        (void)prop_set_local(P(SYS_MODE), (int32_t)MODE_HOME, ORIGIN_KEY, NULL);
        break;                                  /* the mode switch repaints */
    case BTN_UP:    step(-1); break;
    case BTN_DOWN:  step(+1); break;
    case BTN_LEFT:  sel_step(-1); return SCR_DRAW;
    case BTN_RIGHT: sel_step(+1); return SCR_DRAW;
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
    h = redraw_epoch_mix(h, fpga_bus_marks());
    h = redraw_epoch_mix(h, wi.count ^ ((uint32_t)wi.single_done << 30) ^ ((uint32_t)wi.on << 29) ^
                            ((uint32_t)(wi.age_ms >= FPGA_BUS_WAVE_STALE_MS) << 28));
    h = redraw_epoch_mix(h, wi.trig_gen);
    h = redraw_epoch_mix(h, (uint32_t)bus_screen_sel_delta());
    if (bus_setup.view == BUS_VIEW_IDS) {      /* the trace view does not show the counts: it repaints by waveform */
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
