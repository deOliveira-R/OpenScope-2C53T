/*
 * OpenScope 2C53T - the CAN catalog: every CAN ID the bus core decodes, as it comes
 *
 * One entry per ID (standard and extended are told apart: the key is {IDE, id}), in the order the IDs first came,
 * so a list read twice keeps its rows where they were and stepping through it (UP/DOWN moves the match trigger,
 * ui/bus_screen.c) is stable while new IDs arrive at its end. Per ID: frames, remote frames, frames that matched
 * the bus core's match registers, frames with each error kind, the period (mean of the gaps between frames, the
 * recent period (CAN_CAT_RECENT_SHIFT), the shortest and longest gap: their spread is the jitter), the data length
 * (and whether it varied), the newest data and the bits that have changed since the ID was first seen.
 *
 * Only a frame whose CRC came and was right (the ID is the sender's) adds an ID. A frame with an error is filed
 * under its ID when that ID is already there; one that broke before its ID was whole, or whose ID no checked frame
 * has carried (a bit flipped in the ID shows only as a CRC error at the end), is counted as malformed, per error
 * kind, under no ID. A gap in the records (the core dropped some, the decoder was restarted, a record's source had
 * another one waiting: ovr) is told with can_catalog_gap(): the next gap of every ID is then not counted as a period.
 *
 * Fed by the acquisition task as records arrive (drivers/fpga_bus.c), so it counts whatever page is on the screen;
 * readers copy under the driver's sequence count. Pure, host tested (tests/test_can_catalog.c).
 */
#ifndef CAN_CATALOG_H
#define CAN_CATALOG_H

#include <stdbool.h>
#include <stdint.h>
#include "bus_rec.h"

#define CAN_CATALOG_IDS     256u     /* IDs the catalog holds: a car's busiest bus carries ~100 (more is reported as full) */
#define CAN_KEY_IDE         (1u << FPGA_BUS_CAN_MW_IDE)   /* the key's IDE bit: where the match word has it */
#define CAN_ID_STD_MAX      0x7FFu   /* an 11-bit (standard) ID */
#define CAN_ID_EXT_MAX      0x1FFFFFFFu                   /* a 29-bit (extended) ID */
#define CAN_KEY_MAX         (CAN_KEY_IDE | CAN_ID_EXT_MAX)
#define CAN_ERR_KINDS       FPGA_BUS_CAN_M_ERR_KINDS      /* F_CAN_STUFF .. F_CAN_ACK */

/* The recent period: an exponential moving average of the gaps, each new gap pulling it 1/2^shift of the way:
 * recent += (gap - recent) / 2^shift, the step rounded toward the gap so a steady rate is reached exactly (no drift,
 * no bias). It weighs about the last 2^shift = 8 gaps, so it follows a rate change in a few of the ID's own frames,
 * whatever that rate is: from a period P to P/2 it is past a 30 % change after 7 frames (0.5 * (7/8)^7 < 0.2), and
 * back within 4. One late frame moves it by an eighth of its lateness. A shift of 3: fast enough to show a short
 * change, slow enough that jitter stays far below 30 %. */
#define CAN_CAT_RECENT_SHIFT 3u

/* A CAN record (FPGA_BUS_REC_CAN) read out. */
typedef struct {
    uint32_t key;                 /* {IDE, id}: CAN_KEY_IDE | id */
    bool     ide, rtr;
    uint8_t  dlc;                 /* as sent (0..15) */
    uint8_t  ndata;               /* data bytes received whole: the DLC's (8 at most), none for a remote frame, fewer
                                   * when it broke in its data (FPGA_BUS_CAN_W2_NWHOLE; a core before B2 cannot tell) */
    uint8_t  data[FPGA_BUS_CAN_DATA_MAX];
    bool     last_unsure;         /* data[ndata - 1] may hold error-flag bits: a stuff error came so soon after its last
                                   * bit that the flag may have begun inside it (FPGA_BUS_CAN_W2_LAST_UNSURE; only that
                                   * byte can be; a core before B3 leaves it false) */
    uint8_t  field;               /* where the frame ended: FPGA_BUS_CF_EOF when it was whole */
    uint8_t  errs;                /* bit k: error kind k (F_CAN_STUFF .. F_CAN_ACK) */
    bool     matched;             /* F_CAN_MATCH */
    bool     id_whole;            /* the ID (and IDE) were received in full */
    bool     id_sure;             /* ... and the CRC that covers them came and was right */
} can_frame_t;

