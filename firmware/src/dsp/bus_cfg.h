/* A bus decoder's configuration -> the register writes of OpenScope's bus analyser core (fpga/bus), in the order
 * the core's switching contract asks (fpga/bus/rtl/bus_pkg.sv, REG_EN): REG_EN = 0, the bus's registers, REG_EN.
 * Thresholds are not here (they come from the signal: bus_level.h). Pure, host tested against the bus core's bench
 * (tests/test_bus_cfg.c: the registers its cases write for the same settings). */
#ifndef BUS_CFG_H
#define BUS_CFG_H

#include <stdbool.h>
#include <stdint.h>
#include "fpga_bus_regs.h"
#include "fpga_can_regs.h"

typedef enum {
    BUS_PROTO_UART = 1,   /* one UART on converter ch */
    BUS_PROTO_UART2,      /* two UARTs: A at rate, B at rate_b */
    BUS_PROTO_KLINE,      /* UART A on converter ch, with the K-line wake-up detector */
    BUS_PROTO_SPI,        /* SCK on converter ch, data on the other */
    BUS_PROTO_I2C,        /* SCL on converter ch, SDA on the other */
    BUS_PROTO_CAN,        /* CAN on converter ch */
    BUS_PROTO_LIN,        /* LIN: one UART (8N1) on converter ch; its waveform triggered by the break */
} bus_proto_t;

typedef enum { BUS_PARITY_NONE = 0, BUS_PARITY_ODD, BUS_PARITY_EVEN } bus_parity_t;

typedef struct {
    bus_proto_t  proto;
    uint8_t      ch;          /* 0 = converter A, 1 = B */
    uint8_t      sen_sh;      /* the decoders' sample tick: 2^sen_sh core clocks */
    uint32_t     rate;        /* bit/s: UART, K-line, CAN */
    uint32_t     rate_b;      /* BUS_PROTO_UART2: UART B's */
    bus_parity_t parity;      /* UART */
    uint8_t      data_bits;   /* UART: 8 or 7 */
    bool         at_edge;     /* UART: start at the next falling edge, not after an idle frame */
    uint8_t      spi_mode;    /* SPI: bit 1 = CPOL, bit 0 = CPHA */
    bool         spi_lsb;     /* SPI: least significant bit first */
    uint32_t     spi_gap_ns;  /* SPI: SCK still this long ends a frame */
    uint8_t      glitch;      /* the front end's glitch filter on both inputs, clocks (BUS_GLITCH_CLKS) */
    bool         inv;         /* the bus's converter inverted after the threshold (CAN on CANH) */
    bool         wave;        /* keep a waveform of both converters (EN_WAVE), one sample per 2^wave_sh clocks, wave_pre
                                 of them before the trigger (REG_WAVE_PRE; a core without FPGA_BUS_CAP_WAVE_PRE_NWHOLE
                                 keeps its reset, 512); what triggers it (REG_WAVE_TRIG) is the driver's */
    uint8_t      wave_sh;
    uint16_t     wave_pre;
    bool         diff;        /* CAN: the decoder on CAN-H minus CAN-L (a core with FPGA_CAN_CAP2_DIFF; ch / inv are then
                                 not the decoder's), thresholds dth_lo..dth_hi on the difference code (can_deep.h) */
    bool         diff_h_b;    /* ... CAN-H on converter B */
    uint8_t      dth_lo, dth_hi;
} bus_cfg_t;

typedef struct { uint8_t reg, val; } bus_regw_t;

/* CAN bit timing: BUS_CAN_TQ_PER_BIT time quanta (1 + SEG1 + SEG2), sample point at (1 + SEG1) / BUS_CAN_TQ_PER_BIT */
#define BUS_CAN_TQ_PER_BIT  25u
#define BUS_CAN_SEG1_TQ     16u    /* sample point 68 % */
#define BUS_CAN_SEG2_TQ      8u
#define BUS_CAN_SJW_TQ       4u

#define BUS_CFG_REGS_MAX    17u
/* One converter sample alone is never a level: a new level must hold this many more clocks (REG_GLITCH), on every
 * bus. Seen on unit #2, 6 Dec 2026, one capture: one sample of CH1 read 107 between 91s in a dominant CAN-L bit, the
 * samples either side and CH2 unmoved (16 codes in 8 ns and back: faster than the analogue path, so taken to be the
 * converter or pick-up after it, not the line). The threshold was 107, no filter was set, so it was a level for one
 * clock, and that clock was the decoder's sample point: a wrong bit. Such frames came 1 in 5.6 and 1 in 10.2 million
 * on CAN-L alone. The shortest pulse a decoder still takes is two clocks (16 ns); the fastest line the bench decodes,
 * SPI at 10 MHz, holds a level for six. The cores' bench runs every case with it (fpga/bus/bench, GLITCH=1). */
#define BUS_GLITCH_CLKS      1u

