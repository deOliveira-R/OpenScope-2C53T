/* dsp/core_ident.h: the reply of our capture core's identity op (E2). */
#include <stdio.h>
#include <string.h>
#include "core_ident.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    /* what core D9 sends: D8 and peak-detect records (op 0B, CAP_PEAK): every
     * capability bit of the byte is taken */
    const uint8_t d9[CORE_IDENT_REPLY_LEN] = { 0x80, 0x00, 0x4F, 0x53, 0x01, 0xD9, 0xFF, 0x0A, 0x31 };
    core_ident_t id9 = core_ident_parse(d9);
    CHECK(id9.valid && id9.proto == 1 && id9.tag == 0xD9 && id9.caps == 0xFF && id9.depth_log2 == 10);
    CHECK(core_ident_has(&id9, FPGA_CORE_CAP_PEAK) && core_ident_has(&id9, FPGA_CORE_CAP_RPEAK) &&
          core_ident_has(&id9, CORE_IDENT_REQUIRED_CAPS));
    CHECK(d9[5] == FPGA_CORE_TAG && d9[6] == FPGA_CORE_CAPS && d9[7] == FPGA_CORE_ADDR_W);
    CHECK(FPGA_CORE_CAP_PEAK == 0x40);
    /* what core D8 sends: D7 and the roll extremes of op 03 (CAP_RPEAK; bit 6
     * stays free for peak-detect records); the check byte is the XOR of bytes
     * 2..7 (fpga/core/rtl/cmd.sv, ID_CHECK) */
    const uint8_t d8[CORE_IDENT_REPLY_LEN] = { 0x80, 0x00, 0x4F, 0x53, 0x01, 0xD8, 0xBF, 0x0A, 0x70 };
    core_ident_t id = core_ident_parse(d8);
    CHECK(id.valid && id.proto == 1 && id.tag == 0xD8 && id.caps == 0xBF && id.depth_log2 == 10);
    CHECK(core_ident_has(&id, FPGA_CORE_CAP_TPOS) && core_ident_has(&id, FPGA_CORE_CAP_RPEAK));
    /* still usable (a D8 kept in the core store): never sent op 0B, normal records only */
    CHECK(core_ident_has(&id, CORE_IDENT_REQUIRED_CAPS) && !core_ident_has(&id, FPGA_CORE_CAP_PEAK));
    /* what core D7 sends: D6 and the trigger position (op 0A, CAP_TPOS); still
     * usable (a D7 kept in the core store), its op 03 without the extremes */
    const uint8_t d7[CORE_IDENT_REPLY_LEN] = { 0x80, 0x00, 0x4F, 0x53, 0x01, 0xD7, 0x3F, 0x0A, 0xFF };
    id = core_ident_parse(d7);
    CHECK(id.valid && id.proto == 1 && id.tag == 0xD7 && id.caps == 0x3F && id.depth_log2 == 10);
    CHECK(core_ident_has(&id, FPGA_CORE_CAP_FORCE) && core_ident_has(&id, FPGA_CORE_CAP_TPOS));
    CHECK(!core_ident_has(&id, FPGA_CORE_CAP_RPEAK));
    /* what core D6 sends (fpga/core/tb/tb.sv printed the same bytes): the same
     * protocol without op 0A; still usable (a D6 kept in the core store), with
     * the crossing where the package's reset P puts it */
    const uint8_t d6[CORE_IDENT_REPLY_LEN] = { 0x80, 0x00, 0x4F, 0x53, 0x01, 0xD6, 0x1F, 0x0A, 0xDE };
    id = core_ident_parse(d6);
    CHECK(id.valid && id.proto == 1 && id.tag == 0xD6 && id.caps == 0x1F && id.depth_log2 == 10);
    CHECK(core_ident_has(&id, FPGA_CORE_CAP_FORCE) && !core_ident_has(&id, FPGA_CORE_CAP_TPOS));
    /* core D5: the same protocol, without op 09 */
    const uint8_t d5[CORE_IDENT_REPLY_LEN] = { 0x80, 0x00, 0x4F, 0x53, 0x01, 0xD5, 0x0F, 0x0A, 0xCD };
    id = core_ident_parse(d5);
    CHECK(id.valid && id.proto == 1 && id.tag == 0xD5 && id.caps == 0x0F && id.depth_log2 == 10);
    CHECK(core_ident_has(&id, FPGA_CORE_CAP_SEAM));
    CHECK(core_ident_has(&id, FPGA_CORE_CAP_SEAM | FPGA_CORE_CAP_LOCKRST));
    CHECK(!core_ident_has(&id, FPGA_CORE_CAP_FORCE));

    /* a core that does not know the op (D3, D4): 80 then zeros */
    const uint8_t old[CORE_IDENT_REPLY_LEN] = { 0x80, 0, 0, 0, 0, 0, 0, 0, 0 };
    id = core_ident_parse(old);
    CHECK(!id.valid && !core_ident_has(&id, FPGA_CORE_CAP_SEAM));

    /* a dead or floating line */
    uint8_t buf[CORE_IDENT_REPLY_LEN];
    memset(buf, 0xFF, sizeof buf); CHECK(!core_ident_parse(buf).valid);
    memset(buf, 0x00, sizeof buf); CHECK(!core_ident_parse(buf).valid);

    /* one wrong bit anywhere in the checked bytes is refused */
    for (unsigned i = 0; i < CORE_IDENT_REPLY_LEN; i++)
        for (unsigned b = 0; b < 8; b++) {
            memcpy(buf, d5, sizeof buf);
            buf[i] ^= (uint8_t)(1u << b);
            CHECK(!core_ident_parse(buf).valid);
        }

    /* a newer protocol with a correct check byte: reported, not trusted */
    memcpy(buf, d5, sizeof buf); buf[4] = 0x02; buf[8] ^= 0x03;
    id = core_ident_parse(buf);
    CHECK(!id.valid && id.proto == 2 && id.tag == 0xD5);

    /* capabilities are acted on only for a design we loaded that identified itself */
    /* usable: loaded by us, a valid identity, every required capability */
    CHECK(core_ident_usable(true, d8));
    CHECK(core_ident_usable(true, d7));                      /* the roll extremes are not required */
    CHECK((CORE_IDENT_REQUIRED_CAPS & FPGA_CORE_CAP_RPEAK) == 0u);
    CHECK(core_ident_usable(true, d6));                      /* op 0A is not required */
    CHECK((CORE_IDENT_REQUIRED_CAPS & FPGA_CORE_CAP_TPOS) == 0u);
    CHECK(!core_ident_usable(false, d6));                    /* a design that stayed, or one we did not load */
    CHECK(!core_ident_usable(true, d5));                     /* D5: no op 09 */
    CHECK(!core_ident_usable(true, old));                    /* D3 / D4: no identity */
    CHECK(!core_ident_usable(true, buf));                    /* the newer protocol above */
    CHECK((CORE_IDENT_REQUIRED_CAPS & FPGA_CORE_CAPS) == CORE_IDENT_REQUIRED_CAPS);   /* this tree's core has them */

    if (fails) { printf("test_core_ident: %d FAILED\n", fails); return 1; }
    printf("test_core_ident: all passed\n");
    return 0;
}
