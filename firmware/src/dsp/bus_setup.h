/*
 * OpenScope 2C53T - what the Bus instrument is set to, and the decoder that follows from it
 *
 * The user says what each probe is on (bus.ch1, bus.ch2: CAN-L, CAN-H, a UART line, the K-line, SPI's clock or data,
 * I2C's clock or data); the family, the converter the decoder reads and its inversion follow from that, so they are
 * not settings of their own: one Bus instrument, with the decoder chosen by the probes. Next to it the bit rate, the UART frame, the SPI mode
 * and the two thresholds per converter (codes; from `bus level` or by hand), and run.
 *
 * bus_setup is the owner of these values: the bus.* properties read and write it (model/props_bus.c), the posture
 * applies it (model_hw_fw.c op_bus_apply). A property is checked on its own range when it is set; whether the
 * whole set makes a decoder is asked here, at apply, so a load in table order never refuses a value because the
 * next one has not landed yet. Pure, host tested (tests/test_bus_setup.c).
 */
#ifndef BUS_SETUP_H
#define BUS_SETUP_H

#include <stdbool.h>
#include <stdint.h>
#include "bus_cfg.h"

/* What a probe is on. CH1 feeds converter A, CH2 converter B. */
typedef enum {
    BUS_LINE_OFF = 0,
    BUS_LINE_CANL,        /* CAN, low wire: dominant reads low */
    BUS_LINE_CANH,        /* CAN, high wire: dominant reads high (the decoder inverts it) */
    BUS_LINE_UART,        /* a UART line (TX or RX); a second one on the other probe: two UARTs at the rate */
    BUS_LINE_KLINE,       /* the K-line (ISO 9141 / 14230): a UART with the wake-up detector */
    BUS_LINE_SCK,         /* SPI clock */
    BUS_LINE_SDATA,       /* SPI data (MOSI or MISO) */
    BUS_LINE_SCL,         /* I2C clock */
    BUS_LINE_SDA,         /* I2C data */
    BUS_LINE_CAN,         /* a CAN wire, which one the scope finds (bus_auto: decoded both ways round); appended last:
                             bus.chN are kept with the session by value */
    BUS_LINE_LIN,         /* a LIN bus (ISO 17987): a UART (8N1) whose frames begin with a break; appended (as can) */
    BUS_LINE_COUNT
} bus_line_t;

#define BUS_PROBES            2u
#define BUS_RATE_MIN        100u        /* bit/s: below every bus the decoders know (K-line 10400, UART 300) */
#define BUS_RATE_MAX    3000000u        /* the fastest UART the bus core's bench runs (3 Mbaud) */
#define BUS_RATE_DEFAULT 500000u        /* CAN on the car's powertrain bus */
#define BUS_BITS_MIN          7u        /* UART data bits */
#define BUS_BITS_MAX          8u
#define BUS_SPI_MODES         4u        /* bit 1 = CPOL, bit 0 = CPHA */
#define BUS_SPI_GAP_NS     5000u        /* SPI: SCK still this long ends a frame (the bus core bench's default) */
#define BUS_I2C_GLITCH_CLKS   0u        /* I2C: no glitch filter beyond the front end's (the bench's default) */

/* What the CAN match trigger asks of a frame's errors (bus.merr). */
typedef enum {
    BUS_MERR_ANY = 0,     /* with or without errors */
    BUS_MERR_CLEAN,       /* none */
    BUS_MERR_ERROR,       /* any error kind */
    BUS_MERR_STUFF,       /* the kinds, one each (F_CAN_STUFF .. F_CAN_ACK) */
    BUS_MERR_CRC,
    BUS_MERR_FORM,
    BUS_MERR_ACK,
    BUS_MERR_COUNT
} bus_merr_t;

/* What the waveform does (bus.capture): keep taking frames, take the next one and hold it, or hold what it has. */
typedef enum {
    BUS_CAPTURE_RUN = 0,
    BUS_CAPTURE_SINGLE,
    BUS_CAPTURE_STOP,
    BUS_CAPTURE_COUNT
} bus_capture_t;

