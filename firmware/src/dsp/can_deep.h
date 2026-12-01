/*
 * OpenScope 2C53T - the CAN core's deep capture, read back (fpga/bus/rtl/can_pkg.sv: level log, edge windows)
 *
 * The CAN core keeps, next to its plain waveform and taken by the same trigger, a level log (each change of either
 * line, timed to the 125 MHz clock) and edge windows (both converters at every clock around chosen edges of one
 * frame). The driver (fpga_bus.c) reads their memories as they are (ops 15 and 16) with the deep status (E3); this
 * module turns those words into times and samples. Pure, host tested (tests/test_can_deep.c).
 *
 * Times are the core's timestamps (bus_rec_t ts, 32 bits of the 125 MHz clock); the caller extends them as it does
 * the records'.
 */
#ifndef CAN_DEEP_H
#define CAN_DEEP_H

#include <stdbool.h>
#include <stdint.h>
#include "../drivers/fpga_can_regs.h"

#define CAN_DEEP_MEM_WORDS   (1u << FPGA_CAN_MEM_AW)            /* the log's entries, the windows' words */
#define CAN_DEEP_WIN_WORDS   (1u << FPGA_CAN_WIN_SW)            /* one window slot: samples, then info words */
#define CAN_DEEP_DT_MASK     ((1u << FPGA_CAN_LOG_DT_W) - 1u)
#define CAN_DEEP_SEAM_MASK   ((1u << FPGA_CAN_WIN_SW) - 1u)

/* The deep status (op E3), parsed. */
typedef struct {
    bool     wave_held, wave_forced, win_held, log_wrapped;
    uint8_t  log_state;          /* FPGA_CAN_LS_* */
    uint16_t log_wp;             /* the log's next entry */
    uint32_t log_t;              /* the newest entry's timestamp */
    uint8_t  win_slot;           /* the next slot */
    bool     win_full;
} can_deep_status_t;

/* reply: FPGA_CAN_ST3_LEN bytes of op E3 (byte 0 the opcode's echo). */
can_deep_status_t can_deep_status_parse(const uint8_t *reply);
/* Every part of the capture has held (the log held, or off; the windows held, or off; the waveform held). */
bool can_deep_all_held(const can_deep_status_t *s, bool log_on, bool win_on);

/* The log: entries in time order. */
typedef struct {
    uint16_t first;              /* memory address of the oldest entry */
    uint16_t n;                  /* entries, oldest first from first (wrapping at CAN_DEEP_MEM_WORDS) */
} can_log_span_t;
can_log_span_t can_deep_log_span(const can_deep_status_t *s);

typedef struct {
    uint32_t t;                  /* the entry's timestamp (the level from here on) */
    bool     a, b;               /* line A's, line B's level after the change */
} can_log_entry_t;

/* words: the n entries of span in time order (words[0] the oldest). out[i] gets entry i; the newest's time is
 * s->log_t, each before it its successor's minus the successor's DT. */
void can_deep_log_entries(const uint16_t *words, uint16_t n, uint32_t newest_t, can_log_entry_t *out);

/* One edge window. */
typedef struct {
    uint8_t  slot;
    uint8_t  edge;               /* the edge's number in its frame (0: the SOF edge) */
    uint32_t t_edge;             /* the timestamp of the clock the edge was seen */
    uint8_t  code[2][FPGA_CAN_WIN_LD];   /* converter A, B; oldest first */
} can_win_t;

/* The held frame's windows in slot order (oldest first), from the slot count and FULL: how many (<= WIN_SLOTS) and
 * the slot of the i-th. */
uint8_t can_deep_win_count(const can_deep_status_t *s, bool wrap);
uint8_t can_deep_win_slot(const can_deep_status_t *s, bool wrap, uint8_t i);

/* words: one slot's CAN_DEEP_WIN_WORDS words as read (memory order). */
void can_deep_win_parse(const uint16_t *words, uint8_t slot, can_win_t *out);
/* Sample k's (0 = oldest) timestamp: the clock it was stored at, WIN_LD - 1 - post - k before the edge's; its codes
 * are the converters' from FPGA_CAN_WIN_CODE_LAG_CLKS before that. */
uint32_t can_deep_win_sample_t(const can_win_t *w, uint8_t post, uint8_t k);

/* The differential front end. DCODE = DIFF_MID + (A - B) / 2 (rounded down); dominant = the far side from DIFF_MID
 * (CAN-H on A: high; on B: low). From each converter's two levels (recessive, dominant codes) the two difference
 * codes, and thresholds between them as the single-ended front end has (lo..hi around the middle, a band of hyst
 * codes): false when the two difference levels are too close to tell apart. */
uint8_t can_deep_dcode(uint8_t a, uint8_t b);
typedef struct {
    uint8_t rec_a, dom_a, rec_b, dom_b;   /* each converter's recessive and dominant level (codes) */
    bool    h_on_b;              /* CAN-H on converter B */
} can_diff_levels_t;
bool can_deep_diff_thresholds(const can_diff_levels_t *lv, uint8_t *dth_lo, uint8_t *dth_hi);

#endif
