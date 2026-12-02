/*
 * OpenScope 2C53T - the bus analyser core's driver (fpga_bus.c)
 *
 * The Bus instrument loads OpenScope's bus analyser core (fpga/bus) into the FPGA in place of the capture core,
 * configures a decoder, and empties the core's record FIFO every FPGA_BUS_POLL_MS into a ring the consumers take
 * records from. The core of the family asked for comes from the flash core store (util/fpga_cores.h,
 * scripts/fpga_put.py: development) when it holds a valid one, else from the image (fpga_builtin_cores.h: the
 * release), accepted only when its answer to E2 names that family; leaving loads the compiled-in capture core again.
 *
 * The ring is the Bus instrument's part of the shared pool (dsp/bus_pool.h): attached when the Bus posture takes
 * the pool, detached before it gives it back (tasks/input_handler.c). The CAN catalog sits next to it and is fed
 * from the same records (dsp/can_catalog.h). A bus core loaded with no ring attached (by
 * `fpga reload core N` or scripts/fpga_put.py --load under another instrument) decodes, but its records are only
 * counted (no_ring) and kept as the last one: nothing is written into a pool another owner holds.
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
#include "../dsp/bus_pool.h"
#include "../util/fpga_cores.h"

#define FPGA_BUS_POLL_MS          1u     /* one tick: a FIFO emptied at every poll keeps what a burst leaves
                                            (fpga/bus bench, uart_poll_overflow) */
#define FPGA_BUS_LEVEL_WAVE_SH   15u     /* the level capture: one sample per 2^15 clocks, 1024 samples = 268 ms, the
                                            longest window the core has (the most bus activity in it) */
#define FPGA_BUS_LEVEL_FILL_MS  300u     /* ... the ring full of new samples (268 ms) and some */
#define FPGA_BUS_LEVEL_HOLD_MS    2u     /* op 14 to the capture held: the next sample (262 us) */
#define FPGA_BUS_REQ_TIMEOUT_MS 2000u    /* a request the acquisition task did not take in this time: refused */
#define FPGA_BUS_READER_WAIT_MS 500u    /* leaving Bus waits this long for the ring's reader to step out: one stream
                                            frame (4 KB, ~64 packets at one a tick, an abandoned one within 50 ms) */
#define FPGA_BUS_CYCLES_PER_MS  (FPGA_BUS_CLK_HZ / 1000u)   /* the bus core's clock, per MCU tick */
#define FPGA_BUS_WAVE_REST_MS   200u    /* run: the trigger rests this long after a waveform (five a second: a trace
                                            that can be read, and 2 KB of SPI each instead of one per frame) */
#define FPGA_BUS_PROBE_MS       250u    /* a CAN probe's trial, each way round: two frames of an ID sent every 100 ms
                                            (a slow body bus) come within it; it ends sooner on a busier bus */
#define FPGA_BUS_WAVE_STALE_MS 1000u    /* run: no new waveform this long: the page says it is waiting (five rests) */
#define FPGA_BUS_WAVE_AUTO_MS  1000u    /* run: nothing has triggered this long since entry: one waveform forced, so the
                                            line shows (then only real triggers) */
#define FPGA_BUS_ST_WAVE_STATE_MASK 0x03u   /* E0 state byte bits 1:0: the waveform's state, FPGA_BUS_WS_* (bus_cmd.sv) */
#define FPGA_BUS_SEAM_HI_MASK       0x03u   /* op 13 byte 1 bits 1:0: the seam's bits 9:8 (bus_cmd.sv) */
#define FPGA_BUS_DEEP_CHUNK_WORDS 512u   /* the CAN core's deep capture: words read a turn (1 KB, ~1 ms of SPI); the FIFO
                                            poll between chunks keeps up (its 1024 words hold ~40 ms of a full bus) */
#define FPGA_BUS_DEEP_HOLD_MS    50u    /* ... every part held this long after the waveform held, or dropped: the log
                                            writes at most FPGA_CAN_RST_LOG_POST * 4 entries more, or stops after 131 us of
                                            quiet (can_pkg.sv) */
#define FPGA_BUS_DEEP_WIN_FIRST   0u    /* ... edge windows from the frame's first edge (its SOF) */
#define FPGA_BUS_CAT_READ_TRIES   8u     /* copies of a catalog part tried before giving up: a copy is one entry or
                                            the head, and a write (one record) comes at most every ~50 us of a full
                                            500 kbit/s bus, so a copy that has to be retried is rare */

