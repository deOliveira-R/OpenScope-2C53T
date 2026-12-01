/* The two levels of a bus line in a waveform capture of one converter, and the front end's thresholds between
 * them (the bus core's REG_TH_HI / REG_TH_LO: the level goes 1 at a code >= hi, 0 at a code < lo). A bus spends most of
 * its time at one level (idle, recessive): that is the most common code; the other level is the most common code at
 * least BUS_LEVEL_MIN_SWING away from it, and it must hold at least BUS_LEVEL_MIN_SAMPLES samples. Thresholds sit at
 * the middle, BUS_LEVEL_HYST_DIV of the swing apart (at least BUS_LEVEL_HYST_MIN codes). Pure, host tested
 * (tests/test_bus_level.c; the CAN levels measured on the unit, 2026-11-30: CANL 185/150, CANH 185/201). */
#ifndef BUS_LEVEL_H
#define BUS_LEVEL_H

#include <stdbool.h>
#include <stdint.h>

#define BUS_LEVEL_MIN_SWING    8u     /* codes: below this a "second level" is the converter's noise (+/- 2 codes idle) */
#define BUS_LEVEL_MIN_SAMPLES  4u     /* samples at the second level: one or two are an edge passing through */
#define BUS_LEVEL_HYST_DIV     8u     /* hysteresis = swing / this (each side of the middle: half of it) */
#define BUS_LEVEL_HYST_MIN     2u
#define BUS_LEVEL_RAIL_LO      0u     /* the converter's ends: a line beyond the range reads one of them (255 measured on */
#define BUS_LEVEL_RAIL_HI    255u     /* unit #2, CAN-H at 500 mV/div, 2026-12-01; 0 the 8-bit converter's other end) */

typedef struct {
    bool    ok;
    uint8_t idle, other;      /* the most common code, and the other level's */
    uint8_t th_lo, th_hi;
    uint16_t rail;            /* samples at BUS_LEVEL_RAIL_LO / _HI: the line goes past the range (off-scale) when
                                 at least BUS_LEVEL_MIN_SAMPLES; counted with or without a second level */
} bus_level_t;

/* the capture's line goes past the converter's range */
static inline bool bus_level_offscale(const bus_level_t *lv) { return lv->rail >= BUS_LEVEL_MIN_SAMPLES; }

bus_level_t bus_level_find(const uint8_t *codes, uint32_t n, uint32_t stride);

/* The same from a histogram of the codes (hist[code] = samples at it): for a caller that sees the samples go by
 * (fpga_bus.c reads them from the SPI frame and keeps no copy). */
bus_level_t bus_level_from_hist(const uint16_t hist[256]);

/* Thresholds between two levels (either order): around their middle, BUS_LEVEL_HYST_DIV of the swing apart (at
 * least BUS_LEVEL_HYST_MIN codes). */
void bus_level_thresholds(uint8_t l1, uint8_t l2, uint8_t *th_lo, uint8_t *th_hi);

#endif
