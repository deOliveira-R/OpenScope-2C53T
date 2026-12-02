/*
 * OpenScope 2C53T - the Bus instrument's share of the shared pool (shared_mem.h, SHMEM_OWNER_BUS)
 *
 * While the Bus posture is in, the bus holds the pool (the scope's spectrum and persistence give it up and come
 * back when Bus is left: tasks/scope_apply.h). Today it holds the record ring the acquisition task fills from the
 * bus core's FIFO (fpga_bus.c), the CAN catalog (can_catalog.h) it feeds from the same records, and the waveforms
 * the bus core holds (bus_wave.h) with the newest records to place on them, and the CAN baseline the live bus is
 * compared with (can_baseline.h); the rest is room for what the Bus instrument adds. The pool is zeroed when it changes owner.
 */
#ifndef BUS_POOL_H
#define BUS_POOL_H

#include <stdint.h>
#include "bus_rec.h"
#include "can_catalog.h"
#include "bus_wave.h"
#include "can_bits.h"
#include "bus_units.h"
#include "can_baseline.h"

/* Records waiting for a consumer: about a quarter of a second of a 500 kbit/s CAN bus at full load (~4000 frames/s,
 * the shortest frame ~110 bits with stuffing), so a consumer that reads once per display frame (50 ms) or per
 * shell command never makes the ring the place records are lost. */
#define BUS_POOL_RING_RECORDS  1024u

/* Waveforms handed to readers without a copy (fpga_bus.c): the newest published, one held by each reader (the
 * display, the shell), and one being written. */
#define BUS_POOL_WAVE_READERS  2u
#define BUS_POOL_WAVES         (BUS_POOL_WAVE_READERS + 2u)

/* The display's working space while it holds a waveform: the levels it draws by, the unit it places, its band (the
 * shell's reader prints records and needs none). */
typedef struct {
    uint8_t     lv[BUS_WAVE_N];                   /* the decoder's converter as levels (bus_wave_levels) */
    can_bits_t  bits;
    can_place_t place;
    can_win_t   win;                              /* the edges view: the window it draws (can_deep.h) */
    uint8_t     lv2[BUS_WAVE_N];                  /* the other line's levels: SPI's data, I2C's SDA */
    bus_units_t units;                            /* the waveform's units (bus_wave_units) */
    bus_band_t  band;                             /* the chosen unit's fields on the band (bus_band.h) */
} bus_view_t;

typedef struct {
    bus_rec_t     ring[BUS_POOL_RING_RECORDS];    /* records for one consumer: `bus read` (the stream to the computer next) */
    can_catalog_t catalog;                        /* every CAN ID as it comes, fed as records arrive */
    bus_wave_t    wave[BUS_POOL_WAVES];           /* held waveforms (fpga_bus_wave_hold) */
    bus_rec_t     hist[BUS_WAVE_HIST];            /* the newest records, for the next waveform */
    bus_view_t    view;                           /* the display's working space (fpga_bus_wave_hold) */
    can_base_t    base;                           /* the CAN baseline learned or loaded since Bus entry (bus_data.h) */
} bus_pool_t;

#define SHMEM_NEED_BUS  ((uint32_t)sizeof(bus_pool_t))

#endif
