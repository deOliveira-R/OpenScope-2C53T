/* Identity of OpenScope's bus analyser core (op E2, fpga/bus/rtl/bus_cmd.sv): byte 0 = 80, byte 1 = 00, then 'O',
 * 'B', protocol version, build tag, capability bits, log2 of the FIFO depth in words, and the XOR of those six.
 * The same reply shape as the capture core's (core_ident.h), told apart by the second magic byte. Pure, host tested
 * (tests/test_bus_ident.c). */
#ifndef BUS_IDENT_H
#define BUS_IDENT_H

#include <stdbool.h>
#include <stdint.h>
#include "fpga_bus_regs.h"

#define BUS_IDENT_REPLY_LEN (FPGA_BUS_ID_I_CHECK + 1u)

typedef struct {
    bool    valid;        /* the bus core, this firmware's protocol, check byte right */
    uint8_t tag;
    uint8_t caps;         /* FPGA_BUS_CAP_* */
    uint8_t depth_log2;   /* FIFO words = 1 << depth_log2 */
} bus_ident_t;

static inline bus_ident_t bus_ident_parse(const uint8_t *reply)
{
    bus_ident_t id = { false, 0u, 0u, 0u };
    uint8_t check = 0u;
    for (unsigned i = FPGA_BUS_ID_I_MAGIC0; i <= FPGA_BUS_ID_I_DEPTH; i++) check ^= reply[i];
    if (reply[0] != FPGA_BUS_REPLY_FIRST || reply[1] != 0x00u) return id;
    if (reply[FPGA_BUS_ID_I_MAGIC0] != FPGA_BUS_ID_MAGIC0 || reply[FPGA_BUS_ID_I_MAGIC1] != FPGA_BUS_ID_MAGIC1) return id;
    if (reply[FPGA_BUS_ID_I_CHECK] != check || reply[FPGA_BUS_ID_I_PROTO] != FPGA_BUS_PROTO_VER) return id;
    id.tag = reply[FPGA_BUS_ID_I_TAG];
    id.caps = reply[FPGA_BUS_ID_I_CAPS];
    id.depth_log2 = reply[FPGA_BUS_ID_I_DEPTH];
    id.valid = true;
    return id;
}

#endif