/* False for a record that is not a CAN frame. */
bool can_frame_from_rec(const bus_rec_t *r, can_frame_t *f);

/* The key as text: 3 hex digits for a standard ID, 8 and an 'x' for an extended one. */
void can_key_text(uint32_t key, char *out, unsigned n);
/* A key a frame can carry: a standard ID within 11 bits, an extended one within 29. */
bool can_key_valid(uint32_t key);

typedef struct {
    uint32_t key;
    uint32_t frames, rtr, matched;
    uint32_t err[CAN_ERR_KINDS];
    int64_t  first_ts, last_ts;                 /* 125 MHz cycles (bus_rec_t ts_ext), of the frames' SOF */
    int64_t  period_sum;                        /* the gaps counted, summed */
    uint32_t periods;                           /* ... how many */
    uint32_t period_recent;                     /* cycles: the recent period (CAN_CAT_RECENT_SHIFT), the first gap's
                                                 * at first */
    uint32_t period_min, period_max;            /* cycles */
    uint32_t epoch;                             /* the catalog's gap epoch at the last frame */
    uint8_t  dlc;                               /* the newest data frame's */
    bool     dlc_varied;
    bool     has_data;                          /* a whole data frame has come */
    uint8_t  ndata;
    uint8_t  data[FPGA_BUS_CAN_DATA_MAX];       /* the newest whole data frame's */
    uint8_t  changed[FPGA_BUS_CAN_DATA_MAX];    /* bits that differed between two whole data frames */
} can_cat_entry_t;

typedef struct {
    uint32_t n;                                 /* entries */
    uint32_t frames;                            /* CAN frames fed */
    uint32_t full;                              /* frames of a new ID that found the catalog full */
    uint32_t malformed;                         /* frames with an error and no ID to trust (see above) */
    uint32_t malformed_err[CAN_ERR_KINDS];
    uint32_t gaps;
    uint32_t epoch;                             /* moves at every gap */
} can_cat_head_t;

typedef struct {
    can_cat_head_t  h;
    can_cat_entry_t e[CAN_CATALOG_IDS];
} can_catalog_t;

void can_catalog_clear(can_catalog_t *c);
/* A record into the catalog (any type: what is not CAN is ignored). */
void can_catalog_feed(can_catalog_t *c, const bus_rec_t *r);
/* Records were lost or the decoder restarted: no period across it. */
void can_catalog_gap(can_catalog_t *c);
/* The entry with key, or -1. */
int  can_catalog_find(const can_catalog_t *c, uint32_t key);

/* The mean period in cycles (0: none counted yet); the recent period (likewise); the spread (max - min) in cycles. */
uint32_t can_cat_period(const can_cat_entry_t *e);
uint32_t can_cat_period_recent(const can_cat_entry_t *e);
uint32_t can_cat_jitter(const can_cat_entry_t *e);

/* A step of the match through the catalog in arrival order: from no match (on = false) dir > 0 goes to the first
 * ID, dir < 0 to the last; from an ID, to the next or previous one, and past either end to no match; from a key
 * the catalog does not hold, as from no match. An empty catalog stays at no match. */
typedef struct { bool on; uint32_t key; } can_step_t;
can_step_t can_catalog_step(const can_catalog_t *c, bool on, uint32_t key, int dir);

#endif
