/* A UART byte's bits, rebuilt from its record and placed on a waveform of the line, and a run of bytes (a message)
 * on the trace's band: what can_bits.h is for CAN, for the bus core's UART records (UART A and B, the K-line's bytes,
 * LIN's).
 *
 * The record (fpga/bus/rtl/bus_pkg.sv REC_UART_*) has the byte and its flags; its timestamp is a fixed lag after the
 * UART's sample of the stop bit. So the start bit's falling edge is the timestamp less that lag, less half a bit and
 * the frame's other bits (the UART's own bit time: its timer counts whole clocks); then moved to the line's falling
 * edge found within half a bit of there (each byte resynchronises on its start edge, as a UART does), each bit one bit
 * time on, each read from the line at its middle. What the record says is what is expected (a parity bit as the
 * line had it, a framing error's low stop bit), so a bit the line disagrees with means the placement is wrong (a
 * wrong rate or format), not the byte. A break (every bit low, stop included) runs until the line is high again.
 * Positions are in 1/BUS_BAND_Q sample. Pure, host tested (tests/test_uart_bits.c: the bus core bench's waveforms
 * with every bit's true time, tests/bus_line_fixture.h). */
#ifndef UART_BITS_H
#define UART_BITS_H

#include <stdbool.h>
#include <stdint.h>
#include "bus_wave.h"
#include "bus_band.h"

/* A UART record's timestamp after the UART's sample of the stop bit: the bus core's fixed lag, measured on its bench
 * at sample-tick shift 0 (fpga/bus/bench, c_line_fixture.py: every UART A record exactly 13 clocks; UART B one less:
 * it takes its converter's level a register earlier, top.sv). The firmware runs the decoders at shift 0
 * (bus_setup_cfg). */
#define UART_REC_LAG_A_CLKS  13
#define UART_REC_LAG_B_CLKS  12
#define UART_FRAME_MAX       11u     /* start, 8 data, parity, stop */
#define UART_BIT_OFF         2u      /* a bit outside the samples */
#define UART_FRAME_RUNS_MAX  4u      /* runs a byte takes on the band: start, data, parity, stop */

typedef struct {
    uint8_t  nbits;                   /* the frame's bits: start, data, parity if any, stop */
    uint8_t  data_bits;
    bool     parity;
    uint8_t  value, flags;            /* the record's byte and FPGA_BUS_F_UART_* */
    bool     brk;                     /* a break: the line low for the whole frame and on */
    bool     synced;                  /* the start bit is on the line's falling edge (else where the timestamp puts it) */
    int32_t  start[UART_FRAME_MAX + 1u];   /* each bit's start; [nbits]: where the stop bit ends */
    int32_t  brk_end;                 /* a break: where the line is high again (the samples' end if it is not) */
    uint8_t  want[UART_FRAME_MAX];    /* each bit's level as the record has it */
    uint8_t  seen[UART_FRAME_MAX];    /* ... and as the line has it at its middle (UART_BIT_OFF: outside) */
    uint8_t  first_bad;               /* the first bit the line disagrees with (nbits: none) */
} uart_frame_t;

/* One bit time of w's UART on its samples (1/BUS_BAND_Q sample): the decoder's timer, whole clocks at its rate. */
int32_t uart_bit_q(const bus_wave_t *w);
/* The record's converter: UART B's is B; UART A's is the one the decoder was on (dec_ch). */
unsigned uart_rec_converter(const bus_wave_t *w, const bus_rec_t *r);
/* When the record's start edge was, by its timestamp, on the waveform's time base (bus_wave_time: the samples'
 * times as the driver has them, BUS_WAVE_STAMP_LAG_CLKS on), before any line is looked at; and one frame's length in
 * core clocks. */
int64_t uart_rec_start_t(const bus_wave_t *w, const bus_rec_t *r);
int64_t uart_frame_clks(const bus_wave_t *w);
/* A UART record placed on lv (its converter's levels, bus_wave_levels). False: not a UART record, or no rate. */
bool uart_frame_on_wave(const bus_wave_t *w, const uint8_t *lv, const bus_rec_t *r, uart_frame_t *out);

/* What a byte is in its message, for the band: its data's tone and label, and an error of the message at it (NULL:
 * none; LIN's checksum, ...). */
typedef struct {
    uint8_t     tone;                 /* bus_tone_t */
    char        label[BUS_BAND_LABEL];
    const char *err;
} uart_role_t;
/* A byte's role (rec[i]), asked for each byte placed in order: the band's builders keep their count in ctx. */
typedef void (*uart_role_fn)(void *ctx, const bus_wave_t *w, uint8_t i, uart_role_t *out);
/* Bytes rec[first..last] of w on the band with their roles (role, in order): per byte its start bit, its data in
 * its role's tone and label, its parity bit, its stop bit; a break as one run "break"; the first error (framing,
 * parity, a role's) at its bit; from the first bit the line disagrees with on, the line differs. Bytes not whole in
 * the samples are not drawn; past BUS_BAND_RUNS the rest are not either (a long burst: the band ends there). */
void uart_band_roles(const bus_wave_t *w, const uint8_t *lv, uint8_t first, uint8_t last, uart_role_fn role, void *ctx,
                     bus_band_t *out);
/* Bytes rec[first..last] of w (one converter's, lv its levels) on the band: per byte its start bit, its data with the
 * byte as label (alternating tones byte by byte), its parity bit, its stop bit; a break as one run "break"; the first
 * framing or parity error at its bit; from the first bit the line disagrees with on, the line differs. */
void uart_band(const bus_wave_t *w, const uint8_t *lv, uint8_t first, uint8_t last, bus_band_t *out);

/* The line under bytes rec[first..last], for the physical strip (as bus_phys_t): each converter's code at the
 * middle of the high and of the low bits the line agreed with (rec_q: high, the idle level; dom_q: low), the bit
 * time the data bits' edges give against each byte's start edge, and the samples the slowest edge spends between
 * the levels (in: falling, out: rising). bus_phys_t: bus_band.h. */
void uart_phys_measure(const bus_wave_t *w, const uint8_t *lv, uint8_t first, uint8_t last, bus_phys_t *out);

#endif
