/*
 * OpenScope 2C53T - the CAN baseline: what a bus does by itself, learned once, then the live bus compared with it
 *
 * Learning: the catalog (can_catalog.h) is cleared and runs on the bus left alone for as long as the user wants;
 * can_base_learn() then copies what it found into a baseline: per ID its frames, its mean and longest period, its
 * data length, its newest data, and its noisy bits (the catalog's changed[]: counters, checksums, live values, the
 * bits that moved with nobody touching anything). The baseline holds durations only, never times: the core's clock
 * starts again at every load, so a baseline kept in flash shares no time base with a later bus.
 *
 * Comparing: the catalog is cleared again and fills from the live bus; each live entry is compared with its
 * baseline entry (can_base_compare) and the baseline IDs the live bus no longer sends are listed (can_base_gone).
 * The classes are the computer-side compare's (scripts/bus_compare.py), with its thresholds where they apply.
 *
 * The bits of an ID that moved beyond the baseline: with the catalog cleared when comparing began, a bit that
 * differed from the baseline's newest data in any live frame either still differs in the newest one (live.data ^
 * base.data) or changed between two live frames since (live.changed): their OR is every bit that ever differed,
 * and minus the baseline's noisy bits it is what the bus did that it does not do by itself. It is exact over the
 * bytes every live frame carried: the catalog follows changes only over the bytes two frames both had, so with a
 * varying length (flagged DLC) a change in the longer frames' last bytes can hide.
 *
 * Pure, host tested (tests/test_can_baseline.c).
 */
#ifndef CAN_BASELINE_H
#define CAN_BASELINE_H

#include <stdbool.h>
#include <stdint.h>
#include "can_catalog.h"

#define CAN_BASE_CYCLES_PER_MS   125000u    /* the bus core's timestamps: 125 MHz cycles */

/* The RAM a baseline may take: its room in the Bus instrument's share of the shared pool (dsp/bus_pool.h), which is
 * 102400 bytes (the FFT's footprint with CMSIS DSP, dsp/shared_mem.h) less the 90544 the rest of that share takes
 * (measured for the target). dsp/shared_mem.c checks the whole share against the pool; this keeps the baseline's own
 * growth visible where it is made. */
#define CAN_BASE_RAM_MAX         11856u

/* Frames and periods are only ever compared with the small minimums below (and shown): counted to this and held. */
#define CAN_BASE_COUNT_MAX       UINT16_MAX

/* bus_compare.py RATE_CHANGE_FRACTION (0.3), as a ratio. It compares rates; the unit has periods, and
 * |ra - rb| / max(ra, rb) is |pa - pb| / max(pa, pb) for ra = 1/pa, rb = 1/pb: the same fraction, of the longer
 * period.
 * The live side is the catalog's recent period (can_cat_period_recent, about the last 8 gaps): like the script's
 * windows, it judges what the bus does now, not the average since comparing began (which would show a change late,
 * keep it long after the bus came back, and miss a short one after a long compare). It is set against the band of
 * gaps the ID showed while learning, from its shortest to its longest: an average of gaps stays inside the band of
 * those gaps, so an ID that behaves as it did stays in it, whether its band is a cyclic ID's jitter or a bursty ID's
 * span from its in-burst gap to its pause. The rate changed when the recent period is off the band by more than the
 * fraction of the longer period: below shortest * (1 - fraction), or above longest / (1 - fraction).
 * The limit: a bursty ID whose rate changes while its gaps stay inside the learned band (more or fewer frames a
 * burst, the same spacing) is not flagged here; the script's window counts still see it. */
#define CAN_BASE_RATE_CHANGE_FRACTION_NUM 3u
#define CAN_BASE_RATE_CHANGE_FRACTION_DEN 10u
/* bus_compare.py RATE_MIN_DELTA_FRAMES (3) is a window rule: a frame more or less at a window's edge moves a count,
 * so counts must differ by 3. A period has no edge; what it needs is enough gaps to stand for a rate: at least as many
 * on both sides (on the live side, counted since comparing began). */
#define CAN_BASE_RATE_MIN_PERIODS 3u
/* bus_compare.py NOISE_MIN_FRAMES (3): fewer baseline frames than this cannot show a counter moving, so which bits
 * are noisy is not known (the live side needs no minimum here: its moved bits are against the baseline's data). */
#define CAN_BASE_NOISE_MIN_FRAMES 3u
/* An ID is stopped once it has been silent for longer than this many of its baseline periods (a receiver times a
 * cyclic message out after a few missed cycles; 5 is well past any jitter), longer than the longest gap the baseline
 * itself showed (a bursty ID's pauses are its own), and at least CAN_BASE_STOP_MIN_MS: the screen reads the catalog
 * a poll and a paint behind the bus, and a 1 ms ID that misses a few frames under load has not stopped. */
#define CAN_BASE_STOP_PERIODS    5u
#define CAN_BASE_STOP_MIN_MS     100u

