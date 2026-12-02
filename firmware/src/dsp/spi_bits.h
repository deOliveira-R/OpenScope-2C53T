/* An SPI word's bits, placed from its record on a waveform of the two lines, and a frame of words on the trace's band:
 * what uart_bits.h is for UART, for the bus core's SPI records (fpga/bus/rtl/spi_dec.sv).
 *
 * The decoder has SCK on its own converter (dec_ch: bus_setup.c pair) and the data line on the other. It takes a bit
 * at each sampling edge of SCK (rising when CPOL == CPHA, else falling) and writes a word's record when it has 8, a
 * fixed lag after the last one's edge. A frame ends when SCK has been still for the gap: the record then (a partial
 * word with the bits it got, else REC_SPI_END) comes that lag after the gap's end. So a word is placed by walking back
 * from its record's time on the clock's levels: a whole word's last sampling edge is there (within a sample), a
 * partial word's is the last one before it (SCK was still since), and its other bits are the sampling edges before
 * that, counted on the line (a clock need not be regular, so no period is assumed). Each bit is read on the data
 * line at its edge, where the decoder took it. What the record says is what is expected, so a bit the line disagrees
 * with means the placement or the setting (mode, bit order) is wrong, not the word. Positions are in 1/BUS_BAND_Q
 * sample. Pure, host tested (tests/test_spi_bits.c: the bus core bench's waveforms with every edge's true time,
 * tests/bus_line_fixture.h). */
#ifndef SPI_BITS_H
#define SPI_BITS_H

#include <stdbool.h>
#include <stdint.h>
#include "bus_wave.h"
#include "bus_band.h"

/* An SPI record's timestamp after its line event (a word: its last sampling edge; a frame's end: the gap's end): the
 * bus core's fixed lag, measured on its bench at sample-tick shift 0 (fpga/bus/bench, c_line_fixture.py: every SPI
 * word and end record exactly 13 clocks). The firmware runs the decoders at shift 0 (bus_setup_cfg). */
#define SPI_REC_LAG_CLKS       13
/* The record's line event and the edge on the waveform's levels may be a sample apart: the decoder's front end takes
 * the converter's code a register away from the waveform's memory (as UART B's lag is a clock less, uart_bits.h). */
#define SPI_EDGE_SLACK_SAMPLES 1
#define SPI_WORD_MAX           FPGA_BUS_SPI_WORD_BITS
#define SPI_REC_NBITS_SH       12u     /* REC_SPI_WORD's payload: {bits received (15:12), 0000, data (7:0)} */
#define SPI_REC_NBITS_MASK     0xFu
#define SPI_REC_DATA_MASK      ((1u << FPGA_BUS_SPI_WORD_BITS) - 1u)
#define SPI_MODE_CPOL          1u      /* bus_cfg_t spi_mode: bit 1 */
#define SPI_MODE_CPHA          0u      /* ... bit 0 */
/* A partial word's label: its bits as the line had them, first one first, after this ("0b 101": three bits). A whole
 * word's is its value in hex ("A5"); the binary tells the two apart and shows what arrived without guessing the bits
 * that did not. */
#define SPI_PART_PREFIX        "0b "   /* the space: a run too narrow for the whole shows the bits alone (band_paint) */

typedef struct {
    uint8_t  nbits;                   /* bits the record has: SPI_WORD_MAX, fewer in a partial word */
    uint8_t  value, flags;            /* the word (a partial word: its bits only, as a value in the bit order) and
                                         FPGA_BUS_F_SPI_* */
    bool     part;                    /* a partial word: the frame ended inside it */
    bool     in_samples;              /* its record's line event and all its bits' edges are in the samples (else the
                                         window cut it: nothing placed, and nothing wrong with the line) */
    bool     synced;                  /* ... and its last edge is where the record says (else nothing placed: the line
                                         differs) */
    int32_t  edge[SPI_WORD_MAX];      /* each bit's sampling edge */
    int32_t  half;                    /* half a clock period here: from the word's edges (a one-bit word: to the clock's
                                         nearest other edge) */
    uint8_t  want[SPI_WORD_MAX];      /* each bit's level as the record has it, in line order */
    uint8_t  seen[SPI_WORD_MAX];      /* ... and as the data line has it at its edge */
    uint8_t  first_bad;               /* the first bit the line disagrees with (nbits: none) */
} spi_word_t;

/* The clock's converter (the decoder's, dec_ch) and the data line's (the other one). */
unsigned spi_clk_converter(const bus_wave_t *w);
unsigned spi_data_converter(const bus_wave_t *w);
/* The level SCK goes to at a sampling edge: 1 (rising) when CPOL == CPHA, else 0 (w's spi_mode). */
uint8_t spi_sample_level(const bus_wave_t *w);
/* When a word record's first sampling edge was, on the waveform's time base (bus_wave_time), found on the clock's
 * codes with no levels buffer (bus_wave_edges); a sample before the first when the word began before the samples; the
 * timestamp's moment (its line event) for a frame's end or a word whose event is not in the samples. */
int64_t spi_rec_start_t(const bus_wave_t *w, const bus_rec_t *r);
/* A word record placed on clk / dat (the clock's and the data line's levels, bus_wave_levels). False: not a word. */
bool spi_word_on_wave(const bus_wave_t *w, const uint8_t *clk, const uint8_t *dat, const bus_rec_t *r, spi_word_t *out);

/* Words rec[first..last] of w on the band (those the window cut skipped): per word one run from half a clock before its first sampling edge to
 * half a clock after its last, labelled with the word (a partial word: SPI_PART_PREFIX and its bits), alternating
 * tones word by word; a frame's end (REC_SPI_END) is not a run. From the first bit the line disagrees with on (or a
 * word whose edges are not on the clock where its record says), the line differs. bit: one clock period. */
void spi_band(const bus_wave_t *w, const uint8_t *clk, const uint8_t *dat, uint8_t first, uint8_t last, bus_band_t *out);

/* The lines under words rec[first..last], for the physical strip (bus_phys_t): both converters' high (rec_q) and
 * low (dom_q) codes over the words, one clock period from the edges of the words the line agreed with (bit_q), and
 * the samples the clock's slowest edge spends between its levels. */
void spi_phys_measure(const bus_wave_t *w, const uint8_t *clk, const uint8_t *dat, uint8_t first, uint8_t last,
                      bus_phys_t *out);

#endif
