/*
 * OpenScope 2C53T - a CAN database on the unit: see can_dbc.h.
 */
#include "can_dbc.h"
#include "can_catalog.h"
#include <float.h>
#include <math.h>
#include <string.h>

/* Header fields (can_dbc.h) */
#define H_MAGIC       0u
#define H_VERSION     4u
#define H_N_MSGS      6u
#define H_N_SIGS      8u
#define H_OFF_MSGS    12u
#define H_OFF_SIGS    16u
#define H_OFF_VALS    20u
#define H_N_VALS      24u
#define H_OFF_STRS    28u
#define H_LEN_STRS    32u
/* Msg fields */
#define M_ID          0u
#define M_NAME        4u
#define M_FIRST_SIG   8u
#define M_N_SIGS      10u
#define M_DLC         12u
#define M_FLAGS       13u
#define M_MUX         14u
/* Sig fields */
#define S_NAME        0u
#define S_UNIT        4u
#define S_FACTOR      8u
#define S_OFFSET      12u
#define S_START       16u
#define S_LEN         18u
#define S_FLAGS       19u
#define S_MUX_VAL     20u
#define S_VAL_FIRST   22u
#define S_VAL_N       24u
/* Val fields */
#define V_RAW         0u
#define V_TEXT        4u

#define FLOAT_BITS    32u          /* a float signal is an IEEE single */
#define BYTE_BITS     8u
#define BYTE_MSB      7u           /* a byte's most significant bit, where a Motorola signal goes on in the next byte */
/* Doubles hold every whole number below 2^DBL_MANT_DIG = 2^53: a number at or past it has no fraction left to tell
 * a decimal step by. Every conversion of a double to int64 here is of a number below it, so always in range. */
#define EXACT_MAX     9007199254740992.0
_Static_assert(DBL_MANT_DIG == 53, "EXACT_MAX is 2^DBL_MANT_DIG");
#define ROUND_HALF    0.5

static const int64_t POW10[CAN_DBC_DECIMALS_MAX + 1u] = { 1, 10, 100, 1000, 10000 };
_Static_assert(CAN_DBC_DECIMALS_MAX == 4u, "POW10 holds 10^0 .. 10^CAN_DBC_DECIMALS_MAX");

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static float lef32(const uint8_t *p)
{
    const uint32_t u = le32(p);
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

/* n records of size bytes at off lie inside a table of len bytes (in 64 bits: no wrap). */
static bool inside(uint32_t off, uint32_t n, uint32_t size, uint32_t len)
{
    return (uint64_t)off + (uint64_t)n * size <= len;
}

static bool rd(const can_dbc_t *db, uint32_t off, void *buf, uint32_t len)
{
    return inside(off, 1u, len, db->len) && db->rd(db->ctx, off, buf, len);
}

bool can_dbc_open(can_dbc_t *db, can_dbc_read_fn read, void *ctx, uint32_t blob_len, const char **why)
{
    const char *bad = NULL;
    uint8_t h[CAN_DBC_HDR_SIZE];
    memset(db, 0, sizeof *db);
    db->rd = read;
    db->ctx = ctx;
    db->len = blob_len;
    if (!rd(db, 0u, h, sizeof h)) bad = "shorter than its header, or unreadable";
    else if (le32(h + H_MAGIC) != CAN_DBC_MAGIC) bad = "not a CAN database (magic)";
    else if (le16(h + H_VERSION) != CAN_DBC_VERSION) bad = "a CAN database of another version";
    else {
        db->n_msgs = le16(h + H_N_MSGS);
        db->n_sigs = le32(h + H_N_SIGS);
        db->n_vals = le32(h + H_N_VALS);
        db->off_msgs = le32(h + H_OFF_MSGS);
        db->off_sigs = le32(h + H_OFF_SIGS);
        db->off_vals = le32(h + H_OFF_VALS);
        db->off_strs = le32(h + H_OFF_STRS);
        db->len_strs = le32(h + H_LEN_STRS);
        if (!inside(db->off_msgs, db->n_msgs, CAN_DBC_MSG_SIZE, blob_len)) bad = "messages outside the table";
        else if (!inside(db->off_sigs, db->n_sigs, CAN_DBC_SIG_SIZE, blob_len)) bad = "signals outside the table";
        else if (!inside(db->off_vals, db->n_vals, CAN_DBC_VAL_SIZE, blob_len)) bad = "value tables outside the table";
        else if (!inside(db->off_strs, db->len_strs, 1u, blob_len)) bad = "strings outside the table";
    }
    if (why) *why = bad;
    if (bad) db->len = 0u;            /* every later read then fails */
    return bad == NULL;
}

bool can_dbc_msg(const can_dbc_t *db, uint32_t i, can_dbc_msg_t *msg)
{
    uint8_t r[CAN_DBC_MSG_SIZE];
    if (i >= db->n_msgs || !rd(db, db->off_msgs + i * CAN_DBC_MSG_SIZE, r, sizeof r)) return false;
    const uint32_t id = le32(r + M_ID);
    const bool ext = (r[M_FLAGS] & CAN_DBC_MSG_EXT) != 0u;
    msg->key = (ext ? CAN_KEY_IDE : 0u) | id;
    msg->name = le32(r + M_NAME);
    msg->first_sig = le16(r + M_FIRST_SIG);
    msg->n_sigs = le16(r + M_N_SIGS);
    msg->dlc = r[M_DLC];
    msg->mux = r[M_MUX];
    return id <= (ext ? CAN_ID_EXT_MAX : CAN_ID_STD_MAX)
        && (uint32_t)msg->first_sig + msg->n_sigs <= db->n_sigs
        && (msg->mux == CAN_DBC_MUX_NONE || msg->mux < msg->n_sigs)
        && msg->name < db->len_strs;
}

/* (extended, id) as one ordered number: the table's sort order. */
static uint64_t msg_order(uint32_t key)
{
    return ((uint64_t)((key & CAN_KEY_IDE) != 0u) << 32) | (key & CAN_ID_EXT_MAX);
}

bool can_dbc_find(const can_dbc_t *db, uint32_t key, can_dbc_msg_t *msg)
{
    const uint64_t want = msg_order(key);
    uint32_t lo = 0u, hi = db->n_msgs;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (!can_dbc_msg(db, mid, msg)) return false;
        const uint64_t at = msg_order(msg->key);
        if (at == want) return true;
        if (at < want) lo = mid + 1u;
        else hi = mid;
    }
    return false;
}

