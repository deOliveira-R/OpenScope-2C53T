/*
 * OpenScope 2C53T - the FPGA cores built into the image: see fpga_builtin_cores.h.
 */
#include "fpga_builtin_cores.h"
#include <stddef.h>
#include "../util/fpga_cores.h"

#define FPGA_BITSTREAM_CORE_H_DEFINE
#include "fpga_bitstream_core.h"
#define FPGA_BITSTREAM_BUS_H_DEFINE
#include "fpga_bitstream_bus.h"
#define FPGA_BITSTREAM_CAN_H_DEFINE
#include "fpga_bitstream_can.h"

/* Packed with the window the decoder keeps (fs2header.py WINDOW_BITS, inflate.h INFLATE_WINDOW_BITS). */
_Static_assert((1u << FPGA_BITSTREAM_CORE_WBITS) == INFLATE_WINDOW, "the capture core's window");
_Static_assert((1u << FPGA_BITSTREAM_BUS_WBITS) == INFLATE_WINDOW, "the bus core's window");
_Static_assert((1u << FPGA_BITSTREAM_CAN_WBITS) == INFLATE_WINDOW, "the CAN core's window");

static const fpga_builtin_core_t builtin[] = {
    { FCORE_FAMILY_CAPTURE, FPGA_BITSTREAM_NAME, fpga_bitstream_core, FPGA_BITSTREAM_CORE_ZSIZE,
      FPGA_BITSTREAM_CORE_SIZE, FPGA_BITSTREAM_CORE_CRC32 },
    { FCORE_FAMILY_BUS, FPGA_BITSTREAM_BUS_NAME, fpga_bitstream_bus, FPGA_BITSTREAM_BUS_ZSIZE,
      FPGA_BITSTREAM_BUS_SIZE, FPGA_BITSTREAM_BUS_CRC32 },
    { FCORE_FAMILY_CAN, FPGA_BITSTREAM_CAN_NAME, fpga_bitstream_can, FPGA_BITSTREAM_CAN_ZSIZE,
      FPGA_BITSTREAM_CAN_SIZE, FPGA_BITSTREAM_CAN_CRC32 },
};

const fpga_builtin_core_t *fpga_builtin_core(uint8_t family)
{
    for (size_t i = 0; i < sizeof builtin / sizeof builtin[0]; i++)
        if (builtin[i].family == family) return &builtin[i];
    return NULL;
}

void fpga_builtin_src_init(fpga_builtin_src_t *src, const fpga_builtin_core_t *core)
{
    src->core = core;
    src->pos = 0;
    inflate_init(&src->inf, core->packed, core->packed_len, core->size);
}

bool fpga_builtin_payload(void *ctx, uint32_t off, uint8_t *buf, uint32_t n)
{
    fpga_builtin_src_t *src = ctx;
    if (src == NULL || src->core == NULL) return false;
    if (off == 0u) fpga_builtin_src_init(src, src->core);
    if (off != src->pos || n > src->core->size - off) return false;
    if (inflate_read(&src->inf, buf, n) != (int32_t)n) return false;
    src->pos += n;
    return true;
}