/* Which CAN wire a probe is on: what the user said (canl / canh), or what the scope found for a "can" probe and,
 * to check the user, for the others (bus_setup_t found). */
typedef enum {
    BUS_WIRE_UNKNOWN = 0,
    BUS_WIRE_CANL,        /* dominant pulls it low: decoded as it is */
    BUS_WIRE_CANH,        /* dominant pulls it high: decoded inverted */
} bus_wire_t;

/* What the Bus page shows (bus.view): the frozen trace with its frame, the catalog of IDs, one frame's edges, or the
 * IDs' signal values. Appended at the end: bus.view is kept with the session by value. */
typedef enum {
    BUS_VIEW_TRACE = 0,
    BUS_VIEW_IDS,
    BUS_VIEW_EDGES,                     /* the CAN core's edge windows of the trigger's frame, one at a time */
    BUS_VIEW_SIGNALS,                   /* the IDs' signals, decoded by the database (dsp/can_dbc.h) */
    BUS_VIEW_COUNT
} bus_view_kind_t;

/* The CAN baseline (bus.base): off; learning what the bus does by itself; comparing the live bus with what was learned
 * (drivers/bus_data.h, dsp/can_baseline.h). Not kept with the session: it is a step of the user's work on the bus
 * in front of them, and Bus entry starts with no baseline in memory. */
typedef enum {
    BUS_BASE_OFF = 0,
    BUS_BASE_LEARN,
    BUS_BASE_COMPARE,
    BUS_BASE_COUNT
} bus_base_mode_t;

/* A probe's front end: its range and position (Bus holds one per probe: bus_setup_front below). */
typedef struct {
    uint8_t range;            /* the volts/div index (scope_state vdiv_idx's scale); BUS_FE_RANGE_NONE: none */
    int8_t  pos;              /* the position (chN.pos's scale) */
} bus_front_t;
#define BUS_FE_RANGE_NONE  0xFFu

typedef struct {
    uint8_t  line[BUS_PROBES];          /* bus_line_t, per probe */
    uint32_t rate;                      /* bit/s: CAN, UART, K-line */
    uint8_t  parity;                    /* bus_parity_t: UART */
    uint8_t  bits;                      /* UART data bits */
    uint8_t  spi_mode;
    bool     spi_lsb;
    uint8_t  th_lo[BUS_PROBES];         /* converter codes: a line reads 1 at >= hi, 0 below lo */
    uint8_t  th_hi[BUS_PROBES];
    bool     run;                       /* decode while the Bus posture is in */
    bool     match;                     /* the CAN match trigger on (off: it takes no frame) */
    uint8_t  merr;                      /* ... what it asks of the errors (bus_merr_t) */
    uint32_t mid;                       /* ... the ID it takes: {IDE, id} (can_catalog.h CAN_KEY_*), data and remote */
    uint32_t mmask;                     /* ... the bits of mid compared (CAN_KEY_MAX: all, IDE included) */
    uint16_t md[FPGA_BUS_CAN_DATA_MAX]; /* ... data byte i: value in bits 7:0, the bits compared in 15:8 (0: any) */
    uint8_t  capture;                   /* the waveform: bus_capture_t */
    uint8_t  view;                      /* the page: bus_view_kind_t */
    uint8_t  base;                      /* the baseline: bus_base_mode_t */
    uint8_t  found[BUS_PROBES];         /* the CAN wire each probe was found on (bus_wire_t): state the scope measured,
                                           not a setting (no property writes it; bus_auto does) */
    uint8_t  unmeasured;                /* bit ch: probe ch's line changed since its levels and wire were measured
                                           (state: the line's setter sets it, bus_auto clears it) */
    uint8_t  level_idle[BUS_PROBES];    /* each probe's two levels as last measured (bus_level_t idle / other: the */
    uint8_t  level_other[BUS_PROBES];   /* most common code and the other), state: bus_auto writes them */
    uint8_t  levels_known;              /* bit ch: level_idle / level_other of probe ch hold a measurement */
    bool     same_scale;                /* state: both probes on the same range and probe factor, so their codes
                                           subtract (the differential front end); bus_auto writes it with the fronts */
    uint8_t  offscale;                  /* bit ch: probe ch's line went past the converter's range when last measured
                                           (bus_level_offscale; state: bus_auto writes it, a line change clears it) */
    bus_front_t meas_front[BUS_PROBES]; /* the front end probe ch's thresholds (and levels) were taken on, by a
                                           measurement or by hand; another one held makes them stale (bus_setup_taken) */
    bus_front_t front[BUS_PROBES];      /* the front end Bus holds for probe ch, BUS_FE_RANGE_NONE while it holds none
                                           (state: ui/bus_auto.c bus_front_apply / bus_front_release) */
} bus_setup_t;

