/* Records of OpenScope's bus analyser core (fpga/bus): the 16-bit words op 11 reads from its FIFO, turned into
 * records. Word 0 = {type, number of words, overrun, flags}, words 1-2 = the 32-bit timestamp (125 MHz cycles, low
 * half first), then the payload (fpga/bus/rtl/bus_pkg.sv, FPGA_BUS_REC_*).
 *
 * The parser keeps a record that one read split from the next (a read takes the words written so far), extends the
 * timestamp past its 34 s wrap (records are close to time order: CAN's carries its SOF, so it can be older than
 * records written before it; any two records the parser sees are far closer than half the wrap), and adds up the
 * records the core dropped (REC_LOST). A header the core cannot write (an unknown type, or a length that is not its
 * type's) is counted and skipped a word at a time: the parser does not guess. Pure, host tested
 * (tests/test_bus_rec.c, against the bus core's bench). */
#ifndef BUS_REC_H
#define BUS_REC_H

#include <stdbool.h>
#include <stdint.h>
#include "../drivers/fpga_bus_regs.h"

typedef struct {
    uint8_t  type;                               /* FPGA_BUS_REC_* */
    uint8_t  words;                              /* the record's length in words, header included */
    uint8_t  flags;                              /* the header's low 7 bits (FPGA_BUS_F_*) */
    bool     ovr;                                /* the source had another record while this one waited */
    uint32_t ts;                                 /* the timestamp as the core wrote it */
    int64_t  ts_ext;                             /* ... extended past the wrap: 125 MHz cycles since an arbitrary start */
    uint8_t  npay;
    uint16_t pay[FPGA_BUS_REC_PAY_MAX];
} bus_rec_t;

typedef struct {
    uint16_t part[FPGA_BUS_REC_WORDS_MAX];       /* a record not complete yet */
    uint8_t  npart;
    bool     ts_any;
    uint32_t ts_prev;
    int64_t  ts_ext;
    uint32_t records;                            /* records given out */
    uint32_t lost;                               /* records the core dropped (sum of REC_LOST) */
    uint32_t bad_words;                          /* words skipped as no record's header */
} bus_rec_parser_t;

typedef void (*bus_rec_sink_fn)(void *ctx, const bus_rec_t *rec);

void bus_rec_init(bus_rec_parser_t *p);

/* Whether h can be a record's header: a type the core writes, with that type's length (CAN: 6 to 10 words, by its
 * data length). */
bool bus_rec_header_ok(uint16_t h);

/* n words in FIFO order; every whole record goes to sink. Returns the records given out. */
uint32_t bus_rec_feed(bus_rec_parser_t *p, const uint16_t *w, uint32_t n, bus_rec_sink_fn sink, void *ctx);

/* The same from op 11's data bytes (after its 3-byte header), high byte first; nbytes must be even (the core counts
 * a word read once its high byte has gone out, so a read always takes whole words). Returns false on an odd count
 * (nothing fed). */
bool bus_rec_feed_bytes(bus_rec_parser_t *p, const uint8_t *b, uint32_t nbytes, bus_rec_sink_fn sink, void *ctx,
                        uint32_t *nrec);

#endif