typedef struct {
    uint32_t polls, words, records;
    uint32_t max_words;          /* the most words one poll took */
    uint32_t max_poll_us;        /* the longest poll (the read of max_words or more) */
    uint32_t lost;               /* records the core dropped (REC_LOST) */
    uint32_t ring_overflow;      /* records the ring had no room for */
    uint32_t no_ring;            /* records that came with no ring attached */
    uint32_t bad_words, desyncs; /* words no record could start with; resynchronisations (decoders off, FIFO dropped) */
    uint32_t bad_counts;         /* a FIFO count above the core's depth */
    uint16_t depth;              /* the core's FIFO, words */
    uint8_t  tag;
    uint8_t  family, caps2;      /* a family core's (bus_ident_t): FPGA_CAN_ID_FAM_BUS and 0 for the bus core */
    bool     running;            /* a decoder configured and on */
} fpga_bus_stats_t;

/* Load a core of family fam from the sources pick allows, in fcore_sources' order (AUTO: the store's newest valid
 * core, then the built-in one), each accepted only when its own identity (E2) names that family; one that does not
 * load or identify gives way to the next. False (and the capture core back, if the FPGA was touched) with *why. A
 * ring attached to the core it replaces is dropped with it (fpga_bus_attach again). */
bool fpga_bus_load(fcore_family_t fam, fcore_pick_t pick, const char **why);
/* fpga_bus_load(fam, AUTO) unless a core of that family is in already. */
bool fpga_bus_enter(fcore_family_t fam, const char **why);
/* Which core is in, in words: "built-in 'NAME'", "stored, entry N 'NAME'", or how it came otherwise. */
#define FPGA_BUS_SOURCE_LEN 56u   /* "stored, entry 7 '" + a store name (FCORE_NAME_LEN) + "'" and the NUL */
const char *fpga_bus_core_source(void);
/* The loaded bus-kind core's family (its E2: FPGA_CAN_ID_FAM_*), FPGA_BUS_FAMILY_NONE with none in. */
#define FPGA_BUS_FAMILY_NONE 0xFFu
uint8_t fpga_bus_loaded_family(void);
/* Load the compiled-in capture core again. */
bool fpga_bus_exit(const char **why);
bool fpga_bus_active(void);

/* Configure and start a decoder; thresholds per converter (codes: level 1 at >= hi, 0 below lo). */
bool fpga_bus_configure(const bus_cfg_t *cfg, const uint8_t th_lo[2], const uint8_t th_hi[2], const char **why);
/* Measure converter ch's two levels (a capture of FPGA_BUS_LEVEL_WAVE_SH) and their thresholds; the decoder that
 * was running runs again after it. *out is always written: with no measurement (refused, not taken) ok false and no
 * off-scale samples; a measurement with no second level keeps its off-scale count. */
bool fpga_bus_level(uint8_t ch, bus_level_t *out, const char **why);
/* Which way round converter ch's CAN wire decodes: CAN at rate on it with thresholds lo..hi, as it is and inverted,
 * each until BUS_WIRE_MIN_FRAMES frames with a right CRC (clean[]: the CRC that covers ID and data came and was
 * right, whatever came after it) or FPGA_BUS_PROBE_MS; [0] as it is, [1] inverted; total[]: every CAN frame. The trials' records
 * reach nobody (ring, catalog, waveforms); the decoder that was running runs again after. */
typedef struct { uint32_t clean[2], total[2]; } fpga_bus_probe_t;
bool fpga_bus_can_probe(uint8_t ch, uint32_t rate, uint8_t lo, uint8_t hi, fpga_bus_probe_t *out, const char **why);
/* Decoders off (the core stays). */
bool fpga_bus_stop(const char **why);

/* The ring into pool (the Bus posture holds it) / out of it, through the acquisition task, so no record is half
 * written into memory that is changing hands. A ring belongs to the core load it was attached for: another load
 * (`fpga reload`, a new entry) drops it. The bus core must be loaded to attach. Detach lets a request in flight
 * finish first; false only when the acquisition task does not answer (then the pool must stay the bus's). */
bool fpga_bus_attach(bus_pool_t *pool, const char **why);
bool fpga_bus_detach(const char **why);
bool fpga_bus_attached(void);

/* The ring's reader (one task: the shell task's stream or `bus read`). The ring fills only while a reader wants it;
 * starting to want it (off -> on) empties it, so what follows starts at that moment. Records come in arrival order with the
 * firmware's own in place (bus_rec.h): BUS_REC_GAP where the ring had no room or the decoder restarted, BUS_REC_MARK
 * for an event mark; the core's REC_LOST where the core dropped some. */
void fpga_bus_ring_want(bool on);
bool fpga_bus_ring_wanted(void);

/* Inside the ring: the records available stay put until leave gives back the first taken of them, so a reader can
 * size a frame, send it, and give them back only if it went out. A reader inside holds off leaving Bus (up to
 * FPGA_BUS_READER_WAIT_MS; then the pool stays the bus's). */