bool can_dbc_sig(const can_dbc_t *db, const can_dbc_msg_t *msg, uint32_t i, can_dbc_sig_t *sig)
{
    uint8_t r[CAN_DBC_SIG_SIZE];
    if (i >= msg->n_sigs || !rd(db, db->off_sigs + ((uint32_t)msg->first_sig + i) * CAN_DBC_SIG_SIZE, r, sizeof r))
        return false;
    sig->name = le32(r + S_NAME);
    sig->unit = le32(r + S_UNIT);
    sig->factor = lef32(r + S_FACTOR);
    sig->offset = lef32(r + S_OFFSET);
    sig->start = le16(r + S_START);
    sig->len = r[S_LEN];
    sig->flags = r[S_FLAGS];
    sig->mux_val = le16(r + S_MUX_VAL);
    sig->val_first = le16(r + S_VAL_FIRST);
    sig->val_n = le16(r + S_VAL_N);
    return sig->len >= 1u && sig->len <= CAN_DBC_BITS_MAX
        && (!(sig->flags & CAN_DBC_SIG_FLOAT) || sig->len == FLOAT_BITS)
        && (!(sig->flags & CAN_DBC_SIG_MUXED) || msg->mux != CAN_DBC_MUX_NONE)
        && (uint32_t)sig->val_first + sig->val_n <= db->n_vals
        && sig->name < db->len_strs && sig->unit < db->len_strs;
}

/* Where the signal's bit k (0: its least significant) lies in the frame, in DBC numbering. A Motorola signal is
 * walked in the order its bits are sent: byte by byte, each from bit 7 down, its start the most significant bit. */
static uint32_t bit_pos(const can_dbc_sig_t *sig, uint32_t k)
{
    if (!(sig->flags & CAN_DBC_SIG_BIG_ENDIAN)) return (uint32_t)sig->start + k;
    const uint32_t msb = (sig->start & ~BYTE_MSB) | (BYTE_MSB - (sig->start & BYTE_MSB));   /* in send order */
    const uint32_t at = msb + (sig->len - 1u - k);
    return (at & ~BYTE_MSB) | (BYTE_MSB - (at & BYTE_MSB));
}