/* The live values (the bus.* properties' owner). Written by the executor (the input task) only. */
extern bus_setup_t bus_setup;

/* The built-in defaults (model_table.h holds the same numbers: tests/test_bus_setup.c). */
void bus_setup_defaults(bus_setup_t *s);

/* The decoder s asks for, checked down to the bus core's registers (bus_cfg_regs). False with *why when it makes
 * none: no probe on a bus, two families at once, half of SPI or I2C, a threshold pair the wrong way round, or
 * bus_cfg_regs' own reason (a rate the core cannot hold, ...). */
bool bus_setup_cfg(const bus_setup_t *s, bus_cfg_t *c, const char **why);

/* The probes are on CAN only (CAN-L and / or CAN-H, nothing else): the Bus page's CAN views and softkeys. Cheap
 * enough for every display frame (bus_setup_cfg also checks the registers). */
static inline __attribute__((always_inline)) bool bus_setup_line_can(uint8_t l) { return l == BUS_LINE_CANL || l == BUS_LINE_CANH || l == BUS_LINE_CAN; }
/* always inline (both): on the softkey bar's per-frame path (bus_screen_bar), whose code must stay in the zero-wait
 * flash (ld/zero_wait_groups.ld); an out-of-line copy would be placed past it */
static inline __attribute__((always_inline)) bool bus_setup_is_can(const bus_setup_t *s)
{
    return (bus_setup_line_can(s->line[0]) || bus_setup_line_can(s->line[1])) &&
           (s->line[0] == BUS_LINE_OFF || bus_setup_line_can(s->line[0])) &&
           (s->line[1] == BUS_LINE_OFF || bus_setup_line_can(s->line[1]));
}

/* The views a bus has: CAN all of them (trace, IDs, edges, signals); another bus its trace and its list (the status
 * page: ids). The view shown: bus.view when the bus has it, else the trace (bus.view stays for when CAN is back). */
bool bus_view_valid(bool can, uint8_t v);
uint8_t bus_setup_view_shown(const bus_setup_t *s);

/* The wire of probe ch: what the user said for canl / canh, what was found for "can"; UNKNOWN for anything else. */
bus_wire_t bus_setup_wire(const bus_setup_t *s, unsigned ch);
/* The user said canl / canh and the scope found the other wire: the probes are swapped (or the setting is). */
bool bus_setup_wire_conflict(const bus_setup_t *s, unsigned ch);
/* What decoding a probe both ways round says (frames whose CRC came and was right, as it is / inverted): CAN-L when
 * only as it is decodes, CAN-H when only inverted does; nothing, or both: UNKNOWN. A right CRC, not a clean frame: a
 * CAN-H wire whose recessive level steps up after the ACK (another node's transceiver) reads a form error in EOF, its
 * CRC already checked (unit #2, 2026-11-30). */
#define BUS_WIRE_MIN_FRAMES 2u      /* clean frames that make a polarity: one could be chance, two with right CRCs are not */
bus_wire_t bus_wire_from_decode(uint32_t clean_as_is, uint32_t clean_inverted);

