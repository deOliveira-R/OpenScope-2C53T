/*
 * OpenScope 2C53T - plot elements shared by the display types
 */

#include "plot_elements.h"
#include <string.h>
#include "scope_geom.h"
#include "../util/units.h"     /* REC_CODE_MAX, REC_RAIL_RUN_MIN */

_Static_assert(PLOT_RAIL_COLS == SCOPE_GEOM_COLS, "one rail bit per graticule column");

void plot_grid_paint(const theme_t *th, const plot_pane_t *p, uint16_t x, const canvas_strip_t *s)
{
    if (x >= SCOPE_GEOM_COLS) return;
    if (scope_geom_vgrid((int)x))                           /* dotted vertical line: every other row */
        for (int y = p->top; y < s->hi; y++)
            if ((y & 1) == 0) strip_put(s, y, th->grid);
    if ((x & 1u) == 0)                                      /* dotted horizontal lines: every other column */
        for (int y = p->top; y < s->hi; y += p->div_px) strip_put(s, y, th->grid);
    if (x == SCOPE_GEOM_CENTER_COL)
        strip_span(s, s->lo, s->hi - 1, th->grid_center);
    else
        strip_put(s, p->grid_mid, th->grid_center);
}

bool plot_grid_px(const theme_t *th, const plot_pane_t *p, uint16_t x, int y, uint16_t *c)
{
    if (x >= SCOPE_GEOM_COLS) return false;
    if (y == p->grid_mid || x == SCOPE_GEOM_CENTER_COL) { *c = th->grid_center; return true; }
    if ((scope_geom_vgrid((int)x) && (y & 1) == 0) ||
        (((y - p->top) % p->div_px) == 0 && (x & 1u) == 0)) { *c = th->grid; return true; }
    return false;
}

/* One end of a column's span: the row kept on the band, the first of the
 * rows its tip covers and their colour; true when it is off the plot and not
 * at the converter's limit. A tip at or under seen_bot would paint nothing:
 * it is drawn on the last rows that can be seen. */
static bool trace_end(const yt_vmap_t *map, int landed, int seen_bot, bool at_rail, uint16_t color,
                      const theme_t *th, int16_t *y, int16_t *tip_lo, uint16_t *tip)
{
    const bool off = landed < map->y_top || landed >= seen_bot;
    *y = yt_vmap_clip(map, landed);
    *tip_lo = (landed >= seen_bot) ? (int16_t)(seen_bot - SCOPE_TRACE_ROWS) : *y;
    *tip = at_rail ? th->clip_converter : off ? th->clip_screen : color;
    return off && !at_rail;
}

void plot_trace_col(plot_trace_col_t *t, const yt_vmap_t *map, int landed_top, int landed_bot, bool joined,
                    int16_t prev_top, int16_t prev_bot, int seen_end, bool rail_top, bool rail_bot,
                    uint16_t color, const theme_t *th)
{
    /* What can be seen of the band ends at seen_end. */
    const int seen_bot = (map->y_bot < seen_end) ? map->y_bot : seen_end;
    const bool off_top = trace_end(map, landed_top, seen_bot, rail_top, color, th, &t->y, &t->tip_lo, &t->tip);
    const bool off_bot = trace_end(map, landed_bot, seen_bot, rail_bot, color, th, &t->y2, &t->tip2_lo, &t->tip2);

    t->on = true;
    t->lo = t->y;
    t->hi = (int16_t)(t->y2 + SCOPE_TRACE_ROWS - 1);
    /* The join: to the previous column's span where the two do not meet,
     * from its nearer end; where they overlap there is nothing to add. */
    t->from = -1;
    if (joined) {
        t->from = (prev_bot < t->y) ? prev_bot : (prev_top > t->y2) ? prev_top : t->y;
        if (t->from < t->lo) t->lo = t->from;
        if (t->from > t->hi) t->hi = t->from;
    }
    if (t->lo > t->tip_lo) t->lo = t->tip_lo;
    if (t->lo > t->tip2_lo) t->lo = t->tip2_lo;
    t->tip_hi = (int16_t)(t->tip_lo + SCOPE_TRACE_ROWS - 1);
    t->tip2_hi = (int16_t)(t->tip2_lo + SCOPE_TRACE_ROWS - 1);
    t->color = color;
    t->off_plot = off_top || off_bot;
}

/* The span, then the bottom end's tip, then the top end's over it (where the
 * two meet, as for one sample, the top end's colour shows). */
void plot_trace_paint(const plot_trace_col_t *t, const canvas_strip_t *s)
{
    if (!t->on) return;
    strip_span(s, t->lo, t->hi, t->color);
    if (t->tip2 != t->color) strip_span(s, t->tip2_lo, t->tip2_hi, t->tip2);
    if (t->tip != t->color) strip_span(s, t->tip_lo, t->tip_hi, t->tip);
}

/* As painted: a tip in the trace's colour is not painted, so where the two
 * tips meet, the one with a clip colour shows. */
bool plot_trace_px(const plot_trace_col_t *t, int y, uint16_t *c)
{
    if (!t->on) return false;
    if (t->tip != t->color && y >= t->tip_lo && y <= t->tip_hi) { *c = t->tip; return true; }
    if (t->tip2 != t->color && y >= t->tip2_lo && y <= t->tip2_hi) { *c = t->tip2; return true; }
    if (y >= t->lo && y <= t->hi) { *c = t->color; return true; }
    return false;
}

void plot_rail_columns(const volatile uint8_t *cols, uint16_t first, uint16_t end, uint8_t *bits)
{
    memset(bits, 0, PLOT_RAIL_BYTES);
    uint16_t run = 0;
    int was = 0;                            /* the rail of the run so far: -1 low, +1 high, 0 none */
    for (uint16_t x = first; x <= end; x++) {
        int rail = 0;
        if (x < end) {
            const uint8_t v = cols[x];
            rail = (v == 0u) ? -1 : (v >= REC_CODE_MAX) ? 1 : 0;
        }
        if (rail != 0 && rail == was) { run++; continue; }
        if (was != 0 && run >= REC_RAIL_RUN_MIN)
            for (uint16_t k = (uint16_t)(x - run); k < x; k++) bits[k >> 3] |= (uint8_t)(1u << (k & 7u));
        was = rail;
        run = (rail != 0) ? 1u : 0u;
    }
}
