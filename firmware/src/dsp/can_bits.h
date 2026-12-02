/* A CAN frame's bits, rebuilt from its record and placed on a waveform of the line, so its fields can be drawn where
 * they are and the line checked against them bit by bit.
 *
 * The record (can_catalog.h can_frame_t) says what the frame carried and where it ended; the bits follow from that:
 * SOF, the ID and control bits, the data, the CRC (computed: the record has none), stuff bits from SOF to the end of
 * the CRC, then the delimiters, ACK and EOF. Only what the record knows is built: a frame that broke stops in the
 * field it broke in (data: the whole bytes it had). The CRC of a frame with a CRC error is the one it should have
 * had, not the one sent, so its stuff bits can sit elsewhere than on the line: the placement shows where the line
 * disagrees, and what follows the first disagreement is not drawn as known.
 *
 * Placement follows the transmitter as a receiver does: the SOF where its timestamp puts it, each next bit one bit
 * time on, moved to a recessive-to-dominant edge of the line found within half a bit of where it was expected; each
 * bit's level read from the line at its middle. Positions are in 1/CAN_BITS_Q sample. Pure, host tested
 * (tests/test_can_bits.c: the bus core bench's bits, synthetic lines with drift, a waveform from the unit). */
#ifndef CAN_BITS_H
#define CAN_BITS_H

#include <stdbool.h>
#include <stdint.h>
#include "can_catalog.h"
#include "bus_wave.h"
#include "bus_band.h"

/* the longest frame: extended, 8 bytes: SOF..CRC 118 bits, at most 29 stuff bits, then 10 fixed bits */
#define CAN_BITS_MAX        160u
#define CAN_BITS_SOF        FPGA_BUS_CF_IDLE   /* the SOF's field: the bit that ends the bus core's idle */
#define CAN_BITS_STUFF_RUN  5u                 /* equal bits after which a stuff bit follows */
#define CAN_BITS_CRC_W      15u
#define CAN_BITS_EOF_W      7u
#define CAN_BITS_Q          256                /* positions: 1/256 sample */
/* The SOF timestamp is this many core clocks after the line's edge into dominant: 9 of the decoder, + 3 of the glitch
 * filter (REG_GLITCH's reset), - the 2 the waveform stores a sample late (the bus core's bench); measured on the unit
 * at a waveform shift of 0: 10 on CAN-L, 14 on CAN-H (its slower edge crosses thresholds near dominant later). */
#define CAN_SOF_TS_LAG_CLKS 10
/* ... and on the differential line (bus_wave_t diff) later by the difference's register and its glitch filter:
 * CAN_SOF_TS_DIFF_EXTRA_CLKS (can_bits.c) */

typedef struct {
    uint8_t v;          /* 0 dominant, 1 recessive */
    uint8_t field;      /* FPGA_BUS_CF_* (CAN_BITS_SOF for the SOF); a stuff bit takes the field it sits in */
    uint8_t stuff;      /* a stuff bit */
    uint8_t byte;       /* DATA: which data byte */
} can_bit_t;

typedef struct {
    uint8_t   n;
    bool      crc_built;       /* the CRC is among the bits (the frame got past its data) */
    uint16_t  crc;             /* ... computed from the bits before it */
    can_bit_t b[CAN_BITS_MAX];
} can_bits_t;

void can_bits_build(const can_frame_t *f, can_bits_t *out);

typedef struct {
    int32_t start[CAN_BITS_MAX];   /* each bit's start, 1/CAN_BITS_Q sample */
    int32_t end;                   /* ... and where the last one ends */
    uint8_t seen[CAN_BITS_MAX];    /* the line's level at the bit's middle; CAN_BIT_OFF: outside the samples */
    uint8_t n;
    uint8_t first_bad;             /* the first bit the line disagrees with (n: none) */
    uint8_t bad;                   /* how many it disagrees with */
    uint8_t resyncs;               /* bits moved to an edge */
    uint8_t last_sync;             /* the last bit moved to one (0: none; the SOF is where its timestamp put it) */
    uint8_t last_sync_ok;          /* ... of those with every bit before them as the line has it */
} can_place_t;
#define CAN_BIT_OFF 2u

