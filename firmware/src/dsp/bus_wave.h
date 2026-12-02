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
#include "can_deep.h"

#define BUS_WAVE_N        (1u << FPGA_BUS_WAVE_AW)                         /* samples per converter */
/* Records kept with a waveform: with the CAN core's deep capture, BUS_WAVE_CAN_RECS (a CAN frame is ~120 bits, so a
 * window of 1024 samples at ~4 a bit holds 2 to 3 frames); without it, up to BUS_WAVE_RECS in the deep capture's
 * place (bus_wave_t: they share it): a LIN frame is up to 11 records and its window holds three; an I2C transaction a
 * record a byte; a UART window of 80 bit times 8 bytes. */
#define BUS_WAVE_CAN_RECS 16u
#define BUS_WAVE_RECS     64u
/* op E0's time is this many clocks after its newest sample's own time (the bus core bench: compare.py
 * WAVE_WTS_LAG_CLKS); the driver takes it as the newest sample's time (t_last), so a time on the line T shows at the
 * samples timed T + this. Placements from records add it (CAN_SOF_TS_LAG_CLKS has it in its sum). */
#define BUS_WAVE_STAMP_LAG_CLKS  2
#define BUS_WAVE_HIST     BUS_WAVE_RECS   /* the newest records, kept as they come, for the next waveform: as many as
                                     one keeps (a full 500 kbit/s CAN bus, ~4 frames a ms, is 4 times what arrives
                                     between two polls) */

typedef struct {
    uint32_t  num;                 /* this capture's number since the ring was attached (1, 2, ...) */
    int64_t   t_last;              /* the newest sample's time (bus_rec_t ts_ext's base): sample k is at
                                      t_last - (BUS_WAVE_N - 1 - k) << sh */
    uint8_t   sh;                  /* one sample per 2^sh core clocks */
    uint16_t  pre;                 /* the trigger's sample: this many before it (REG_WAVE_PRE in force) */
    bool      forced;              /* held without a trigger (nothing came) */
    uint8_t   th_lo[2], th_hi[2];  /* the front end then: a converter reads 1 at >= hi, 0 below lo */
    uint8_t   inv;                 /* bit c: converter c inverted after the threshold */
    uint8_t   dec_ch;              /* the converter the decoder read (single-ended) */
    bool      diff;                /* the decoder read CAN-H minus CAN-L (bus_cfg_t diff): dth_lo..dth_hi on the difference
                                      code (can_deep_dcode), CAN-H on converter B when diff_h_b */
    bool      diff_h_b;
    uint8_t   dth_lo, dth_hi;
    uint32_t  rate;                /* the decoder's bit/s then (bus_cfg_t rate) */
    uint8_t   proto;               /* ... and its bus (bus_cfg.h bus_proto_t): how its records make units */
    uint8_t   data_bits, parity;   /* ... a UART's frame (bus_cfg_t data_bits, parity) */
    uint8_t   spi_mode;            /* ... an SPI's mode (bus_cfg_t spi_mode: bit 1 CPOL, bit 0 CPHA) */
    bool      spi_lsb;             /* ... and its bit order (bus_cfg_t spi_lsb: least significant bit first) */
    uint32_t  trig_gen;            /* the trigger it was taken under (fpga_bus_wave_info_t trig_gen) */
    uint8_t   code[2][BUS_WAVE_N]; /* converter A (CH1), B (CH2), oldest first */
    uint8_t   nrec;                /* records in rec[]: at most BUS_WAVE_CAN_RECS with a deep capture */
    /* The CAN core's deep capture, taken by the same trigger (can_deep.h): with deep, dst its status at the hold,
     * log[] the level log's entries oldest first (can_deep_log_span(&dst).n of them), win[] the edge windows' memory
     * as it is (slot s at s * CAN_DEEP_WIN_WORDS), log_cfg / win_cfg / win_post the registers it was taken under. */
    bool      deep;
    can_deep_status_t dst;
    uint8_t   log_cfg, win_cfg, win_post;
    union {                        /* the records, in arrival order; past the first BUS_WAVE_CAN_RECS, the deep capture's
                                      place (a waveform has more records only from a core that keeps none) */
        bus_rec_t rec[BUS_WAVE_RECS];
        struct {
            bus_rec_t rec_can_[BUS_WAVE_CAN_RECS];   /* rec[0 .. BUS_WAVE_CAN_RECS - 1] */
            uint16_t  log[CAN_DEEP_MEM_WORDS];
            uint16_t  win[CAN_DEEP_MEM_WORDS];
        };
    };
} bus_wave_t;
_Static_assert(BUS_WAVE_RECS * sizeof(bus_rec_t) <= BUS_WAVE_CAN_RECS * sizeof(bus_rec_t) + 4u * CAN_DEEP_MEM_WORDS,
               "the records past the CAN ones fit in the deep capture's place");


/* The first sample at or after time ts: may be < 0 (before the window) or >= BUS_WAVE_N (after it). */
int32_t bus_wave_index(const bus_wave_t *w, int64_t ts);
/* Sample k's time. */
int64_t bus_wave_time(const bus_wave_t *w, int32_t k);
/* Converter c's levels as the front end makes them (threshold with hysteresis, then inversion), one per sample:
 * the level before the first sample is the one its code is nearer to. */
void bus_wave_levels(const bus_wave_t *w, unsigned c, uint8_t out[BUS_WAVE_N]);
/* The decoder's line as it read it: converter dec_ch's levels (bus_wave_levels), or with diff the difference's
 * through its thresholds, dominant = 0 (as the CAN-L line). */
void bus_wave_dec_levels(const bus_wave_t *w, uint8_t out[BUS_WAVE_N]);

/* A line's last n changes to level `to` at or before sample k_end, oldest first, each the first sample at the new level
 * (the change is between it and the sample before); returns how many there are (fewer than n near the window's
 * start). On levels (bus_wave_levels), or on converter c's codes through the same front end with no levels buffer
 * (for what places a unit without one: bus_unit_start). */
uint8_t bus_wave_edges_lv(const uint8_t lv[BUS_WAVE_N], int32_t k_end, uint8_t to, int32_t *at, uint8_t n);
uint8_t bus_wave_edges(const bus_wave_t *w, unsigned c, int32_t k_end, uint8_t to, int32_t *at, uint8_t n);

/* The line's own bit time, from its levels alone (no rate assumed): the shortest pulse between two changes of level,
 * and the mean of the pulses up to BUS_WAVE_BIT_SPREAD_PCT % longer than it (one bit each, quantised by the samples),
 * in 1/BUS_WAVE_BIT_Q sample; 0: fewer than BUS_WAVE_BIT_MIN_PULSES such pulses. What tells a wrong bus.rate. */
#define BUS_WAVE_BIT_Q            256
#define BUS_WAVE_BIT_SPREAD_PCT    50
#define BUS_WAVE_BIT_MIN_PULSES     4u
#define BUS_WAVE_BIT_MIN_SAMPLES    2u     /* a shorter pulse is a glitch; fewer samples a bit cannot tell it */
int32_t bus_wave_bit_estimate(const uint8_t lv[BUS_WAVE_N]);

#endif