/* The CAN match the set asks for: the ID word under mmask (by default the full ID and IDE: a standard 0x123 is not
 * the extended 0x00000123), RTR not compared, each data byte under its mask (a masked byte the frame did not carry
 * fails); match off is a match no frame meets. */
#define BUS_MD_VALUE_MASK  0xFFu
#define BUS_MD_MASK_SHIFT  8u
void bus_setup_match(const bus_setup_t *s, bus_match_t *m);

/* ── The front end Bus holds: a range and a position per probe ──────────────────────────────────────────────────────
 * Bus sets its probes' ranges itself, from what each probe is on, not from the scope's V/div (the scope's stay as they
 * were, put back on leaving: scope_frontend.h). Each kind of line has a window of volts it can take; the window goes
 * into the converter's codes on the finest range that holds it with BUS_FE_MARGIN_CODES free at each end, centred by
 * the position (0 V sits at BUS_FE_ZERO_CODE + position). Both CAN wires have one window, so one range: their codes
 * subtract (the differential front end). A line beyond its window reads the converter's ends: off-scale (bus_level.h). */
#define BUS_FE_CAN_MIN_MV     (-2000)  /* CAN: ISO 11898-2's common-mode range, -2..+7 V, which receivers must work in */
#define BUS_FE_CAN_MAX_MV       7000
#define BUS_FE_LOGIC_MIN_MV    (-500)  /* UART, SPI, I2C (and a probe on no line): logic up to 5 V, 0.5 V past either */
#define BUS_FE_LOGIC_MAX_MV     5500   /* rail (a CMOS input's absolute maximum) */
#define BUS_FE_KLINE_MIN_MV   (-1000)  /* K-line: pulled up to the battery, up to 16 V on a 12 V vehicle (ISO 14230-1), */
#define BUS_FE_KLINE_MAX_MV    16000   /* down to 1 V below ground */
#define BUS_FE_RANGE_MIN        4u     /* the finest range the converter can span: 0..3 rail (ui/scope_cal.c tiers) */
#define BUS_FE_ZERO_CODE        128    /* raw code of 0 V at position 0 (stock's zero reference: drivers/scope_vpos.h) */
#define BUS_FE_POS_MAX          100    /* the position's reach, either way (calpage_clamp_pos) */
#define BUS_FE_CODES_PER_POS    1      /* one position step moves the line one code (unit #2, 1 V/div, 2026-12-01: CAN at
                                          position 0 reads 185, at -38 reads 146) */
#define BUS_FE_MARGIN_CODES     8      /* kept free at each end: a window edge never reads as off-scale */
#define BUS_FE_CODE_MAX         255


/* The window of volts (at the probe's tip) a line of that kind can take (bus_line_t). */
void bus_setup_window(uint8_t line, int32_t *min_mv, int32_t *max_mv);

/* The front end for a line: probe_x the probe's factor (1, 10), nominal_mv the mV per code at the BNC per range
 * (ui/scope_cal.c scope_cal_nominal_table: the same for both channels, so two probes on one window get one range),
 * ranges its length. No range holds the window: the coarsest, its position clamped. */
bus_front_t bus_setup_front(uint8_t line, uint32_t probe_x, const float *nominal_mv, unsigned ranges);

/* Probe ch's thresholds (or levels) were just written, by a measurement or by hand: taken on the front end Bus holds
 * (s->front), so no longer stale. While Bus holds none, nothing: codes on an unknown front end stay stale. */
void bus_setup_taken(bus_setup_t *s, uint8_t ch);
/* The probes (bits) whose thresholds and levels were not taken on the front end Bus holds. */
uint8_t bus_setup_stale(const bus_setup_t *s);
/* ... of those, the ones on a line: a measurement is owed. A measurement that found no traffic leaves its probe
 * here (a bus that was silent when Bus was entered: the ignition off), so it is tried again until one succeeds. */
uint8_t bus_setup_owed(const bus_setup_t *s);

#endif
