/*
 * OpenScope 2C53T - the released bus cores built into the image: see fpga_builtin_cores.h.
 */
#include "fpga_builtin_cores.h"
#include <stddef.h>
#include <string.h>
#include "../util/fpga_cores.h"

#define FPGA_BITSTREAM_BUS_H_DEFINE
#include "fpga_bitstream_bus.h"
#define FPGA_BITSTREAM_CAN_H_DEFINE
#include "fpga_bitstream_can.h"

static const fpga_builtin_core_t builtin[] = {
    { FCORE_FAMILY_BUS, FPGA_BITSTREAM_BUS_NAME, fpga_bitstream_bus, FPGA_BITSTREAM_BUS_SIZE },
    { FCORE_FAMILY_CAN, FPGA_BITSTREAM_CAN_NAME, fpga_bitstream_can, FPGA_BITSTREAM_CAN_SIZE },
};

const fpga_builtin_core_t *fpga_builtin_core(uint8_t family)
{
    for (size_t i = 0; i < sizeof builtin / sizeof builtin[0]; i++)
        if (builtin[i].family == family) return &builtin[i];
    return NULL;
}

bool fpga_builtin_payload(void *ctx, uint32_t off, uint8_t *buf, uint32_t n)
{
    const fpga_builtin_core_t *core = ctx;
    if (core == NULL || off > core->len || n > core->len - off) return false;
    memcpy(buf, core->data + off, n);
    return true;
}
