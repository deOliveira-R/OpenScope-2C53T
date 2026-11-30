/*
 * OpenScope 2C53T - the Bus instrument's screen. See bus_screen.h.
 */
#include "bus_screen.h"
#include "model.h"
#include "theme.h"
#include "fpga_bus.h"
#include "bus_setup.h"

#define BUS_SCREEN_MIN_FRAMES  5u    /* at most one repaint per 250 ms (50 ms display ticks): counts stay readable */

/* ── input task ────────────────────────────────────────────────────── */

/* UP / DOWN: the match trigger to the previous / next ID of the catalog (past either end: off); the ID is set
 * before the match is turned on, so the core never takes a stale ID. TRIGGER: the match on / off. OK: an event mark
 * (fpga_bus_mark: into the records the computer gets, at this moment). */
static void step(int dir)
{
    can_step_t to;
    if (!fpga_bus_catalog_step(bus_setup.match, bus_setup.mid, dir, &to)) return;   /* no catalog */
    if (to.on && to.key != bus_setup.mid) (void)prop_set_local(P(BUS_MID), (int32_t)to.key, ORIGIN_KEY, NULL);
    if (to.on != bus_setup.match) (void)prop_set_local(P(BUS_MATCH), to.on, ORIGIN_KEY, NULL);
}

static scr_res_t b_key(scr_key_t k)
{
    if (k.is_long) return SCR_HANDLED;
    switch (k.btn) {
    case BTN_MENU:
        (void)prop_set_local(P(SYS_MODE), (int32_t)MODE_HOME, ORIGIN_KEY, NULL);
        break;                                  /* the mode switch repaints */
    case BTN_UP:      step(-1); break;
    case BTN_DOWN:    step(+1); break;
    case BTN_TRIGGER: (void)prop_set_local(P(BUS_MATCH), !bus_setup.match, ORIGIN_KEY, NULL); break;
    case BTN_OK:                                /* "I acted now": in the records; a mark not made says so */
        if (!fpga_bus_mark(BUS_MARK_SRC_KEY, NULL, NULL)) scope_show_popup("Mark NOT made (busy)");
        break;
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

/* Everything the page shows: the bus.* values (their epoch), the driver's counts, the newest record, the catalog. */
static uint32_t b_epoch(void)
{
    fpga_bus_stats_t st;
    fpga_bus_stats(&st);
    bus_rec_t r;
    uint32_t seq = 0;
    (void)fpga_bus_last(&r, &seq);
    uint32_t h = REDRAW_EPOCH_SEED;
    h = redraw_epoch_mix(h, (uint32_t)theme_get_id());
    h = redraw_epoch_mix(h, prop_group_epoch(PG_BUS));
    h = redraw_epoch_mix(h, fpga_bus_catalog_seq());
    h = redraw_epoch_mix(h, fpga_bus_marks());
    h = redraw_epoch_mix(h, st.records ^ (st.lost << 8) ^ (st.ring_overflow << 16) ^ (st.desyncs << 24));
    h = redraw_epoch_mix(h, seq ^ ((uint32_t)st.running << 31) ^ ((uint32_t)fpga_bus_active() << 30) ^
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
