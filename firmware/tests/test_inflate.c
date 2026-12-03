/*
 * The raw DEFLATE decoder (src/util/inflate.c) that unpacks the built-in FPGA designs while they upload:
 *  - the three real streams (src/drivers/fpga_bitstream_*.h) at chunks of 256 (the upload's), 1 and 7 bytes,
 *    each to its declared length and CRC-32;
 *  - the fixture's cases (tests/fixtures/inflate_fixture.h, scripts/gen_inflate_fixture.py): stored, fixed and
 *    dynamic blocks, matches across chunks, one-code and empty distance trees, and malformed streams, each of
 *    which must end in its own error within a bounded number of calls, and keep returning it;
 *  - garbage and damaged streams: an error or a clean end, never more calls than the output allows.
 *
 * Build/run:  make -C firmware test-inflate
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "inflate.h"
#include "cal_backup_core.h"            /* the project's CRC-32 (zlib's) */
#include "fixtures/inflate_fixture.h"
#define FPGA_BITSTREAM_CORE_H_DEFINE
#include "fpga_bitstream_core.h"
#define FPGA_BITSTREAM_BUS_H_DEFINE
#include "fpga_bitstream_bus.h"
#define FPGA_BITSTREAM_CAN_H_DEFINE
#include "fpga_bitstream_can.h"

_Static_assert((1u << FPGA_BITSTREAM_CORE_WBITS) == INFLATE_WINDOW, "packed with the decoder's window");
_Static_assert((1u << FPGA_BITSTREAM_BUS_WBITS) == INFLATE_WINDOW, "packed with the decoder's window");
_Static_assert((1u << FPGA_BITSTREAM_CAN_WBITS) == INFLATE_WINDOW, "packed with the decoder's window");

#define CALL_SLACK   3u       /* calls past out_len / chunk a stream may take: the last, short one and the end */
#define GARBAGE_RUNS 2000u
#define GARBAGE_LEN  64u
#define GARBAGE_OUT  4096u    /* declared length for garbage: large enough that most runs fail on the input */
#define DAMAGE_RUNS  300u     /* single-byte changes of a real stream */
#define DAMAGE_SAME_MAX (DAMAGE_RUNS / 100u)   /* CHOSEN: changes that leave the output as it was stay rare (1 %);
                                                * more would mean the runs no longer test the decoder */
#define BUF_MAX      256u

static int checks, fails;
static inflate_state_t st;

static void check(int ok, const char *what, const char *name)
{
    checks++;
    if (!ok) { fails++; printf("FAIL %s: %s\n", name, what); }
}

/* Decode z at chunk bytes a call. Returns the final result (bytes or error); *crc and *calls as seen; the
 * output is kept in out (out_len bytes) when out is not NULL. */
static int32_t run_to(const uint8_t *z, uint32_t zlen, uint32_t out_len, uint32_t chunk, uint32_t *crc,
                      uint32_t *calls, uint8_t *out)
{
    uint8_t buf[BUF_MAX];
    uint32_t c = CAL_BACKUP_CRC32_INIT, total = 0, max_calls = out_len / chunk + CALL_SLACK;
    inflate_init(&st, z, zlen, out_len);
    *calls = 0;
    for (;;) {
        if (++*calls > max_calls) return INT32_MIN;            /* unbounded: never expected */
        const int32_t r = inflate_read(&st, buf, chunk);
        if (r < 0) { *crc = 0; return r; }
        c = cal_backup_crc32_update(c, buf, (uint32_t)r);
        if (out != NULL) memcpy(out + total, buf, (uint32_t)r);
        total += (uint32_t)r;
        if ((uint32_t)r < chunk || total == out_len) {
            /* one more call: at the end it gives nothing more */
            const int32_t again = inflate_read(&st, buf, chunk);
            if (again != 0) return again < 0 ? again : INT32_MIN + 1;
            *crc = cal_backup_crc32_final(c);
            return (int32_t)total;
        }
    }
}

static int32_t run(const uint8_t *z, uint32_t zlen, uint32_t out_len, uint32_t chunk, uint32_t *crc, uint32_t *calls)
{
    return run_to(z, zlen, out_len, chunk, crc, calls, NULL);
}

static void real_streams(void)
{
    static const struct { const char *name; const uint8_t *z; uint32_t zlen, len, crc; } s[] = {
        { FPGA_BITSTREAM_NAME, fpga_bitstream_core, FPGA_BITSTREAM_CORE_ZSIZE, FPGA_BITSTREAM_CORE_SIZE,
          FPGA_BITSTREAM_CORE_CRC32 },
        { FPGA_BITSTREAM_BUS_NAME, fpga_bitstream_bus, FPGA_BITSTREAM_BUS_ZSIZE, FPGA_BITSTREAM_BUS_SIZE,
          FPGA_BITSTREAM_BUS_CRC32 },
        { FPGA_BITSTREAM_CAN_NAME, fpga_bitstream_can, FPGA_BITSTREAM_CAN_ZSIZE, FPGA_BITSTREAM_CAN_SIZE,
          FPGA_BITSTREAM_CAN_CRC32 },
    };
    static const uint32_t chunks[] = { 256u, 1u, 7u };
    for (unsigned i = 0; i < sizeof s / sizeof s[0]; i++)
        for (unsigned k = 0; k < sizeof chunks / sizeof chunks[0]; k++) {
            uint32_t crc = 0, calls = 0;
            const int32_t r = run(s[i].z, s[i].zlen, s[i].len, chunks[k], &crc, &calls);
            check(r == (int32_t)s[i].len, "length", s[i].name);
            check(crc == s[i].crc, "CRC-32", s[i].name);
            printf("test_inflate: %s chunk %u: %ld of %u bytes, CRC %08X (want %08X), %u calls\n", s[i].name,
                   (unsigned)chunks[k], (long)r, (unsigned)s[i].len, (unsigned)crc, (unsigned)s[i].crc,
                   (unsigned)calls);
        }
}

