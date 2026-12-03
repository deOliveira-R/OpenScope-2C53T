/*
 * OpenScope 2C53T - the FPGA cores built into the image
 *
 * The owner's rule (NEXT 224): released cores are compiled in, so Bus works on any unit with no upload; the flash
 * core store (util/fpga_cores.h) is for development. Here: the capture core (fpga/core, the boot design), the bus
 * core (fpga/bus, every decoder) and the CAN core (FAMILY=can), generated from fpga/core/build/top.fs and
 * fpga/bus/build/top.fs and can.fs by scripts/fs2header.py into fpga_bitstream_core.h, fpga_bitstream_bus.h and
 * fpga_bitstream_can.h, and defined once, in fpga_builtin_cores.c. Which source a load tries first: fcore_sources
 * (util/fpga_cores.h).
 *
 * Each stream is stored packed (raw DEFLATE, a 512-byte window: 16 to 43 KB instead of 74,678 B) and unpacked
 * while it is sent (util/inflate.h), in one pass from its first byte. The decoder's state (about 1.4 KB) is the
 * source's, allocated for one upload only: fpga_builtin_open / fpga_builtin_close (fpga_boot.h). This file is
 * pure C (host-tested by tests/test_fpga_bitstream.c).
 */
#ifndef FPGA_BUILTIN_CORES_H
#define FPGA_BUILTIN_CORES_H

#include <stdbool.h>
#include <stdint.h>
#include "../util/inflate.h"

typedef struct {
    uint8_t        family;   /* fcore_family_t */
    const char    *name;     /* the build, as the store would name it */
    const uint8_t *packed;   /* raw DEFLATE (RFC 1951) */
    uint32_t       packed_len;
    uint32_t       size;     /* the stream the FPGA receives, unpacked */
    uint32_t       crc32;    /* CRC-32 of the unpacked stream (checked by the host tests) */
} fpga_builtin_core_t;

/* The built-in core of that family, or NULL (none built in). */
const fpga_builtin_core_t *fpga_builtin_core(uint8_t family);

/* A built-in core being read: the core, how far, and the decoder. */
typedef struct {
    const fpga_builtin_core_t *core;
    uint32_t                   pos;   /* bytes given so far */
    inflate_state_t            inf;
} fpga_builtin_src_t;

/* Ready src to read core from its start. */
void fpga_builtin_src_init(fpga_builtin_src_t *src, const fpga_builtin_core_t *core);

/* fpga_payload_fn (fpga_boot.h) over a built-in core: ctx is its fpga_builtin_src_t. One pass: off 0 starts over,
 * any other off must be where the last call ended (false otherwise: the decoder cannot seek), and false when the
 * stream does not unpack to its size. */
bool fpga_builtin_payload(void *ctx, uint32_t off, uint8_t *buf, uint32_t n);

#endif