/* The waveform's samples before the trigger, and its sample period: the shortest that puts BUS_WAVE_*_BITS before
 * the trigger. A CAN match fires at the frame's end (the end of EOF: can_rx.sv), so the samples before it hold the
 * frame: 160 bits is the longest frame there is (extended, 8 bytes, every stuff bit: 157), kept in 960 samples, the
 * 64 after it the next frame's start (16 bits at 4 a bit). UART: four 10-bit characters before the one that triggers,
 * the core's reset split. SPI / I2C: forty clock periods before the trigger (a frame's first words, a transaction's
 * first bytes), at the rate the clock is set to (bus.rate); with none, the core's reset period. */
#define BUS_WAVE_SH_MAX      15u    /* REG_WAVE_SH bits 3:0 */
#define BUS_WAVE_PRE_MAX    ((0xFFu) << FPGA_BUS_WAVE_PRE_STEP_SH)    /* REG_WAVE_PRE's 8 bits: 1020 */
#define BUS_WAVE_PRE_RESET  (FPGA_BUS_RST_WAVE_PRE << FPGA_BUS_WAVE_PRE_STEP_SH)   /* 512 */
#define BUS_WAVE_CAN_PRE    960u
#define BUS_WAVE_CAN_BITS   160u
#define BUS_WAVE_UART_BITS   40u
#define BUS_WAVE_CLOCK_BITS  40u
/* LIN: triggered by the break (a UART framing error: WTRIG_ERR), whose record comes 9.5 bits after the break's edge;
 * the samples before it hold the break (LIN_PRE_BITS), the rest the frame: ISO 17987-3's longest, 1.4 x the nominal
 * 34 + 10 x 9 bits of a frame with 8 data bytes (174 bits), less the break's bits before the trigger. */
#define BUS_WAVE_LIN_PRE    128u
#define BUS_WAVE_LIN_PRE_BITS   12u
#define BUS_WAVE_LIN_FRAME_BITS 174u
#define BUS_WAVE_LIN_POST_BITS  (BUS_WAVE_LIN_FRAME_BITS - BUS_WAVE_LIN_PRE_BITS)
uint16_t bus_cfg_wave_pre(bus_proto_t proto);
uint8_t bus_cfg_wave_sh(bus_proto_t proto, uint32_t rate, uint16_t pre);

/* The CAN match trigger (fpga/bus/rtl/can_match.sv): the frames that set F_CAN_MATCH. The ID word is {RTR, IDE, id}
 * (FPGA_BUS_CAN_MW_*), compared under mask; data byte i under its bit mask dm[i] (a masked byte the frame did not
 * carry fails); err: bits 3:0 = error kinds of which one must be present (none: any), bit CAN_M_ERR_CLEAN = no error. */
typedef struct {
    uint32_t word, mask;
    uint8_t  d[FPGA_BUS_CAN_DATA_MAX], dm[FPGA_BUS_CAN_DATA_MAX];
    uint8_t  err;
    uint8_t  wave_trig;      /* the waveform's trigger that goes with it (FPGA_BUS_WTRIG_* mask): written by the
                                driver, which rests and re-arms it (not one of bus_cfg_match_regs' writes) */
} bus_match_t;

#define BUS_MATCH_ERR_KINDS  ((1u << FPGA_BUS_CAN_M_ERR_KINDS) - 1u)
#define BUS_MATCH_ERR_CLEAN  (1u << FPGA_BUS_CAN_M_ERR_CLEAN)
#define BUS_MATCH_ERR_NEVER  (BUS_MATCH_ERR_CLEAN | BUS_MATCH_ERR_KINDS)   /* clean and an error: no frame */
#define BUS_MATCH_ID_BYTES   4u
#define BUS_MATCH_REGS       (2u * BUS_MATCH_ID_BYTES + 2u * FPGA_BUS_CAN_DATA_MAX + 1u)

/* The match's writes into out[] (BUS_MATCH_REGS): the staging registers, then REG_CAN_M_ERR, which commits them
 * (the bus core takes them at the next SOF, or at once while CAN is off: a frame never sees half a change). */
unsigned bus_cfg_match_regs(const bus_match_t *m, bus_regw_t *out);

/* The writes for c into out[] (BUS_CFG_REGS_MAX at most); the count, or 0 with *why set when the core cannot do it
 * (a rate the timer cannot hold, a CAN rate with no whole time quantum, ...). */
unsigned bus_cfg_regs(const bus_cfg_t *c, bus_regw_t *out, const char **why);

/* The differential front end's registers (a core with FPGA_CAN_CAP2_DIFF only: the driver asks): REG_DIFF_CFG, on or
 * off, and with it on the two thresholds. The count. */
#define BUS_CFG_DIFF_REGS_MAX  3u
#define BUS_CAN_DIFF_GLITCH_CLKS 1u   /* the two converters sample half a clock apart, so a common-mode step is a one-clock
                                         spike of the difference (can_pkg.sv): a new level must hold one clock more */
unsigned bus_cfg_diff_regs(const bus_cfg_t *c, bus_regw_t out[BUS_CFG_DIFF_REGS_MAX]);

/* round(num / den), halves to even (as the bench's Python does) */
uint64_t bus_cfg_div_round(uint64_t num, uint64_t den);

#endif
