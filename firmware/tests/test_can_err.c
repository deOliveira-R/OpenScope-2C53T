/* dsp/can_bits.c on frames that broke: the bus core's own records of CAN error frames, placed on the line they came
 * from (tests/can_err_fixture.h, from the bus core bench: fpga/bus/bench/c_err_fixture.py). Checks what holds today
 * (a clean or unacknowledged frame agrees with the line bit for bit; a broken frame's bits agree up to where its
 * line departed from the frame it should have been) and prints, per kind, where the rebuilt bits end against where
 * the line shows the error. */
#include <stdio.h>
#include <string.h>
#include "can_bits.h"

typedef struct {
    const char *kind;
    const char *line;                  /* '1' recessive, '0' dominant, one character a sample */
    int32_t     sof_k;                 /* the first dominant sample */
    int32_t     sof_clk;               /* the SOF's edge, core clocks from the first sample */
    uint8_t     type, flags;
    int         ovr;
    int64_t     ts;                    /* the record's timestamp, core clocks from the first sample */
    uint8_t     npay;
    uint16_t    pay[FPGA_BUS_REC_PAY_MAX];
    int32_t     diff;                  /* bits from the SOF: the line departs from the whole, acknowledged frame */
    int32_t     stuff;                 /* ... the stuff error's bit (the sixth equal bit), -1: none */
    int32_t     flag;                  /* ... the error or overload flag's first bit, -1: none */
    uint8_t     nwhole;                /* the data bytes the line carried whole (the bench's truth) */
    bool        unsure;                /* ... the last of them may hold error-flag bits (the bench's truth, from the line) */
} fx_err_t;
#include "can_err_fixture.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

#define LINE_MAX     1024u             /* samples a fixture line may hold: a waveform's worth */
#define CLKS_PER_SAMPLE (1 << FXE_SH)

static const char *const field_name[] = {
    [FPGA_BUS_CF_WAIT] = "WAIT", [FPGA_BUS_CF_IDLE] = "SOF", [FPGA_BUS_CF_ID_A] = "ID_A", [FPGA_BUS_CF_SRR] = "SRR",
    [FPGA_BUS_CF_IDE] = "IDE", [FPGA_BUS_CF_ID_B] = "ID_B", [FPGA_BUS_CF_RTR] = "RTR", [FPGA_BUS_CF_R1] = "R1",
    [FPGA_BUS_CF_R0] = "R0", [FPGA_BUS_CF_DLC] = "DLC", [FPGA_BUS_CF_DATA] = "DATA", [FPGA_BUS_CF_CRC] = "CRC",
    [FPGA_BUS_CF_CRC_DEL] = "CRC_DEL", [FPGA_BUS_CF_ACK] = "ACK", [FPGA_BUS_CF_ACK_DEL] = "ACK_DEL",
    [FPGA_BUS_CF_EOF] = "EOF", [FPGA_BUS_CF_IFS] = "IFS",
};

static const char *fname(uint8_t f)
{
    return f < sizeof field_name / sizeof field_name[0] && field_name[f] ? field_name[f] : "?";
}

/* a frame with no error or overload flag on its line: clean, or only unacknowledged (the bench's lone sender) */
static bool clean_kind(const fx_err_t *x) { return x->flag < 0; }

#define FLAG_RUN    6                  /* equal dominant bits that no frame carries: a stuff error, an error or overload flag */
#define CENTI       100                /* bits printed to two decimals */

/* The first run of FLAG_RUN dominant bits on the line from the SOF, read at each bit's middle: the band's bit starts
 * while they last, a bit time apiece past its end. Gives the run's first bit and its last (the sixth); -1: none. */
static void dominant_run(const uint8_t *lv, uint32_t n, const can_place_t *p, int32_t bit, int32_t *first, int32_t *sixth)
{
    *first = *sixth = -1;
    int32_t run = 0;
    for (int32_t i = 0;; i++) {
        const int32_t s = i < (int32_t)p->n ? p->start[i] : p->end + (i - (int32_t)p->n) * bit;
        const int32_t k = (s + bit / 2) / CAN_BITS_Q;
        if (k < 0) continue;
        if (k >= (int32_t)n) return;
        run = lv[k] == 0u ? run + 1 : 0;
        if (run == FLAG_RUN) { *first = i - FLAG_RUN + 1; *sixth = i; return; }
    }
}

