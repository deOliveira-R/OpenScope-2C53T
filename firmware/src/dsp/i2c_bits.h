/* An I2C byte's bits, placed from its record on a waveform of SCL and SDA, and a transaction on the trace's band: what
 * uart_bits.h is for UART, for the bus core's I2C records (fpga/bus/rtl/i2c_dec.sv).
 *
 * The decoder has SCL on its own converter (dec_ch: bus_setup.c pair) and SDA on the other. It takes a bit at each
 * SCL rise and writes a byte's record (its 8 bits and the ACK) a fixed lag after the 9th rise; a STOP's (SDA rising
 * while SCL is high) the same lag after it. So a byte is placed by walking back from its record's time on SCL's
 * levels: the ACK's rise is there (within a sample), the byte's other bits are the 8 rises before it, counted on the
 * line (a slave may stretch the clock, so no period is assumed); each bit's cell runs from the SCL fall before its
 * rise to the one after, and its level is read on SDA in the middle of SCL's high. A byte that follows a START or a
 * repeated START (F_I2C_START, F_I2C_RSTART) has it before its first rise: SDA's last fall there, SCL high. What the
 * record says is what is expected, so a bit the line disagrees with means the placement is wrong, not the byte.
 * Positions are in 1/BUS_BAND_Q sample. Pure, host tested (tests/test_i2c_bits.c: the bus core bench's waveforms with
 * every edge's true time, tests/bus_line_fixture.h). */
#ifndef I2C_BITS_H
#define I2C_BITS_H

#include <stdbool.h>
#include <stdint.h>
#include "bus_wave.h"
#include "bus_band.h"

/* An I2C record's timestamp after its line event (a byte: its ACK bit's SCL rise; a STOP: SDA's rise): the bus core's
 * fixed lag, measured on its bench at sample-tick shift 0 (fpga/bus/bench, c_line_fixture.py: every I2C byte and STOP
 * record exactly 13 clocks). The firmware runs the decoders at shift 0 (bus_setup_cfg). */
#define I2C_REC_LAG_CLKS       13
/* The record's line event and the edge on the waveform's levels may be a sample apart (as SPI_EDGE_SLACK_SAMPLES). */
#define I2C_EDGE_SLACK_SAMPLES 1
#define I2C_BITS               FPGA_BUS_I2C_BITS      /* 8 data + ACK */
#define I2C_ACK                (I2C_BITS - 1u)        /* the ACK's bit */
#define I2C_RW                 (I2C_ACK - 1u)         /* the address byte's R/W bit */
#define I2C_REC_ACK_BIT        8u      /* REC_I2C_BYTE's payload: {0000000, ack (8), data (7:0)} */
#define I2C_REC_DATA_MASK      0xFFu

/* The longest rise time of SDA and SCL, UM10204 rev. 7 (2021) table 10 (t_r), for the screen to compare
 * i2c_phys_measure's against; the specification times it from 30 % to 70 % of VDD (its timing diagram), and so does
 * i2c_phys_measure, of the levels the line shows (an RC rise's 10-90 % is 2.6 times its 30-70 %: measured that way it
 * would read a good pull-up as a weak one). */
#define I2C_TR_MAX_SM_NS       1000    /* standard mode, up to 100 kbit/s */
#define I2C_TR_MAX_FM_NS       300     /* fast mode, up to 400 kbit/s */
#define I2C_TR_MAX_FMP_NS      120     /* fast mode plus, up to 1 Mbit/s */
#define I2C_TR_LO_PCT          30      /* % of the swing: a rise is timed from here ... */
#define I2C_TR_HI_PCT          70      /* ... to here (UM10204 t_r) */

