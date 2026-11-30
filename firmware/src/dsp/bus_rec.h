/* Records of OpenScope's bus analyser core (fpga/bus): the 16-bit words op 11 reads from its FIFO, turned into
 * records. Word 0 = {type, number of words, overrun, flags}, words 1-2 = the 32-bit timestamp (125 MHz cycles, low
 * half first), then the payload (fpga/bus/rtl/bus_pkg.sv, FPGA_BUS_REC_*).
 *
 * The parser keeps a record that one read split from the next (a read takes the words written so far), extends the
 * timestamp past its 34 s wrap (records are close to time order: CAN's carries its SOF, so it can be older than
 * records written before it; two records further apart than half the wrap need the caller's hint, bus_ts_extend), and adds up the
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

/* Records the firmware writes next to the core's, in the same stream (the record ring, the stream to the computer):
 * types above every 4-bit core type. */
#define BUS_REC_MARK          0x10u   /* an event mark: pay[0] its number, pay[1] its source (BUS_MARK_SRC_*) */
#define BUS_REC_GAP           0x11u   /* records missing here: pay[0] why (BUS_GAP_*), pay[1..2] how many (low first;
                                         0: not known) */
#define BUS_MARK_SRC_KEY      1u      /* the OK key on the Bus page */
#define BUS_MARK_SRC_SHELL    2u      /* `bus mark` */
#define BUS_MARK_F_EST        0x01u   /* flags: the time is the newest record's plus the MCU's time since it (1 ms
                                         ticks, so within ~2 ms of the moment) */
#define BUS_MARK_F_NOBASE     0x02u   /* ... no record yet in this load: no time (ts_ext 0) */
#define BUS_GAP_RING_FULL     1u      /* the ring had no room (its reader fell behind): the count is exact */
#define BUS_GAP_RESTART       2u      /* the decoder was stopped and its FIFO dropped (a setting, a level capture, a
                                         resync): what came meanwhile is not known */

/* The 32-bit timestamp, extended (125 MHz cycles since an arbitrary start: one base per core load, the core's clock
 * runs from its load). Between two records the nearer way round the 34 s wrap is taken, or, when the caller says how
 * long it has been (hint, cycles, a few ms off at most; < 0: not known), the way nearest the hint: an idle bus can be
 * quiet for longer than half the wrap. */
typedef struct {
    bool     any;
    uint32_t prev;
    int64_t  ext;
} bus_ts_ext_t;

#define BUS_TS_HINT_NONE  (-1)
int64_t bus_ts_extend(bus_ts_ext_t *t, uint32_t ts, int64_t hint);

typedef struct {
    uint16_t part[FPGA_BUS_REC_WORDS_MAX];       /* a record not complete yet */
    uint8_t  npart;
    bus_ts_ext_t ts;                             /* the time base: kept by bus_rec_resync */
    int64_t  hint;                               /* cycles since the newest record, for the next one (BUS_TS_HINT_NONE) */
    uint32_t records;                            /* records given out */
    uint32_t lost;                               /* records the core dropped (sum of REC_LOST) */
    uint32_t bad_words;                          /* words skipped as no record's header */
} bus_rec_parser_t;

typedef void (*bus_rec_sink_fn)(void *ctx, const bus_rec_t *rec);

void bus_rec_init(bus_rec_parser_t *p);
/* Out of step or a FIFO dropped: forget the record in progress and the counts, keep the time base (one per core
 * load: the core's clock does not stop with its decoders). */
void bus_rec_resync(bus_rec_parser_t *p);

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