bool can_dbc_raw(const can_dbc_sig_t *sig, const uint8_t *data, uint32_t ndata, uint64_t *raw)
{
    uint64_t v = 0u;
    for (uint32_t k = 0; k < sig->len; k++) {
        const uint32_t p = bit_pos(sig, k);
        if (p / BYTE_BITS >= ndata || p / BYTE_BITS >= CAN_DBC_DATA_MAX) return false;
        v |= (uint64_t)((data[p / BYTE_BITS] >> (p % BYTE_BITS)) & 1u) << k;
    }
    if ((sig->flags & CAN_DBC_SIG_SIGNED) && sig->len < CAN_DBC_BITS_MAX && ((v >> (sig->len - 1u)) & 1u))
        v |= ~0ull << sig->len;
    *raw = v;
    return true;
}

bool can_dbc_active(const can_dbc_t *db, const can_dbc_msg_t *msg, const can_dbc_sig_t *sig,
                    const uint8_t *data, uint32_t ndata)
{
    if (!(sig->flags & CAN_DBC_SIG_MUXED)) return true;
    can_dbc_sig_t mux;
    uint64_t v;
    return can_dbc_sig(db, msg, msg->mux, &mux) && can_dbc_raw(&mux, data, ndata, &v) && v == sig->mux_val;
}

bool can_dbc_mask(const can_dbc_sig_t *sig, uint8_t mask[CAN_DBC_DATA_MAX])
{
    memset(mask, 0, CAN_DBC_DATA_MAX);
    for (uint32_t k = 0; k < sig->len; k++) {
        const uint32_t p = bit_pos(sig, k);
        if (p / BYTE_BITS >= CAN_DBC_DATA_MAX) return false;
        mask[p / BYTE_BITS] |= (uint8_t)(1u << (p % BYTE_BITS));
    }
    return true;
}

bool can_dbc_str(const can_dbc_t *db, uint32_t off, char *out, uint32_t n)
{
    if (n == 0u || off >= db->len_strs) return false;
    uint32_t len = db->len_strs - off;
    if (len > n - 1u) len = n - 1u;
    if (!rd(db, db->off_strs + off, out, len)) {
        out[0] = '\0';
        return false;
    }
    out[len] = '\0';                                  /* the string's own NUL, if it came, ends it earlier */
    return true;
}

/* The value-table entry for raw (its len bits), by binary search over the signal's entries. */
static bool value_entry(const can_dbc_t *db, const can_dbc_sig_t *sig, uint64_t raw, uint32_t *text)
{
    const uint64_t bits = sig->len < CAN_DBC_BITS_MAX ? raw & ((1ull << sig->len) - 1u) : raw;
    uint32_t lo = 0u, hi = sig->val_n;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        uint8_t r[CAN_DBC_VAL_SIZE];
        if (!rd(db, db->off_vals + ((uint32_t)sig->val_first + mid) * CAN_DBC_VAL_SIZE, r, sizeof r)) return false;
        const uint64_t at = le32(r + V_RAW);
        if (at == bits) {
            *text = le32(r + V_TEXT);
            return true;
        }
        if (at < bits) lo = mid + 1u;
        else hi = mid;
    }
    return false;
}

/* v rounded half away from zero. |v| < EXACT_MAX (every caller checks): the conversion is in range, v - i exact, and
 * one step either way stays inside int64. */
static int64_t round_half_away(double v)
{
    int64_t i = (int64_t)v;                           /* toward zero */
    const double frac = v - (double)i;
    if (frac >= ROUND_HALF) i++;
    else if (frac <= -ROUND_HALF) i--;
    return i;
}

/* scaled / 10^decimals as text; trim drops trailing zeros of the decimals (and the point when none are left). */
static void fixed_text(int64_t scaled, unsigned decimals, bool trim, char *out)
{
    char rev[24];                                     /* the digits, last first: int64 has 19 */
    unsigned n = 0;
    uint64_t mag = scaled < 0 ? (uint64_t)0 - (uint64_t)scaled : (uint64_t)scaled;
    unsigned dec = decimals;
    if (trim) {
        while (dec > 0u && mag % 10u == 0u) {
            mag /= 10u;
            dec--;
        }
    }
    do {
        rev[n++] = (char)('0' + mag % 10u);
        mag /= 10u;
    } while (mag != 0u || n <= dec);                  /* at least one digit before the point */
    char *p = out;
    if (scaled < 0) *p++ = '-';
    while (n > 0u) {
        if (n == dec && dec > 0u) *p++ = '.';
        *p++ = rev[--n];
    }
    *p = '\0';
}

