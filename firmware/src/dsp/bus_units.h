/* A held waveform's units: what the Bus trace places one at a time, lists a row each and steps through with
 * LEFT / RIGHT, made of the waveform's records by its bus (bus_wave_t proto): a CAN frame is its record; a UART
 * message is the bytes of one converter that follow each other with less than a frame of idle between them (the gap
 * the bus core's UART itself takes for a boundary, uart_rx.sv), a break beginning a new one; on a K-line a wake-up
 * record (the fast init, the 5-baud address) is a unit of its own and ends the message before it;
 * a LIN frame is its break and the bytes up to the next one (its response space may be longer than a frame of idle);
 * an SPI frame is its words up to its end (REC_SPI_END, or a partial word), a word marked first beginning a new one;
 * an I2C transaction is its bytes from a START to the STOP, repeated STARTs within it. Pure, host tested
 * (tests/test_bus_wave.c, tests/test_spi_bits.c, tests/test_i2c_bits.c). */
#ifndef BUS_UNITS_H
#define BUS_UNITS_H

#include <stdint.h>
#include "bus_wave.h"

/* rec[first..last]; a UART message is those of them of rec[first]'s type (two UARTs' bytes interleave); records the
 * core dropped (REC_LOST) are a unit of their own, on every bus */
typedef struct { uint8_t first, last; } bus_unit_t;
typedef struct {
    uint8_t    n;
    bus_unit_t u[BUS_WAVE_RECS];
} bus_units_t;

void bus_wave_units(const bus_wave_t *w, bus_units_t *out);
/* When a unit starts on the line (core clocks, the records' time base). */
int64_t bus_unit_start(const bus_wave_t *w, const bus_unit_t *u);
/* A K-line's waveform that a break triggered is passed over, not shown: the break is the low of a wake-up, whose
 * record (the fast init's times, the 5-baud address) comes after the waveform's samples end, while the trigger would
 * rest. The capture is armed again at once and the wake-up's record triggers the one that is shown, with the bytes
 * that follow it. (A break shorter than a wake-up is passed over too: the next byte triggers.) */
#define BUS_WAVE_TRIG_SLACK 1      /* samples: the trigger is the first sample stored after its event */
bool bus_wave_passed_over(const bus_wave_t *w);
/* The trigger's unit: the last that starts at or before the trigger's sample (else the first); -1: none. */
int bus_wave_trigger_unit(const bus_wave_t *w, const bus_units_t *u);

#endif