/* lv: the line's levels (1 recessive), n samples; sof: the SOF's start (1/CAN_BITS_Q sample); bit: one bit time
 * (1/CAN_BITS_Q sample). */
void can_bits_place(const uint8_t *lv, uint32_t n, int32_t sof, int32_t bit, const can_bits_t *b, can_place_t *out);

/* Where a frame's error is on the line, by its kind (the record's flags, F_CAN_*; the first that is set of stuff,
 * CRC, form, ACK: a CRC error also sets ACK and form, its cause is the CRC):
 *   stuff: the sixth equal bit in a row, read on the line at the bits' places (past what was built, one bit time on);
 *   CRC:   the first bit the line disagrees with (a CRC bit that differs from the one computed);
 *   form:  the first bit the line disagrees with (the fixed-form bit that was dominant), else where the bits end;
 *   ACK:   the ACK slot (nobody acknowledged).
 * at: the bit's start (1/CAN_BITS_Q sample); bit: one bit time (the placement's). */
typedef struct {
    bool    any;
    uint8_t kind;              /* FPGA_BUS_F_CAN_STUFF .. FPGA_BUS_F_CAN_ACK */
    int32_t at;
} can_err_mark_t;
#define CAN_BITS_STUFF_ERR_RUN  (CAN_BITS_STUFF_RUN + 1u)   /* equal bits that are a stuff error */
can_err_mark_t can_bits_error(const can_frame_t *f, const can_bits_t *b, const can_place_t *p, const uint8_t *lv,
                              uint32_t n, int32_t bit);

/* The line under a placed frame, for the physical-layer strip: each converter's code at the middle of the recessive
 * and of the dominant bits the line agreed with (x CAN_PHYS_CODE_Q), the bit time the edges give (from the SOF to the
 * last bit moved to an edge; 0 with none, or when the line disagrees with any bit of the frame), and how many samples the slowest edge into and out of dominant spends
 * between the two levels (CAN_PHYS_EDGE_IN / OUT on the decoder's converter: 0 = faster than a sample). */
#define CAN_PHYS_CODE_Q    16
#define CAN_PHYS_EDGE_LO   10    /* % of the swing: an edge's sample counts as between levels from here ... */
#define CAN_PHYS_EDGE_HI   90    /* ... to here */
enum { CAN_PHYS_EDGE_IN = 0, CAN_PHYS_EDGE_OUT, CAN_PHYS_EDGES };
typedef struct {
    bool     ok[2];                  /* both levels seen on converter c */
    int32_t  rec_q[2], dom_q[2];     /* codes x CAN_PHYS_CODE_Q */
    int32_t  bit_q;                  /* the bit time measured (1/CAN_BITS_Q sample); 0: no edge to measure it by */
    uint8_t  edge_samples[CAN_PHYS_EDGES];
    uint8_t  edges[CAN_PHYS_EDGES];  /* edges looked at */
} can_phys_t;
void can_phys_measure(const bus_wave_t *w, const can_bits_t *b, const can_place_t *p, can_phys_t *out);

/* A CAN record on a waveform: its frame, its bits and their places, on lv (bus_wave_levels of the decoder's converter).
 * The SOF goes where its timestamp puts it, less CAN_SOF_TS_LAG_CLKS; a bit lasts the configured rate's bit time.
 * False: not a CAN frame. */
/* One bit time at rate on w's samples (1/CAN_BITS_Q sample). */
int32_t can_bits_bit_q(const bus_wave_t *w, uint32_t rate);
bool can_bits_on_wave(const bus_wave_t *w, const uint8_t *lv, const bus_rec_t *r, uint32_t rate, can_frame_t *f,
                      can_bits_t *b, can_place_t *p);

/* A placed frame on the trace's band (bus_band.h): a run per field (a data byte each) up to the first bit the line
 * disagrees with, labelled with the ID, the DLC, each byte ("?" after a byte the error flag may have made), "CRC",
 * "A", "EOF"; a notch at each stuff bit; an extended ID's label over both its parts; from the first disagreement on,
 * the line differs; em (may be NULL or not any): the error at its bit, by its kind. */
void can_bits_band(const can_frame_t *f, const can_bits_t *b, const can_place_t *p, const can_err_mark_t *em,
                   bus_band_t *out);

#endif
