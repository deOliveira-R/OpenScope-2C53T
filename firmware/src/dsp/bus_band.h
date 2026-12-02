/* A unit's fields as the Bus trace's band shows them, the same for every bus family: runs, each one field between two
 * places on the waveform (1/BUS_BAND_Q sample) with its tone (the kind of field, which the screen gives a colour) and
 * its label; notches (a CAN stuff bit's place); one label over several runs (an extended CAN identifier over its two
 * parts); where the line stops agreeing with what the record says (from there nothing is drawn as known); the unit's
 * error at its place. Each family builds it from its own placement on the line (can_bits_band, ...); the screen paints
 * it (ui/bus_ui.c). Pure, host tested with its builders. */
#ifndef BUS_BAND_H
#define BUS_BAND_H

#include <stdbool.h>
#include <stdint.h>

#define BUS_BAND_Q        256     /* places: 1/256 sample, as CAN_BITS_Q */
#define BUS_BAND_RUNS     48u     /* a CAN frame has at most 21 runs (SOF, ID, SRR, IDE, ID, RTR, r1, r0, DLC, 8 bytes,
                                     CRC, its delimiter, ACK, its delimiter, EOF); the other families' units fewer
                                     than this many fields in a waveform's window */
#define BUS_BAND_NOTCHES  32u     /* CAN: at most 29 stuff bits in a frame (can_bits.h) */
#define BUS_BAND_LABEL    12u     /* the longest label and its end: "18DAF110x" */

/* The kinds of field, by what they are to the reader: the screen's colour for each (bus_ui.c band_tone). */
typedef enum {
    BUS_TONE_START = 0,           /* what opens a unit: a CAN SOF, a UART start bit, an I2C START, a LIN break */
    BUS_TONE_ID,                  /* who it is for: a CAN identifier, an I2C address, a LIN identifier */
    BUS_TONE_CTRL,                /* how it goes on: CAN's control bits and DLC, I2C's read/write bit, LIN's sync */
    BUS_TONE_DATA,                /* data, alternating with the next tone byte by byte */
    BUS_TONE_DATA_ALT,
    BUS_TONE_CHECK,               /* a check: a CRC, a parity bit, a LIN checksum */
    BUS_TONE_END,                 /* what closes it: delimiters, ACK, EOF, a stop bit, an I2C ACK and STOP */
    BUS_TONE_COUNT
} bus_tone_t;

typedef struct {
    int32_t a, b;                 /* [a, b) */
    uint8_t tone;                 /* bus_tone_t */
    char    label[BUS_BAND_LABEL];/* "" : none */
} bus_run_t;

typedef struct {
    int32_t   start, end;         /* the unit's first and last place (the view is centred on them) */
    int32_t   bit;                /* one bit's mean length: the margin shown either side is counted in bits */
    uint8_t   n;
    bus_run_t run[BUS_BAND_RUNS]; /* in order, none overlapping */
    uint8_t   notches;
    int32_t   notch[BUS_BAND_NOTCHES];
    bool      over;               /* a label over runs: [over_a, over_b) */
    int32_t   over_a, over_b;
    uint8_t   over_tone;
    char      over_label[BUS_BAND_LABEL];
    bool      differs;            /* the line differs from the record from differs_a on, up to end */
    int32_t   differs_a;
    bool      err;                /* the unit's error at err_at, by its name */
    int32_t   err_at;
    const char *err_name;
} bus_band_t;

void bus_band_clear(bus_band_t *b);
/* a run [a, b) with its tone and label (NULL: none), after the runs before it (one that begins inside the last is
 * moved to its end; nothing left of it: none kept); false: no room left */
bool bus_band_run(bus_band_t *b, int32_t a, int32_t e, uint8_t tone, const char *label);
/* a notch at place at; false: no room left */
bool bus_band_notch(bus_band_t *b, int32_t at);

/* The line under a placed unit, for the physical strip, any family: each converter's code (x BUS_PHYS_CODE_Q) at the
 * middle of the bits the line agreed with, at either level (rec_q: CAN's recessive, the UART's idle high; dom_q:
 * CAN's dominant, the low), the bit time the line's edges give (1/BUS_BAND_Q sample; 0: none to measure), and how
 * many samples the slowest edge into and out of the low (CAN: dominant) level spends between the two levels.
 * Built by can_phys_measure, uart_phys_measure. */
#define BUS_PHYS_CODE_Q    16
#define BUS_PHYS_EDGE_LO   10    /* % of the swing: an edge's sample counts as between levels from here ... */
#define BUS_PHYS_EDGE_HI   90    /* ... to here */
enum { BUS_PHYS_EDGE_IN = 0, BUS_PHYS_EDGE_OUT, BUS_PHYS_EDGES };
#define BUS_PHYS_FLAT_SAMPLES 1  /* a sample counts for its level when this many either side have it too: away from the
                                    edges, whose samples are between the levels */
typedef struct {
    uint8_t  line;                   /* the converter the unit was decoded on (the strip's "does the line fit") */
    bool     ok[2];                  /* both levels seen on converter c (a UART's: only its own line's) */
    int32_t  rec_q[2], dom_q[2];     /* codes x BUS_PHYS_CODE_Q */
    int32_t  bit_q;                  /* the bit time measured (1/BUS_BAND_Q sample); 0: no edge to measure it by */
    uint8_t  edge_samples[BUS_PHYS_EDGES];
    uint8_t  edges[BUS_PHYS_EDGES];  /* edges looked at */
} bus_phys_t;

/* For lines whose bits are not read one by one at their middle (SPI, I2C: a clock and a data line), on samples
 * [k0, k1) of n: converter c's levels (code its codes, lv its levels) as the mean code of the samples inside flat
 * stretches (BUS_PHYS_FLAT_SAMPLES), high into rec_q[c] and low into dom_q[c], ok[c] when both are seen; and, with
 * those levels known, the samples its slowest edge into and out of the low spends between them (as
 * uart_phys_measure: the samples around each change strictly between BUS_PHYS_EDGE_LO and _HI % of the swing). */
void bus_phys_levels(const uint8_t *code, const uint8_t *lv, int32_t n, int32_t k0, int32_t k1, unsigned c,
                     bus_phys_t *out);
void bus_phys_edges(const uint8_t *code, const uint8_t *lv, int32_t n, int32_t k0, int32_t k1, unsigned c,
                    bus_phys_t *out);

#endif
