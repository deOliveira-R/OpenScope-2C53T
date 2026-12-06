/*
 * OpenScope 2C53T - the Bus instrument sets itself up from the lines (input task: the executor)
 *
 * Each probe on a bus line: its two levels measured and its thresholds set between them (bus.loN / bus.hiN). Each
 * probe on CAN: decoded both ways round (fpga_bus_can_probe), so the wire it is on is known by which way gives frames
 * with right CRCs: CAN-L as it is, CAN-H inverted. That decides a "can" probe (bus_setup found) and checks a canl /
 * canh one (a probe found on the other wire: swapped). The AUTO key does all of it; Bus entry forgets the wires found
 * (the probes may have moved meanwhile) and does what is missing: the wires, and the thresholds still at their
 * defaults, so the user's own thresholds stay. A probe whose line is changed in Bus is measured again (its levels and
 * wire) by bus_auto_service on the input task's next pass: the setter only marks it.
 */
#ifndef BUS_AUTO_H
#define BUS_AUTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Each probe's range and position from its line (dsp/bus_setup.h bus_setup_front), held while in Bus
 * (scope_frontend.h); same_scale follows. A probe whose levels and thresholds were not taken on the front end in force
 * (bus_setup meas_front: recorded only by a measurement that set them) has them forgotten and is marked unmeasured. */
void bus_front_apply(void);
/* The front end back to the scope (scope_frontend_release); Bus holds none (bus_setup front). */
void bus_front_release(void);

/* all: every probe (AUTO); else only what is missing (entry). What was done, in words, into msg (empty: nothing).
 * False: something could not be measured. */
bool bus_auto(bool all, char *msg, size_t n);

/* The input task's pass: probes marked unmeasured (bus_setup), or whose front end the lines and probe factors now
 * want elsewhere (a x1/x10 change), measured while the bus core is in, the result in a popup; a probe whose last
 * measurement found no traffic (bus_setup_owed) is tried again every BUS_AUTO_RETRY_MS, and said when it succeeds.
 * Nothing to do: returns at once (two bus_setup_front calls). */
void bus_auto_service(void);

#endif