static void one(const fx_err_t *x)
{
    static uint8_t lv[LINE_MAX];
    static can_bits_t b;
    static can_place_t p;
    const uint32_t n = (uint32_t)strlen(x->line);
    CHECK(n <= LINE_MAX);
    if (n > LINE_MAX) return;
    for (uint32_t k = 0; k < n; k++) lv[k] = (uint8_t)(x->line[k] - '0');
    CHECK(x->sof_k >= 1 && lv[x->sof_k] == 0u && lv[x->sof_k - 1] == 1u);    /* the fixture's SOF is the edge */

    bus_rec_t r;
    memset(&r, 0, sizeof r);
    r.type = x->type; r.flags = x->flags; r.ovr = x->ovr != 0; r.ts = (uint32_t)x->ts; r.ts_ext = x->ts;
    r.npay = x->npay; r.words = (uint8_t)(FPGA_BUS_REC_HDR_W + r.npay);
    memcpy(r.pay, x->pay, sizeof r.pay);
    can_frame_t f;
    CHECK(can_frame_from_rec(&r, &f));
    CHECK(f.ndata == x->nwhole);                                    /* the record's count of whole bytes is the line's */
    CHECK(f.last_unsure == x->unsure);                              /* ... and whether its last may be the flag's */
    can_bits_build(&f, &b);

    /* the SOF on its first dominant sample (the Bus page puts it where the record's timestamp says, which on the
     * unit lands on the same edge), a bit at the configured rate */
    const int32_t sof = x->sof_k * CAN_BITS_Q;
    const int32_t bit = (int32_t)((int64_t)FPGA_BUS_CLK_HZ * CAN_BITS_Q / ((int64_t)FXE_RATE << FXE_SH));
    can_bits_place(lv, n, sof, bit, &b, &p);

    /* a clean or unacknowledged frame: every bit as the line has it; a broken one: the bits up to where the line
     * departs from the frame it should have been (the bits after can run past the window: a record's data words
     * beyond the break are not the frame's) */
    const uint32_t upto = clean_kind(x) ? b.n : ((uint32_t)x->diff < b.n ? (uint32_t)x->diff : b.n);
    for (uint32_t i = 0; i < upto; i++) CHECK(p.seen[i] != CAN_BIT_OFF && p.seen[i] == b.b[i].v);
    CHECK(p.first_bad >= upto);
    if (clean_kind(x)) CHECK(p.bad == 0u && p.first_bad == b.n);

    /* in bits from the SOF; the flag's place against the band's end from the SOF's true edge */
    const int32_t sof_true = x->sof_clk * CAN_BITS_Q / CLKS_PER_SAMPLE;
    const int32_t end_bits_x100 = (int32_t)((int64_t)(p.end - sof) * CENTI / bit);
    printf("%-10s field %-7s errs 0x%X ndata %u%s: %3u bits built, last %-7s, first_bad %3u%s%s, band ends at %d.%02d bits;"
           " line departs at %d",
           x->kind, fname(f.field), f.errs, f.ndata, f.last_unsure ? " (last unsure)" : "", b.n,
           fname(b.n ? b.b[b.n - 1].field : 0u), p.first_bad,
           p.first_bad < b.n ? " in " : "", p.first_bad < b.n ? fname(b.b[p.first_bad].field) : "",
           end_bits_x100 / CENTI, end_bits_x100 % CENTI, (int)x->diff);
    if (x->stuff >= 0) printf(", stuff error at %d", (int)x->stuff);
    if (x->flag >= 0) {
        const int32_t rel_x100 = (int32_t)((int64_t)(sof_true + x->flag * bit - p.end) * CENTI / bit);
        const int32_t mag = rel_x100 < 0 ? -rel_x100 : rel_x100;
        printf(", flag at %d (%c%d.%02d bits from the band's end)", (int)x->flag, rel_x100 < 0 ? '-' : '+', mag / CENTI,
               mag % CENTI);
    }
    int32_t run_first, run_sixth;
    dominant_run(lv, n, &p, bit, &run_first, &run_sixth);
    printf("\n           line: %d dominant bits in a row from bit %d (the sixth: %d)\n", FLAG_RUN, (int)run_first,
           (int)run_sixth);
    if (clean_kind(x)) CHECK(run_first < 0);                            /* no flag, no run */
    if (x->stuff >= 0) CHECK(run_sixth == x->stuff);                    /* the stuff error is the run's sixth bit */

    /* the error at its bit (can_bits_error): a stuff error's sixth equal bit; otherwise the bit where the line departs
     * from the frame it should have been (a CRC bit, the fixed-form bit, the ACK slot nobody pulled); none without a
     * flag in the record (an overload frame sets none) */
    const can_err_mark_t em = can_bits_error(&f, &b, &p, lv, n, bit);
    CHECK(em.any == (f.errs != 0u));
    if (em.any) {
        const int32_t want = x->stuff >= 0 ? x->stuff : x->diff;
        const int32_t at = (em.at - sof + bit / 2) / bit;               /* the marked bit, counted from the SOF */
        CHECK(at == want);
        printf("           error mark: kind %u at bit %d (want %d)\n", em.kind, (int)at, (int)want);
    }
}

int main(void)
{
    for (unsigned i = 0; i < sizeof fx_err / sizeof fx_err[0]; i++) one(&fx_err[i]);
    printf("test_can_err: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
