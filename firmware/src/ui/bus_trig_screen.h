/*
 * OpenScope 2C53T - the Bus page's trigger, picked directly (the TRIGGER key opens it over the Bus page)
 *
 * Rows: the match on / off; the ID (LEFT / RIGHT: the catalog's IDs in the order they came; OK: its hex digits and
 * standard / extended edited one at a time); the ID mask (LEFT / RIGHT: every bit / the low digit free; OK: its digits);
 * the errors asked of the frame (any, clean, error, stuff, CRC, form, ACK); each data byte as eight bits, each one
 * 0, 1 or x (not compared) (LEFT / RIGHT: any / the selected ID's newest byte exactly; OK: bit by bit). Editing:
 * LEFT / RIGHT move along the digits or bits, UP / DOWN change the one under the cursor. Every change goes to the bus
 * core at once (bus.match, bus.mid, bus.mmask, bus.merr, bus.d0..d7); the top line says how many of the ID's frames
 * matched. MENU or Back closes it.
 */
#ifndef BUS_TRIG_SCREEN_H
#define BUS_TRIG_SCREEN_H

#include <stdbool.h>
#include <stdint.h>
#include "screen.h"
#include "softkey.h"

enum {
    BUS_TRIG_MATCH = 0,
    BUS_TRIG_ID,
    BUS_TRIG_MASK,
    BUS_TRIG_ERR,
    BUS_TRIG_D0,
    BUS_TRIG_ROWS = BUS_TRIG_D0 + 8
};

typedef struct { uint8_t row; bool edit; uint8_t cur; } bus_trig_view_t;

extern const screen_t bus_trig_screen;
bus_trig_view_t bus_trig_view(void);
unsigned bus_trig_cells(uint8_t row);            /* the cursor's cells when the row is edited; 0: not editable */
const softkey_bar_t *bus_trig_bar(void);
void bus_trig_ui_draw(bool full);                /* bus_ui.c, display task */

#endif