/* The decimal step the table's float x holds: the fewest decimals d (up to CAN_DBC_DECIMALS_MAX) whose whole number
 * w = x * 10^d, rounded, stores back as the same float. That is the DBC's own decimal as far as a float's 24-bit
 * mantissa keeps it: 0.1 is held as 0.100000001 and 200000.1 as 200000.09375, both read back with one decimal,
 * while 600000.5 is not a whole 600001. False for a finer step (0.03125), one too large to tell (x * 10^d at
 * EXACT_MAX or past it), and a NaN or an infinity. */
static bool held_step(float x, unsigned *d, int64_t *w)
{
    for (unsigned k = 0; k <= CAN_DBC_DECIMALS_MAX; k++) {
        const double s = (double)x * (double)POW10[k];
        if (!(fabs(s) < EXACT_MAX)) return false;     /* a NaN fails here too */
        const int64_t i = round_half_away(s);
        if ((float)((double)i / (double)POW10[k]) == x) {
            *d = k;
            *w = i;
            return true;
        }
    }
    return false;
}

/* raw * factor + offset when both have a decimal step (held_step): in whole units of the last decimal, exactly (0.1
 * times a large raw stays right). False, to take the double path, when they have none or one rescaled to the other's
 * decimals leaves int64. */
static bool step_text(const can_dbc_sig_t *sig, uint64_t raw, char *out)
{
    unsigned df, doff;
    int64_t wf, wo, f, o, scaled;
    if (!held_step(sig->factor, &df, &wf) || !held_step(sig->offset, &doff, &wo)) return false;
    const unsigned d = df > doff ? df : doff;
    if (__builtin_mul_overflow(wf, POW10[d - df], &f) || __builtin_mul_overflow(wo, POW10[d - doff], &o)) return false;
    const bool over = (sig->flags & CAN_DBC_SIG_SIGNED) ? __builtin_mul_overflow((int64_t)raw, f, &scaled)
                                                         : __builtin_mul_overflow(raw, f, &scaled);
    if (over || __builtin_add_overflow(scaled, o, &scaled)
        || scaled >= CAN_DBC_PRINT_MAX * POW10[d] || scaled <= -CAN_DBC_PRINT_MAX * POW10[d])
        strcpy(out, "big");
    else
        fixed_text(scaled, d, false, out);
    return true;
}

/* The value raw * factor + offset as a number's text (no unit). */
static void number_text(const can_dbc_sig_t *sig, uint64_t raw, char *out)
{
    const bool is_float = (sig->flags & CAN_DBC_SIG_FLOAT) != 0u;
    if (!is_float && step_text(sig, raw, out)) return;
    double v;
    if (is_float) {
        const uint32_t bits = (uint32_t)raw;
        float x;
        memcpy(&x, &bits, sizeof x);
        v = (double)x;
    } else {
        v = (sig->flags & CAN_DBC_SIG_SIGNED) ? (double)(int64_t)raw : (double)raw;
    }
    /* two roundings, as dbc_compile.py does them: written as two statements so a compiler that fuses only within one
     * (clang's default) keeps them; the unit's FPU is single precision, so its doubles have no fused multiply-add */
    v *= (double)sig->factor;
    v += (double)sig->offset;
    if (isnan(v)) {
        strcpy(out, "nan");
        return;
    }
    /* checked before rounding (the cast needs it in range) and after (rounding up can reach the limit) */
    const int64_t limit = CAN_DBC_PRINT_MAX * POW10[CAN_DBC_DECIMALS_MAX];
    const double scaled = v * (double)POW10[CAN_DBC_DECIMALS_MAX];
    const int64_t whole = fabs(scaled) < (double)limit ? round_half_away(scaled) : limit;
    if (whole >= limit || whole <= -limit) {
        strcpy(out, "big");
        return;
    }
    fixed_text(whole, CAN_DBC_DECIMALS_MAX, is_float, out);
}

bool can_dbc_value_text(const can_dbc_t *db, const can_dbc_sig_t *sig, uint64_t raw, char *out, uint32_t n)
{
    char text[CAN_DBC_TEXT_MAX], unit[CAN_DBC_NAME_MAX + 1u];
    uint32_t off;
    if (sig->val_n && value_entry(db, sig, raw, &off)) {
        if (!can_dbc_str(db, off, text, sizeof text)) return false;
    } else {
        number_text(sig, raw, text);
        if (!can_dbc_str(db, sig->unit, unit, sizeof unit)) return false;
        if (unit[0]) {
            const size_t k = strlen(text);
            text[k] = ' ';
            memcpy(text + k + 1u, unit, strlen(unit) + 1u);
        }
    }
    const size_t len = strlen(text);
    if (len >= n) return false;
    memcpy(out, text, len + 1u);
    return true;
}
