/*
 * OpenScope 2C53T - the released bus cores built into the image
 *
 * The owner's rule (NEXT 224): released cores are compiled in, so Bus works on any unit with no upload; the flash
 * core store (util/fpga_cores.h) is for development. Here: the bus core (fpga/bus, every decoder) and the CAN core
 * (FAMILY=can), their bytes generated from fpga/bus/build/top.fs and can.fs by scripts/fs2header.py into fpga_bitstream_bus.h and
 * fpga_bitstream_can.h and defined once, in fpga_builtin_cores.c. The capture core is the boot design
 * (fpga_bitstream_core.h), not listed here. Which source a load tries first: fcore_sources (util/fpga_cores.h).
 */
#ifndef FPGA_BUILTIN_CORES_H
#define FPGA_BUILTIN_CORES_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint8_t        family;   /* fcore_family_t */
    const char    *name;     /* the build, as the store would name it */
    const uint8_t *data;
    uint32_t       len;
} fpga_builtin_core_t;

/* The compiled-in core of that family, or NULL (none built in). */
const fpga_builtin_core_t *fpga_builtin_core(uint8_t family);

/* fpga_payload_fn (fpga_boot.h) over a built-in core: ctx is its fpga_builtin_core_t. */
bool fpga_builtin_payload(void *ctx, uint32_t off, uint8_t *buf, uint32_t n);

#endif