typedef struct {
    uint8_t  value, flags;            /* the record's byte and FPGA_BUS_F_I2C_* */
    bool     ack;                     /* acknowledged (SDA low in the 9th bit) */
    bool     addr;                    /* an address byte: the first after a (repeated) START, R/W in bit 0 */
    bool     in_samples;              /* its record's line event and its 9 rises are in the samples (else the window
                                         cut it: nothing placed, and nothing wrong with the line) */
    bool     synced;                  /* ... and the ACK's rise is where the record says (else nothing placed: the line
                                         differs) */
    bool     has_start;               /* its START or repeated START found before the first bit */
    int32_t  start_at;
    int32_t  rise[I2C_BITS];          /* each bit's SCL rise */
    int32_t  cell[I2C_BITS + 1u];     /* bit i from cell[i] (the SCL fall before its rise) to cell[i + 1] */
    uint8_t  want[I2C_BITS];          /* each bit's level as the record has it (the ACK: 0) */
    uint8_t  seen[I2C_BITS];          /* ... and as SDA has it in SCL's high */
    uint8_t  first_bad;               /* the first bit the line disagrees with (I2C_BITS: none) */
} i2c_byte_t;

typedef struct {
    bool     in_samples;              /* its record's line event is in the samples */
    bool     synced;                  /* ... and SDA rises while SCL is high there */
    int32_t  at;                      /* the STOP: SDA's rise */
    int32_t  scl_rise;                /* SCL's rise before it */
} i2c_stop_t;

/* SCL's converter (the decoder's, dec_ch) and SDA's (the other one). */
unsigned i2c_scl_converter(const bus_wave_t *w);
unsigned i2c_sda_converter(const bus_wave_t *w);
/* When a record's line begins, on the waveform's time base (bus_wave_time), found on the codes with no levels buffer
 * (bus_wave_edges): a byte's START or repeated START (SDA's last fall before its first rise) if it has one, else its
 * first SCL rise (a sample before the first when the byte began before the samples); a STOP: SDA's rise; the
 * timestamp's moment (its line event) when that is not in the samples. */
int64_t i2c_rec_start_t(const bus_wave_t *w, const bus_rec_t *r);
/* A byte record / a STOP record placed on scl / sda (their levels, bus_wave_levels). False: not that record. */
bool i2c_byte_on_wave(const bus_wave_t *w, const uint8_t *scl, const uint8_t *sda, const bus_rec_t *r, i2c_byte_t *out);
bool i2c_stop_on_wave(const bus_wave_t *w, const uint8_t *scl, const uint8_t *sda, const bus_rec_t *r, i2c_stop_t *out);

/* Records rec[first..last] of w (a transaction) on the band, those the window cut skipped: a START as a run "S" (repeated: "Sr") to SCL's fall; an
 * address byte's 7 address bits as ID labelled with the address in hex and the direction ("50 W", "50 R"), its R/W
 * bit as CTRL; data bytes in hex, alternating tones; each ACK bit as END labelled "A", a NACK "N"; a STOP as "P" from
 * SCL's rise to SDA's. A NACK of a data byte is the bus's own way to end a read or refuse a byte, not an error; a NACK
 * of an address byte means no device answered it: the unit's error "NACK" at its ACK bit. From the first bit the line
 * disagrees with on (or a record whose edges are not where it says), the line differs. bit: one SCL period. */
void i2c_band(const bus_wave_t *w, const uint8_t *scl, const uint8_t *sda, uint8_t first, uint8_t last, bus_band_t *out);

/* The lines under records rec[first..last], for the physical strip: phys as bus_phys_t (both converters' high, rec_q,
 * and low, dom_q, codes; one SCL period from the rises of the bytes the line agreed with, bit_q; the samples SCL's
 * slowest edge spends between its levels), and per converter the slowest rise from I2C_TR_LO_PCT to _HI_PCT of its levels,
 * interpolated between the samples (1/BUS_BAND_Q sample; an edge quicker than a sample reads as up to a sample: the
 * waveform's rate bounds what can be told), with the rises looked at. A slow rise is a weak pull-up or a heavy line:
 * i2c_q_ns turns it into ns for I2C_TR_MAX_*. */
typedef struct {
    bus_phys_t phys;
    int32_t    rise_q[2];
    uint8_t    rises[2];
} i2c_phys_t;
void i2c_phys_measure(const bus_wave_t *w, const uint8_t *scl, const uint8_t *sda, uint8_t first, uint8_t last,
                      i2c_phys_t *out);
/* A length on w's samples (1/BUS_BAND_Q sample) in ns. */
int32_t i2c_q_ns(const bus_wave_t *w, int32_t q);

#endif