static void fixture_cases(void)
{
    static const uint32_t chunks[] = { 256u, 1u, 7u };
    for (unsigned i = 0; i < sizeof inflate_cases / sizeof inflate_cases[0]; i++) {
        const inflate_case_t *c = &inflate_cases[i];
        for (unsigned k = 0; k < sizeof chunks / sizeof chunks[0]; k++) {
            uint32_t crc = 0, calls = 0;
            const int32_t r = run(c->z, c->zlen, c->out_len, chunks[k], &crc, &calls);
            if (c->result == 0) {
                check(r == (int32_t)c->out_len && crc == c->crc, "decodes to its length and CRC", c->name);
            } else {
                check(r == c->result, "ends in its error", c->name);
                if (r != c->result) printf("  %s chunk %u: got %ld, want %ld\n", c->name, (unsigned)chunks[k],
                                           (long)r, (long)c->result);
                uint8_t b[1];
                check(inflate_read(&st, b, sizeof b) == c->result, "the error stays", c->name);
            }
        }
    }
    printf("test_inflate: %u fixture cases at chunks 256, 1, 7\n",
           (unsigned)(sizeof inflate_cases / sizeof inflate_cases[0]));
}

/* xorshift32: a fixed sequence, no libc rand */
static uint32_t rng_state = 0x2C53u;
static uint32_t rng(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

static void garbage(void)
{
    static uint8_t z[FPGA_BITSTREAM_CORE_ZSIZE];
    unsigned errors = 0, unbounded = 0;
    for (unsigned i = 0; i < GARBAGE_RUNS; i++) {
        for (unsigned j = 0; j < GARBAGE_LEN; j++) z[j] = (uint8_t)rng();
        uint32_t crc, calls;
        const int32_t r = run(z, GARBAGE_LEN, GARBAGE_OUT, 7u, &crc, &calls);
        errors += r < 0;
        unbounded += r <= INT32_MIN + 1;
    }
    check(unbounded == 0, "garbage: every run ends within its calls", "garbage");
    check(errors == GARBAGE_RUNS, "garbage: every run is refused", "garbage");
    printf("test_inflate: %u garbage runs, %u refused, %u unbounded\n", GARBAGE_RUNS, errors, unbounded);

    /* A changed byte must show (an error or another CRC) unless the output does not depend on it. That happens:
     * a match's distance can change to another place in the window that holds the same bytes (a bitstream has
     * long runs of equal bytes), and the stream then decodes to the same output. capcore_d7: 22 of the 255
     * changes of byte 226 do so, and zlib's decoder gives the same output for them as this one. What may never
     * happen: other bytes out with no error and the right CRC. */
    static uint8_t clean[FPGA_BITSTREAM_CORE_SIZE], got[FPGA_BITSTREAM_CORE_SIZE];
    uint32_t crc0, calls0;
    check(run_to(fpga_bitstream_core, sizeof z, FPGA_BITSTREAM_CORE_SIZE, 256u, &crc0, &calls0, clean) ==
          (int32_t)FPGA_BITSTREAM_CORE_SIZE, "damaged: the clean stream decodes", "damaged");
    unsigned refused = 0, same = 0, escaped = 0;
    unbounded = 0;
    for (unsigned i = 0; i < DAMAGE_RUNS; i++) {
        memcpy(z, fpga_bitstream_core, sizeof z);
        z[rng() % sizeof z] ^= (uint8_t)(1u + rng() % 255u);
        uint32_t crc, calls;
        const int32_t r = run_to(z, sizeof z, FPGA_BITSTREAM_CORE_SIZE, 256u, &crc, &calls, got);
        const bool caught = r < 0 || crc != FPGA_BITSTREAM_CORE_CRC32;
        const bool unchanged = !caught && r == (int32_t)FPGA_BITSTREAM_CORE_SIZE && memcmp(got, clean, sizeof got) == 0;
        refused += caught;
        same += unchanged;
        escaped += !caught && !unchanged;
        unbounded += r <= INT32_MIN + 1;
    }
    check(unbounded == 0, "damaged: every run ends within its calls", "damaged");
    check(escaped == 0, "damaged: every change shows (an error or another CRC) or changes no output byte", "damaged");
    check(same <= DAMAGE_SAME_MAX, "damaged: changes the output does not depend on are rare", "damaged");
    printf("test_inflate: %u damaged streams, %u refused or CRC-caught, %u with the same output, %u unbounded\n",
           DAMAGE_RUNS, refused, same, unbounded);
}

int main(void)
{
    real_streams();
    fixture_cases();
    garbage();
    printf("test_inflate: decoder state %u bytes; %d checks, %d failures\n", (unsigned)sizeof(inflate_state_t),
           checks, fails);
    return fails ? 1 : 0;
}
