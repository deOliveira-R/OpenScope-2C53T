/*
 * OpenScope 2C53T - plot elements shared by the display types
 *
 * What more than one display type draws the same way (docs/design/
 * display_architecture.md, "Element library"): the graticule and a trace of
 * record codes against a vertical map. An element paints what it owns of one
 * column into the canvas's strip.
 */

#ifndef PLOT_ELEMENTS_H
#define PLOT_ELEMENTS_H

#include <stdint.h>
#include <stdbool.h>
#include "canvas.h"
#include "theme.h"
#include "yt_vmap.h"
#include "plot_pane.h"

/* A trace is this many rows thick: the sample's row and the rows under it
 * (Y-T, roll and the demo picture). */
#define SCOPE_TRACE_ROWS 2

/* The graticule of the time views in pane p (scope_geom.h, plot_pane.h):
 * dotted lines every division, a solid centre cross, in the 301 columns from
 * 0. Columns right of them carry none. */
void plot_grid_paint(const theme_t *th, const plot_pane_t *p, uint16_t x, const canvas_strip_t *s);
/* The same as a rule for one pixel: its colour into *c, or false. */
bool plot_grid_px(const theme_t *th, const plot_pane_t *p, uint16_t x, int y, uint16_t *c);

/* What one column of one trace shows. A column stands for a span of codes,
 * its lowest to its highest: one sample (both the same), or a roll point's
 * extremes (scope_roll.h). Each end has its own tip. */
typedef struct {
    bool     on;                /* the trace has a sample in this column */
    int16_t  y, y2;             /* the rows of its highest and its lowest code (y <= y2), kept on the band */
    int16_t  from;              /* the row of the previous column's span it is joined to, -1 when there is none */
    int16_t  lo, hi;            /* rows drawn in `color`: the span, its thickness and the join */
    int16_t  tip_lo, tip_hi;    /* the rows of the top end (the highest code) ... */
    uint16_t tip;               /* ... and their colour: a clip colour when that end is cut off, else `color` */
    int16_t  tip2_lo, tip2_hi;  /* the same for the bottom end (the lowest code) */
    uint16_t tip2;
    uint16_t color;
    bool     off_plot;          /* an end is valid but off the plot (and not at the converter's limit) */
} plot_trace_col_t;

/* Work out one column of a trace.
 *   map       the band the trace is drawn in (yt_vmap.h);
 *   landed_top, landed_bot
 *             the rows the column's highest and lowest code land on through
 *             the caller's own code-to-row transform, on or off that band
 *             (landed_top <= landed_bot; equal for one sample);
 *   joined    there is a previous column to join to, whose span covered
 *             rows prev_top..prev_bot (its y and y2);
 *   seen_end  the first row that cannot be seen (the measurement strip's
 *             top): an end that lands there or beyond the map's band is
 *             off the plot and is drawn on the last rows that can be seen;
 *   rail_top, rail_bot
 *             that end sits at the converter's limit here
 *             (plot_rail_columns over the highest codes, over the lowest);
 *   color     the trace's colour in this column.
 * A trace is SCOPE_TRACE_ROWS thick: the span covers y..y2 and the rows
 * under y2. Where the previous column's span does not meet this one, the
 * join runs from its nearer end; one sample per column is drawn exactly as a
 * sample joined to the one before. A cut-off end colours its own rows only,
 * the converter's limit before off the plot; the span and the join keep
 * `color`. */
void plot_trace_col(plot_trace_col_t *t, const yt_vmap_t *map, int landed_top, int landed_bot, bool joined,
                    int16_t prev_top, int16_t prev_bot, int seen_end, bool rail_top, bool rail_bot,
                    uint16_t color, const theme_t *th);

/* Paint the column; nothing when !on. */
void plot_trace_paint(const plot_trace_col_t *t, const canvas_strip_t *s);
/* The same as a rule for one pixel. */
bool plot_trace_px(const plot_trace_col_t *t, int y, uint16_t *c);

/* One bit per column of [0, PLOT_RAIL_COLS): the trace sits on a converter
 * rail there. */
#define PLOT_RAIL_COLS   301u       /* SCOPE_GEOM_COLS (asserted in plot_elements.c) */
#define PLOT_RAIL_BYTES  ((PLOT_RAIL_COLS + 7u) / 8u)

/* Mark in bits the columns of [first, end) where cols sits on a converter
 * rail: record code 0 or REC_CODE_MAX (units.h) for at least
 * REC_RAIL_RUN_MIN columns in a row. A run, as rec_rail_run asks of a
 * record: fast edges carry single samples that touch a rail, and one sample
 * is not a clipped input. */
void plot_rail_columns(const volatile uint8_t *cols, uint16_t first, uint16_t end, uint8_t *bits);

static inline bool plot_rail_at(const uint8_t *bits, uint16_t x)
{
    return x < PLOT_RAIL_COLS && (bits[x >> 3] & (1u << (x & 7u))) != 0u;
}

#endif /* PLOT_ELEMENTS_H */