typedef struct {
    uint32_t key;                       /* {IDE, id}, as the catalog's */
    uint32_t period;                    /* mean, cycles (0: fewer than two frames in a row) */
    uint32_t period_min;                /* the shortest gap, cycles */
    uint32_t period_max;                /* the longest gap, cycles */
    uint16_t frames;                    /* held at CAN_BASE_COUNT_MAX */
    uint16_t periods;                   /* gaps counted, held likewise */
    uint8_t  dlc : 4, ndata : 4;        /* the newest data frame's */
    uint8_t  dlc_varied : 1, has_data : 1;
    uint8_t  data[FPGA_BUS_CAN_DATA_MAX];   /* the newest whole data frame's */
    uint8_t  noisy[FPGA_BUS_CAN_DATA_MAX];  /* bits that moved by themselves while learning */
} can_base_entry_t;

typedef struct {
    int64_t  span;                      /* the learn's length, cycles: newest frame - oldest frame */
    uint32_t n;
} can_base_head_t;

typedef struct {
    can_base_head_t  h;
    can_base_entry_t e[CAN_CATALOG_IDS];
} can_base_t;

_Static_assert(sizeof(can_base_t) <= CAN_BASE_RAM_MAX, "the baseline outgrew its RAM");

/* The catalog's state now into a baseline. */
void can_base_learn(can_base_t *b, const can_catalog_t *c);
/* The entry with key, or NULL. */
const can_base_entry_t *can_base_find(const can_base_t *b, uint32_t key);

/* What differs between a live entry and the baseline. */
#define CAN_BASE_NEW       (1u << 0)    /* not in the baseline */
#define CAN_BASE_STOPPED   (1u << 1)    /* silent for longer than the baseline's rate allows */
#define CAN_BASE_RATE      (1u << 2)    /* the recent period is outside the baseline's band of gaps by more than
                                           the rate fraction: shows within a few frames, clears when the bus is back */
#define CAN_BASE_DLC       (1u << 3)    /* another data length, or varying now and not then (an ID whose length
                                           varied by itself while learning has no length to differ from) */
#define CAN_BASE_LOW_CONF  (1u << 4)    /* the baseline had too few frames to tell its noisy bits */
#define CAN_BASE_MOVED     (1u << 5)    /* moved[] has a bit */

typedef struct {
    uint32_t flags;                     /* CAN_BASE_* */
    uint8_t  moved[FPGA_BUS_CAN_DATA_MAX];  /* bits that moved beyond the baseline (a new ID: every bit it carries) */
} can_base_cmp_t;

/* A live entry against the baseline; now: the bus time (cycles, the live catalog's base) to judge silence by. */
void can_base_compare(const can_base_t *b, const can_cat_entry_t *e, int64_t now, can_base_cmp_t *out);

/* The live catalog, read an entry at a time (on the device, a copy taken under the driver's sequence count; over a
 * plain catalog, can_base_src_catalog). Both return false for none. */
typedef struct {
    bool (*at)(void *ctx, uint32_t i, can_cat_entry_t *out);      /* the i-th entry in arrival order */
    bool (*find)(void *ctx, uint32_t key, can_cat_entry_t *out);  /* the entry with key */
    void *ctx;
} can_base_src_t;

can_base_src_t can_base_src_catalog(const can_catalog_t *c);

/* Baseline IDs the live bus no longer sends: no catalog entry, or a stopped one. An ID with no catalog entry is
 * judged as silent since the comparison began (since: the bus time then, cycles): in the first moments no ID reads
 * gone only because it has not come yet. Writes the first max baseline indexes to idx; returns how many there are. */
uint32_t can_base_gone(const can_base_t *b, const can_base_src_t *src, int64_t since, int64_t now,
                       uint16_t *idx, uint32_t max);

/* Counts for the header line: IDs new, gone, with a rate change, a DLC change, moved bits (each ID once per class). */
typedef struct { uint32_t new_ids, gone, rate, dlc, moved; } can_base_sum_t;
void can_base_summary(const can_base_t *b, const can_base_src_t *src, int64_t since, int64_t now, can_base_sum_t *out);

/* The baseline as a little-endian blob ("OBL1", version, count, span, the entries), for the flash store (whose CRC
 * covers it whole). Neither side holds the blob whole (RAM has no room for a second baseline): blob_read gives bytes
 * [off, off + n) of it (off + n <= blob_len), load takes it through a reader and refuses a blob that is not exactly
 * one baseline of this version. */
#define CAN_BASE_MAGIC        0x314C424Fu  /* "OBL1" little-endian */
#define CAN_BASE_VERSION      2u           /* 2: the shortest gap; a version-1 blob (without it) is refused: learn
                                              again */
#define CAN_BASE_BLOB_HEAD    16u          /* magic 4, version 2, count 2, span 8 */
#define CAN_BASE_BLOB_ENTRY   39u          /* key 4, period 4, period_min 4, period_max 4, frames 2, periods 2,
                                              dlc 1, ndata 1, flags 1, data 8, noisy 8 */
#define CAN_BASE_BLOB_MAX     (CAN_BASE_BLOB_HEAD + CAN_CATALOG_IDS * CAN_BASE_BLOB_ENTRY)
typedef bool (*can_base_read_fn)(void *ctx, uint32_t off, void *buf, uint32_t len);
uint32_t can_base_blob_len(const can_base_t *b);
void     can_base_blob_read(const can_base_t *b, uint32_t off, uint8_t *buf, uint32_t n);
bool     can_base_load(can_base_read_fn rd, void *ctx, uint32_t len, can_base_t *b);

#endif
