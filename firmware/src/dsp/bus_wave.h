/* A waveform the bus core held (fpga/bus/rtl/wave_cap.sv): both converters' codes in time order, the time of its
 * newest sample, and what came with it, so it can be drawn and measured on its own: the front end that turned the
 * codes into levels when it was taken, and the records whose frames fall in it (their SOF times place them on the
 * samples). The driver fills it (fpga_bus.c) in the shared pool; the screen and the shell read it. Pure helpers,
 * host tested (tests/test_bus_wave.c). */
#ifndef BUS_WAVE_H
#define BUS_WAVE_H

#include <stdbool.h>
#include <stdint.h>
#include "bus_rec.h"

#define BUS_WAVE_N        (1u << FPGA_BUS_WAVE_AW)                         /* samples per converter */
#define BUS_WAVE_TRIG_I   (BUS_WAVE_N - 1u - (FPGA_BUS_WAVE_POST_LAST + 1u))   /* the trigger's sample (512) */
#define BUS_WAVE_RECS     16u     /* records kept with a waveform: a CAN frame is ~120 bits, so a window of 1024
                                     samples at ~4 a bit holds 2 to 3 frames, and slower UART windows a few bytes */
#define BUS_WAVE_HIST     32u     /* the newest records, kept as they come, for the next waveform: at a full 500 kbit/s
                                     CAN bus (~4 frames a ms) twice what arrives between two polls */

typedef struct {
    uint32_t  num;                 /* this capture's number since the ring was attached (1, 2, ...) */
    int64_t   t_last;              /* the newest sample's time (bus_rec_t ts_ext's base): sample k is at
                                      t_last - (BUS_WAVE_N - 1 - k) << sh */
    uint8_t   sh;                  /* one sample per 2^sh core clocks */
    bool      forced;              /* held without a trigger (nothing came) */
    uint8_t   th_lo[2], th_hi[2];  /* the front end then: a converter reads 1 at >= hi, 0 below lo */
    uint8_t   inv;                 /* bit c: converter c inverted after the threshold */
    uint8_t   dec_ch;              /* the converter the decoder read */
    uint32_t  rate;                /* the decoder's bit/s then (bus_cfg_t rate) */
    uint32_t  trig_gen;            /* the trigger it was taken under (fpga_bus_wave_info_t trig_gen) */
    uint8_t   can_before, can_after;   /* CAN frames in it before / after the trigger's (the last that starts before
                                          the trigger's sample) */
    uint8_t   code[2][BUS_WAVE_N]; /* converter A (CH1), B (CH2), oldest first */
    uint8_t   nrec;
    bus_rec_t rec[BUS_WAVE_RECS];  /* in arrival order */
} bus_wave_t;

/* The trigger's frame: the last CAN record that starts at or before the trigger's sample (else the first CAN record);
 * -1: none. */
int bus_wave_trigger_frame(const bus_wave_t *w);

/* The first sample at or after time ts: may be < 0 (before the window) or >= BUS_WAVE_N (after it). */
int32_t bus_wave_index(const bus_wave_t *w, int64_t ts);
/* Sample k's time. */
int64_t bus_wave_time(const bus_wave_t *w, int32_t k);
/* Converter c's levels as the front end makes them (threshold with hysteresis, then inversion), one per sample:
 * the level before the first sample is the one its code is nearer to. */
void bus_wave_levels(const bus_wave_t *w, unsigned c, uint8_t out[BUS_WAVE_N]);

/* The line's own bit time, from its levels alone (no rate assumed): the shortest pulse between two changes of level,
 * and the mean of the pulses up to BUS_WAVE_BIT_SPREAD_PCT % longer than it (one bit each, quantised by the samples),
 * in 1/BUS_WAVE_BIT_Q sample; 0: fewer than BUS_WAVE_BIT_MIN_PULSES such pulses. What tells a wrong bus.rate. */
#define BUS_WAVE_BIT_Q            256
#define BUS_WAVE_BIT_SPREAD_PCT    50
#define BUS_WAVE_BIT_MIN_PULSES     4u
#define BUS_WAVE_BIT_MIN_SAMPLES    2u     /* a shorter pulse is a glitch; fewer samples a bit cannot tell it */
int32_t bus_wave_bit_estimate(const uint8_t lv[BUS_WAVE_N]);

#endif
