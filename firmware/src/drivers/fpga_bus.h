/*
 * OpenScope 2C53T - the bus analyser core's driver (fpga_bus.c)
 *
 * Bus mode loads OpenScope's bus analyser core (fpga/bus) into the FPGA in place of the capture core, configures
 * a decoder, and empties the core's record FIFO every FPGA_BUS_POLL_MS into a ring the consumers take records
 * from. The core is loaded from the flash slot (scripts/fpga_put.py) and accepted only when its answer to E2 says
 * it is the bus core (fpga_core_kind() == FPGA_CORE_BUS); leaving loads the compiled-in capture core again.
 *
 * Who does what: fpga_bus_enter / fpga_bus_exit run in the caller's task (they reload the FPGA, which suspends the
 * acquisition task). Everything that talks to the bus core runs in the acquisition task, which owns SPI3: while the
 * bus core is in, its loop calls fpga_bus_service() instead of acquiring. The caller's requests (configure, measure
 * a line's levels) are handed to it and waited for.
 */
#ifndef FPGA_BUS_H
#define FPGA_BUS_H

#include <stdbool.h>
#include <stdint.h>
#include "../dsp/bus_cfg.h"
#include "../dsp/bus_rec.h"
#include "../dsp/bus_level.h"

#define FPGA_BUS_POLL_MS          1u     /* one tick: a FIFO emptied at every poll keeps what a burst leaves
                                            (fpga/bus bench, uart_poll_overflow) */
#define FPGA_BUS_RING_RECORDS   128u     /* records waiting for a consumer: 4 KB of RAM (a pool claimant can be evicted
                                            by the scope's own screens, so the ring is static until Bus is an
                                            instrument of its own) */
#define FPGA_BUS_LEVEL_WAVE_SH   15u     /* the level capture: one sample per 2^15 clocks, 1024 samples = 268 ms, the
                                            longest window the core has (the most bus activity in it) */
#define FPGA_BUS_LEVEL_FILL_MS  300u     /* ... the ring full of new samples (268 ms) and some */
#define FPGA_BUS_LEVEL_HOLD_MS    2u     /* op 14 to the capture held: the next sample (262 us) */
#define FPGA_BUS_REQ_TIMEOUT_MS 2000u    /* a request the acquisition task did not take in this time: refused */

typedef struct {
    uint32_t polls, words, records;
    uint32_t max_words;          /* the most words one poll took */
    uint32_t max_poll_us;        /* the longest poll (the read of max_words or more) */
    uint32_t lost;               /* records the core dropped (REC_LOST) */
    uint32_t ring_overflow;      /* records the ring had no room for */
    uint32_t bad_words, desyncs; /* words no record could start with; resynchronisations (decoders off, FIFO dropped) */
    uint32_t bad_counts;         /* a FIFO count above the core's depth */
    uint16_t depth;              /* the core's FIFO, words */
    uint8_t  tag;
    bool     running;            /* a decoder configured and on */
} fpga_bus_stats_t;

/* Load the bus core from the flash slot. False (and the capture core back, if the FPGA was touched) with *why. */
bool fpga_bus_enter(const char **why);
/* Load the compiled-in capture core again. */
bool fpga_bus_exit(const char **why);
bool fpga_bus_active(void);

/* Configure and start a decoder; thresholds per converter (codes: level 1 at >= hi, 0 below lo). */
bool fpga_bus_configure(const bus_cfg_t *cfg, const uint8_t th_lo[2], const uint8_t th_hi[2], const char **why);
/* Measure converter ch's two levels (a capture of FPGA_BUS_LEVEL_WAVE_SH) and their thresholds; the decoder that
 * was running runs again after it. */
bool fpga_bus_level(uint8_t ch, bus_level_t *out, const char **why);
/* Decoders off (the core stays). */
bool fpga_bus_stop(const char **why);

/* Take up to max records from the ring, oldest first; the count. Any one task. */
uint32_t fpga_bus_take(bus_rec_t *out, uint32_t max);
void fpga_bus_stats(fpga_bus_stats_t *out);

/* The acquisition task's turn while the bus core is in (fpga_acq.c): requests, one poll, FPGA_BUS_POLL_MS. */
void fpga_bus_service(void);

#endif
