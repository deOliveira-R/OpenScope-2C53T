/*
 * The FPGA designs built into the image (src/drivers/fpga_bitstream_core.h,
 * generated from fpga/core's .fs; the released bus cores,
 * fpga_builtin_cores.h, from fpga/bus's): is each a complete Gowin
 * configuration stream for THIS chip? A stream for another device is refused
 * by the FPGA (IDCODE check) and the unit would boot with no capture core, or
 * Bus would have no core, so the test fails the build first. The layout is Gowin's for the GW1N family:
 * 0xFF padding, sync word, IDCODE check, "write SRAM" with the frame count,
 * the frames, a fixed trailer.
 *
 * Build/run:  make -C firmware test-fpga-bitstream
 */
#include <stdio.h>
#include <stdint.h>
#include "fpga_bitstream_core.h"
#include "fpga_builtin_cores.h"
#include "fpga_cores.h"

#define GW_SYNC_OFF      0x16u   /* A5 C3 after 22 bytes of 0xFF */
#define GW_IDCODE_OFF    0x18u   /* 06 00 00 00 + the IDCODE */
#define GW_WRITE_OFF     0x40u   /* 3B 80 + frame count (big endian) */
#define GW_FRAMES_OFF    0x44u
#define GW_FRAME_BYTES   160u    /* GW1N-2: 1,216 bits of data + CRC16 + 6 x 0xFF */
#define GW_FRAME_PAD     6u
#define GW_TRAILER_BYTES 50u
static const uint8_t GW1N2_IDCODE[4] = { 0x01, 0x20, 0x68, 0x1B };

/* One stream of size bytes: failures (each printed). */
static int check_stream(const char *name, const uint8_t *b, uint32_t size)
{
    unsigned bad = 0;
    int fails = 0;

    for (unsigned i = 0; i < GW_SYNC_OFF; i++) bad += b[i] != 0xFF;
    bad += !(b[GW_SYNC_OFF] == 0xA5 && b[GW_SYNC_OFF + 1u] == 0xC3);
    if (bad) { printf("FAIL padding / sync word\n"); fails++; }

    bad = b[GW_IDCODE_OFF] != 0x06;
    for (unsigned i = 0; i < 4u; i++) bad += b[GW_IDCODE_OFF + 4u + i] != GW1N2_IDCODE[i];
    if (bad) { printf("FAIL IDCODE: not a GW1N-2 stream\n"); fails++; }

    bad = !(b[GW_WRITE_OFF] == 0x3B && b[GW_WRITE_OFF + 1u] == 0x80);
    const unsigned frames = ((unsigned)b[GW_WRITE_OFF + 2u] << 8) | b[GW_WRITE_OFF + 3u];
    const unsigned end = GW_FRAMES_OFF + frames * GW_FRAME_BYTES;
    if (bad || end + GW_TRAILER_BYTES != size) {
        printf("FAIL write-SRAM header: %u frames do not fill %u bytes\n", frames,
               (unsigned)size);
        fails++;
    } else {
        bad = 0;
        for (unsigned k = 0; k < frames; k++)
            for (unsigned j = GW_FRAME_BYTES - GW_FRAME_PAD; j < GW_FRAME_BYTES; j++)
                bad += b[GW_FRAMES_OFF + k * GW_FRAME_BYTES + j] != 0xFF;
        /* trailer: ... 08 00 00 00 (write disable) then 0xFF to the end */
        bad += !(b[end + 36u] == 0x08 && b[end + 37u] == 0 && b[end + 38u] == 0 && b[end + 39u] == 0);
        for (unsigned i = end + 40u; i < size; i++) bad += b[i] != 0xFF;
        if (bad) { printf("FAIL frame padding / trailer: %u mismatches\n", bad); fails++; }
    }
    printf("test_fpga_bitstream: %s, %u bytes, %u frames, %d failures\n", name, (unsigned)size, frames, fails);
    return fails;
}

int main(void)
{
    int fails = 0;
    if (sizeof fpga_bitstream_core != FPGA_BITSTREAM_CORE_SIZE) { printf("FAIL size macro\n"); fails++; }
    fails += check_stream(FPGA_BITSTREAM_NAME, fpga_bitstream_core, FPGA_BITSTREAM_CORE_SIZE);
    static const uint8_t families[] = { FCORE_FAMILY_BUS, FCORE_FAMILY_CAN };
    for (unsigned i = 0; i < sizeof families; i++) {
        const fpga_builtin_core_t *c = fpga_builtin_core(families[i]);
        if (c == NULL || c->family != families[i]) { printf("FAIL no built-in core of family %u\n", families[i]); fails++; continue; }
        if (c->len > FCORE_MAX_LEN) { printf("FAIL %s longer than a store entry\n", c->name); fails++; }
        uint8_t first[4];
        if (!fpga_builtin_payload((void *)c, c->len - sizeof first, first, sizeof first) ||
            fpga_builtin_payload((void *)c, c->len - 1u, first, sizeof first)) { printf("FAIL %s payload bounds\n", c->name); fails++; }
        fails += check_stream(c->name, c->data, c->len);
    }
    if (fpga_builtin_core(FCORE_FAMILY_CAPTURE) != NULL) { printf("FAIL the capture core is the boot design, not listed\n"); fails++; }
    return fails ? 1 : 0;
}