typedef struct {
    uint32_t load;               /* the core load: a new one is a new time base */
    uint16_t epoch;              /* the ring's emptying: a new one starts first at 0 */
    uint32_t first;              /* the first available record's number in this epoch */
    uint32_t avail;
} fpga_bus_batch_t;
bool fpga_bus_reader_enter(fpga_bus_batch_t *b);                       /* false: no ring to read */
const bus_rec_t *fpga_bus_reader_at(const fpga_bus_batch_t *b, uint32_t i);   /* i < avail */
void fpga_bus_reader_leave(uint32_t taken);
/* Take up to max records (enter, copy, leave); the count. */
uint32_t fpga_bus_take(bus_rec_t *out, uint32_t max);

/* An event mark (BUS_REC_MARK) into the ring behind every record the core has at this moment, numbered from 1 per
 * boot; its time is estimated (BUS_MARK_F_EST). Any task but the acquisition task. */
bool fpga_bus_mark(uint8_t source, uint16_t *num, const char **why);
uint16_t fpga_bus_marks(void);
/* The newest record decoded (ring or not), without taking it; *seq counts the records given out so far. False:
 * none yet. Any task. */
bool fpga_bus_last(bus_rec_t *out, uint32_t *seq);
void fpga_bus_stats(fpga_bus_stats_t *out);

/* The CAN match registers (bus_cfg_match_regs) into the bus core, the decoder running on: nothing is dropped. Kept
 * and written again by every configure (a new core load starts from registers that match every frame). A core
 * without FPGA_BUS_CAP_CAN_MATCH is not written. */
bool fpga_bus_match(const bus_match_t *m, const char **why);

/* The CAN catalog (dsp/can_catalog.h): fed by the acquisition task from every record while the ring is attached
 * (it is in the pool next to the ring, attached, emptied and dropped with it), whatever the screen shows. Copies
 * out of it, any task; false with no catalog attached (or no quiet moment in FPGA_BUS_CAT_READ_TRIES tries). */
bool fpga_bus_catalog_head(can_cat_head_t *out);
bool fpga_bus_catalog_entry(uint32_t i, can_cat_entry_t *out);
bool fpga_bus_catalog_step(bool on, uint32_t key, int dir, can_step_t *out);
int  fpga_bus_catalog_find(uint32_t key);             /* -1: not there, or no catalog */
uint32_t fpga_bus_catalog_seq(void);                  /* moves at every change */
bool fpga_bus_catalog_entry_of(uint32_t key, can_cat_entry_t *out);   /* the entry of a key; false: none */
/* The catalog as it is now into a baseline (can_base_learn over one consistent copy); false: no catalog. */
bool fpga_bus_catalog_learn(can_base_t *b);
/* The pool's baseline (bus_pool.h), attached with the catalog; NULL while Bus is not in (drivers/bus_data.h owns it). */
can_base_t *fpga_bus_base_mem(void);
bool fpga_bus_catalog_clear(const char **why);        /* empty it (through the acquisition task) */
/* The bus core's time now, in its 125 MHz cycles (bus_rec_t ts_ext's scale): the newest record's time moved on by the
 * ticks since it came, so it runs on while the bus is silent (an ID that stopped is seen to stop). Any task. False:
 * no record has come since the core loaded. */
bool fpga_bus_now(int64_t *ts);

/* The waveform (bus_wave.h): with a decoder running, the bus core keeps one of both converters at the configured
 * sample period (bus_cfg_t wave); its trigger is the match's (bus_match_t wave_trig). Run: a waveform at each
 * trigger, at most one per FPGA_BUS_WAVE_REST_MS; single: the next one, then held; stop: the last one stays. */
bool fpga_bus_capture(uint8_t mode, const char **why);     /* bus_capture_t */
typedef struct {
    uint32_t count;              /* waveforms since the ring was attached (moves at each new one) */
    bool     on;                 /* the core keeps a waveform now */
    uint8_t  mode;               /* bus_capture_t */
    bool     waiting;            /* armed: waiting for its trigger */
    bool     single_done;
    uint32_t trig_gen;           /* what triggers it now; a waveform with another (bus_wave_t trig_gen) is older */
    uint32_t age_ms;             /* since the newest waveform came */
    uint8_t  can_before, can_after;   /* the newest's CAN frames around its trigger's (LEFT / RIGHT) */
} fpga_bus_wave_info_t;
void fpga_bus_wave_info(fpga_bus_wave_info_t *out);
/* The newest waveform, held for the reader until it lets go (no copy: it is in the pool, and it is not written while
 * held), and the reader's working space next to it (*work, may be NULL); NULL: none yet, or Bus is leaving. One
 * reader per number, each in one task. */
#define FPGA_BUS_WAVE_READER_DISPLAY  0u
#define FPGA_BUS_WAVE_READER_SHELL    1u
const bus_wave_t *fpga_bus_wave_hold(unsigned reader, bus_view_t **work);
void fpga_bus_wave_release(unsigned reader);

/* The acquisition task's turn while the bus core is in (fpga_acq.c): requests, one poll, FPGA_BUS_POLL_MS. */
void fpga_bus_service(void);

#endif
