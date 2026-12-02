/*
 * OpenScope 2C53T - the Bus instrument's screen
 *
 * Two views (bus.view). Trace: the newest waveform the bus core held, both probes, with the chosen frame's fields
 * on a band under it (rebuilt from its record and placed on the line: dsp/can_bits.h), where the line disagrees with
 * them marked; the physical layer under that (each line's recessive and dominant volts, the bit time the edges
 * give, the edges' speed); the frames in the waveform as a list. IDs: the CAN catalog (dsp/can_catalog.h).
 *
 * Keys: the four under the screen are the softkey bar: View (trace / IDs), Single (take the next waveform and hold
 * it), Trigger (the match on / off), Mark (an event mark into the records the computer gets). OK runs / stops the
 * waveform; AUTO measures each probe's line and sets its thresholds; UP / DOWN step the match trigger through the
 * catalog's IDs; LEFT / RIGHT choose the frame shown on the trace (the edge, in the edges view); MENU goes Home.
 * Edges (bus.view edges, the CAN core): the trigger's frame's edge windows (8 ns a sample), CAN-H over CAN-L, each
 * wire's rise / fall time, overshoot and the skew between them (dsp/can_edge.h), the windows as a list.
 */
#ifndef BUS_SCREEN_H
#define BUS_SCREEN_H

#include "screen.h"
#include "softkey.h"

extern const screen_t bus_screen;

/* Paint the page (bus_ui.c, display task); full: the area cleared first. */
void bus_ui_draw(bool full);

/* The softkey bar (status_bar.c draws it at the bottom edge through bus_softkeys_draw, bus_ui.c; main.c repaints it
 * when the epoch moves). */
const softkey_bar_t *bus_screen_bar(void);              /* the one for the decoder in force */
const softkey_bar_t *bus_screen_bar_for(bool can, uint8_t view);
/* The lists' wish from the keys, for the display task that places them: pages asked for (LEFT -1 / RIGHT +1, a
 * running sum). */
int32_t  bus_screen_list_pages(void);
#define BUS_MS_PER_S  1000u        /* the page's seconds (the learn's time) */   /* CAN's for the view (bus_view_kind_t), or another bus's */
void bus_softkeys_draw(void);
uint32_t bus_softkeys_epoch(void);

/* LEFT / RIGHT: units from the trigger's one; in the edges view, the edge window shown (0: the first). */
int bus_screen_sel_delta(void);
/* A new bus (applied: the lines, the rate, the family): back to the trigger's unit and the first edge (an offset
 * counted in another bus's units means nothing there). The input task, as the keys. */
void bus_screen_sel_reset(void);
/* the trace's units before and after its trigger's, as last painted: LEFT / RIGHT step within them */
void bus_screen_sel_limits(unsigned before, unsigned after);
int bus_screen_edge_sel(void);

#endif
