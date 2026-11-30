/*
 * OpenScope 2C53T - the Bus instrument's screen (a status page)
 *
 * What the bus analyser is doing, in words: what each probe is on, the decoder that follows (or why there is none),
 * the core, the counts, the newest record and the thresholds. The settings are the bus.* properties (`set bus.ch1
 * canl`, `bus level 1` in the shell); the screen with the frozen trace, field bands and message list comes
 * later. MENU goes Home, as on the generator.
 */
#ifndef BUS_SCREEN_H
#define BUS_SCREEN_H

#include "screen.h"

extern const screen_t bus_screen;

/* Paint the page (bus_ui.c, display task); full: the area cleared first. */
void bus_ui_draw(bool full);

#endif
