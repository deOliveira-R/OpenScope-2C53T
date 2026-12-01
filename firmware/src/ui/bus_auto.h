/*
 * OpenScope 2C53T - the Bus instrument sets itself up from the lines (input task: the executor)
 *
 * Each probe on a bus line: its two levels measured and its thresholds set between them (bus.loN / bus.hiN). Each
 * probe on CAN: decoded both ways round (fpga_bus_can_probe), so the wire it is on is known by which way gives frames
 * with right CRCs: CAN-L as it is, CAN-H inverted. That decides a "can" probe (bus_setup found) and checks a canl /
 * canh one (a probe found on the other wire: swapped). The AUTO key does all of it; Bus entry forgets the wires found
 * (the probes may have moved meanwhile) and does what is missing: the wires, and the thresholds still at their
 * defaults, so the user's own thresholds stay.
 */
#ifndef BUS_AUTO_H
#define BUS_AUTO_H

#include <stdbool.h>
#include <stddef.h>

/* all: every probe (AUTO); else only what is missing (entry). What was done, in words, into msg (empty: nothing).
 * False: something could not be measured. */
bool bus_auto(bool all, char *msg, size_t n);

#endif
