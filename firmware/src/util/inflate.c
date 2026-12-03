/*
 * OpenScope 2C53T - a streaming raw DEFLATE decoder: see inflate.h.
 *
 * Huffman codes are decoded bit by bit against each length's count (canonical
 * codes, RFC 1951 3.2.2): small tables, no lookup table to build. Slower than a
 * table decoder; the upload around it runs at bit-bang speed.
 */
#include "inflate.h"

#include <stdbool.h>
#include <stddef.h>

enum { MODE_HEADER = 0, MODE_STORED, MODE_HUFF, MODE_DONE };

#define WINDOW_MASK      (INFLATE_WINDOW - 1u)
#define BFINAL_BITS      1u      /* 3.2.3: a block header's fields */
#define BTYPE_BITS       2u
#define BTYPE_STORED     0u      /*        BTYPE values */
#define BTYPE_FIXED      1u
#define BTYPE_DYNAMIC    2u
#define SYM_END_OF_BLOCK 256u    /* 3.2.5 */
#define SYM_FIRST_LENGTH 257u
#define STORED_HDR_BYTES 4u      /* 3.2.4: LEN and NLEN, two bytes each, little end first */
#define CL_REPEAT_PREV   16u     /* 3.2.7: copy the previous length 3..6 times (2 extra bits) */
#define CL_PREV_MIN      3u
#define CL_PREV_BITS     2u
#define CL_REPEAT_ZERO   17u     /*        a zero length 3..10 times (3 extra bits) */
#define CL_ZERO_MIN      3u
#define CL_ZERO_BITS     3u
#define CL_REPEAT_ZERO_L 18u     /*        a zero length 11..138 times (7 extra bits) */
#define CL_ZERO_L_MIN    11u
#define CL_ZERO_L_BITS   7u
#define HLIT_BITS        5u      /* 3.2.7: HLIT + 257 literal/length codes */
#define HLIT_BASE        257u
#define HDIST_BITS       5u      /*        HDIST + 1 distance codes */
#define HDIST_BASE       1u
#define HCLEN_BITS       4u      /*        HCLEN + 4 code length codes */
#define HCLEN_BASE       4u
#define CL_LEN_BITS      3u      /*        each code length code's length */
#define STORED_LEN_MASK  0xFFFFu /* 3.2.4: LEN and NLEN are 16 bits */
#define BYTE_BITS        8u
#define CODE_STEP_BITS   1u      /* decode reads a code one bit at a time */
#define NIBBLE_BITS      4u      /* lengths[] holds a code length (0..15) in each half byte */
#define NIBBLE_MASK      0x0Fu
#define FIX_DIST_LEN     5u      /* 3.2.6: every fixed distance code is 5 bits */

/* 3.2.5: base length and extra bits of length symbols 257..285, base distance and extra bits of distance
 * symbols 0..29. */
static const uint16_t len_base[] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                     35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t  len_extra[] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                      3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t dist_base[] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                      257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289,
                                      16385, 24577 };
static const uint8_t  dist_extra[] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                       7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
/* 3.2.7: the order in which the code length code's lengths are sent */
static const uint8_t  cl_order[INFLATE_CL_CODES] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2,
                                                     14, 1, 15 };
_Static_assert(sizeof len_base / sizeof len_base[0] == INFLATE_MAX_LCODES - SYM_FIRST_LENGTH, "29 length symbols");
_Static_assert(sizeof dist_base / sizeof dist_base[0] == INFLATE_MAX_DCODES, "30 distance symbols");
_Static_assert(INFLATE_CL_CODES <= INFLATE_MAX_DCODES, "the code length code is built in the distance table");
_Static_assert(INFLATE_WINDOW <= UINT16_MAX, "window positions and distances are 16-bit");

static int32_t fail(inflate_state_t *s, inflate_err_t e)
{
    if (s->err == 0) s->err = (int8_t)e;
    return s->err;
}

/* need (at most 16) bits, first bit lowest; past the input: 0 and INFLATE_ERR_INPUT. */
static uint32_t bits(inflate_state_t *s, uint32_t need)
{
    while (s->bitcnt < need) {
        if (s->in_pos >= s->src_len) { (void)fail(s, INFLATE_ERR_INPUT); return 0u; }
        s->bitbuf |= (uint32_t)s->src[s->in_pos++] << s->bitcnt;
        s->bitcnt += BYTE_BITS;
    }
    const uint32_t v = s->bitbuf & ((1u << need) - 1u);
    s->bitbuf >>= need;
    s->bitcnt -= need;
    return v;
}

static uint32_t len_get(const inflate_state_t *s, uint32_t i)
{
    return (s->lengths[i >> 1] >> ((i & 1u) * NIBBLE_BITS)) & NIBBLE_MASK;
}

static void len_set(inflate_state_t *s, uint32_t i, uint32_t len)
{
    const uint32_t sh = (i & 1u) * NIBBLE_BITS;
    s->lengths[i >> 1] = (uint8_t)((s->lengths[i >> 1] & ~(NIBBLE_MASK << sh)) | (len << sh));
}

/* A canonical code (3.2.2) from lengths[first .. first+n): codes per length and the symbols in code order.
 * Returns 0 complete (or no codes at all), > 0 incomplete, < 0 over-subscribed. */
static int32_t construct(const inflate_state_t *s, uint16_t *count, uint16_t *symbol, uint32_t first, uint32_t n)
{
    uint16_t offs[INFLATE_MAX_BITS + 1u];
    for (uint32_t len = 0; len <= INFLATE_MAX_BITS; len++) count[len] = 0;
    for (uint32_t i = 0; i < n; i++) count[len_get(s, first + i)]++;
    if (count[0] == n) return 0;
    int32_t left = 1;                             /* codes of the current length still free */
    for (uint32_t len = 1; len <= INFLATE_MAX_BITS; len++) {
        left = left * 2 - count[len];
        if (left < 0) return left;
    }
    offs[1] = 0;
    for (uint32_t len = 1; len < INFLATE_MAX_BITS; len++) offs[len + 1u] = (uint16_t)(offs[len] + count[len]);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t len = len_get(s, first + i);
        if (len) symbol[offs[len]++] = (uint16_t)i;
    }
    return left;
}

/* One symbol of a code, a bit at a time; -1 for a code the set does not have (or past the input). */
static int32_t decode(inflate_state_t *s, const uint16_t *count, const uint16_t *symbol)
{
    int32_t code = 0, first = 0, index = 0;
    for (uint32_t len = 1; len <= INFLATE_MAX_BITS; len++) {
        code |= (int32_t)bits(s, CODE_STEP_BITS);
        if (s->err) return -1;
        const int32_t c = count[len];
        if (code - c < first) return symbol[index + (code - first)];
        index += c;
        first = (first + c) << 1;
        code <<= 1;
    }
    return -1;
}

/* 3.2.6: the fixed codes. */
static void fixed_codes(inflate_state_t *s)
{
    static const struct { uint16_t end; uint8_t len; } runs[] = {   /* symbols below end have len bits */
        { 144, 8 }, { 256, 9 }, { 280, 7 }, { INFLATE_FIX_LCODES, 8 } };
    uint32_t sym = 0;
    for (uint32_t r = 0; r < sizeof runs / sizeof runs[0]; r++)
        for (; sym < runs[r].end; sym++) len_set(s, sym, runs[r].len);
    for (uint32_t d = 0; d < INFLATE_MAX_DCODES; d++) len_set(s, INFLATE_FIX_LCODES + d, FIX_DIST_LEN);
    (void)construct(s, s->lcount, s->lsym, 0, INFLATE_FIX_LCODES);
    (void)construct(s, s->dcount, s->dsym, INFLATE_FIX_LCODES, INFLATE_MAX_DCODES);   /* 30 of 32: incomplete */
}

/* 3.2.7: a dynamic block's codes. */
static void dynamic_codes(inflate_state_t *s)
{
    const uint32_t nlen  = bits(s, HLIT_BITS) + HLIT_BASE;
    const uint32_t ndist = bits(s, HDIST_BITS) + HDIST_BASE;
    const uint32_t ncode = bits(s, HCLEN_BITS) + HCLEN_BASE;
    if (s->err) return;
    if (nlen > INFLATE_MAX_LCODES || ndist > INFLATE_MAX_DCODES) { (void)fail(s, INFLATE_ERR_CODES); return; }

    for (uint32_t i = 0; i < INFLATE_CL_CODES; i++) len_set(s, cl_order[i], i < ncode ? bits(s, CL_LEN_BITS) : 0u);
    if (s->err) return;
    /* the code length code must be complete */
    if (construct(s, s->dcount, s->dsym, 0, INFLATE_CL_CODES) != 0) { (void)fail(s, INFLATE_ERR_CODES); return; }

    for (uint32_t i = 0; i < nlen + ndist;) {
        const int32_t sym = decode(s, s->dcount, s->dsym);
        if (s->err) return;
        if (sym < 0) { (void)fail(s, INFLATE_ERR_CODES); return; }
        if (sym < (int32_t)CL_REPEAT_PREV) { len_set(s, i++, (uint32_t)sym); continue; }
        uint32_t len = 0, rep;
        if (sym == (int32_t)CL_REPEAT_PREV) {
            if (i == 0) { (void)fail(s, INFLATE_ERR_CODES); return; }
            len = len_get(s, i - 1u);
            rep = CL_PREV_MIN + bits(s, CL_PREV_BITS);
        } else if (sym == (int32_t)CL_REPEAT_ZERO) {
            rep = CL_ZERO_MIN + bits(s, CL_ZERO_BITS);
        } else {
            rep = CL_ZERO_L_MIN + bits(s, CL_ZERO_L_BITS);
        }
        if (s->err) return;
        if (i + rep > nlen + ndist) { (void)fail(s, INFLATE_ERR_CODES); return; }
        while (rep--) len_set(s, i++, len);
    }
    if (len_get(s, SYM_END_OF_BLOCK) == 0) { (void)fail(s, INFLATE_ERR_CODES); return; }

    /* Incomplete codes only as one code of one bit (zlib's single distance code); none at all is fine for the
     * distances (a block of literals only). */
    int32_t e = construct(s, s->lcount, s->lsym, 0, nlen);
    if (e < 0 || (e > 0 && nlen != (uint32_t)s->lcount[0] + s->lcount[1])) { (void)fail(s, INFLATE_ERR_CODES); return; }
    e = construct(s, s->dcount, s->dsym, nlen, ndist);
    if (e < 0 || (e > 0 && ndist != (uint32_t)s->dcount[0] + s->dcount[1])) { (void)fail(s, INFLATE_ERR_CODES); return; }
}

/* 3.2.3: a block header, and a stored block's length or a Huffman block's codes. */
static void block_header(inflate_state_t *s)
{
    s->final = (uint8_t)bits(s, BFINAL_BITS);
    const uint32_t type = bits(s, BTYPE_BITS);
    if (s->err) return;
    if (type == BTYPE_STORED) {
        s->bitbuf = 0;                             /* to the byte boundary: fewer than BYTE_BITS are held */
        s->bitcnt = 0;
        if (s->src_len - s->in_pos < STORED_HDR_BYTES) { (void)fail(s, INFLATE_ERR_INPUT); return; }
        const uint8_t *p = s->src + s->in_pos;
        const uint32_t len  = (uint32_t)p[0] | ((uint32_t)p[1] << BYTE_BITS);
        const uint32_t nlen = (uint32_t)p[2] | ((uint32_t)p[3] << BYTE_BITS);
        s->in_pos += STORED_HDR_BYTES;
        if (len != (~nlen & STORED_LEN_MASK)) { (void)fail(s, INFLATE_ERR_STORED_LEN); return; }
        s->stored_left = (uint16_t)len;
        s->mode = MODE_STORED;
    } else if (type == BTYPE_FIXED) {
        fixed_codes(s);
        s->mode = MODE_HUFF;
    } else if (type == BTYPE_DYNAMIC) {
        dynamic_codes(s);
        s->mode = MODE_HUFF;
    } else {
        (void)fail(s, INFLATE_ERR_BLOCK_TYPE);
    }
}

static void block_end(inflate_state_t *s)
{
    s->mode = s->final ? MODE_DONE : MODE_HEADER;
}

static void put(inflate_state_t *s, uint8_t *out, uint32_t *got, uint8_t b)
{
    out[(*got)++] = b;
    s->window[s->wpos] = b;
    s->wpos = (uint16_t)((s->wpos + 1u) & WINDOW_MASK);
    s->out_total++;
}

void inflate_init(inflate_state_t *st, const uint8_t *src, uint32_t src_len, uint32_t out_len)
{
    st->src = src;
    st->src_len = src_len;
    st->in_pos = 0;
    st->bitbuf = 0;
    st->bitcnt = 0;
    st->out_len = out_len;
    st->out_total = 0;
    st->wpos = 0;
    st->match_left = 0;
    st->match_dist = 0;
    st->stored_left = 0;
    st->mode = MODE_HEADER;
    st->final = 0;
    st->err = 0;
}

int32_t inflate_read(inflate_state_t *s, uint8_t *out, uint32_t n)
{
    if (s->err) return s->err;
    if (n > s->out_len - s->out_total) n = s->out_len - s->out_total;
    uint32_t got = 0;
    for (;;) {
        if (s->err) return s->err;
        if (s->mode == MODE_DONE)
            return s->out_total == s->out_len ? (int32_t)got : fail(s, INFLATE_ERR_SHORT);
        /* With the buffer full: pause, or at the declared length read on to the stream's end, where any
         * further byte is an error. */
        const bool room = got < n;
        if (!room && s->out_total != s->out_len) return (int32_t)got;

        if (s->match_left) {
            if (!room) return fail(s, INFLATE_ERR_OUTPUT);
            do {
                put(s, out, &got, s->window[(s->wpos + INFLATE_WINDOW - s->match_dist) & WINDOW_MASK]);
            } while (--s->match_left && got < n);
            continue;
        }
        if (s->mode == MODE_HEADER) { block_header(s); continue; }
        if (s->mode == MODE_STORED) {
            if (s->stored_left == 0) { block_end(s); continue; }
            if (!room) return fail(s, INFLATE_ERR_OUTPUT);
            if (s->in_pos >= s->src_len) return fail(s, INFLATE_ERR_INPUT);
            put(s, out, &got, s->src[s->in_pos++]);
            s->stored_left--;
            continue;
        }

        /* MODE_HUFF */
        const int32_t sym = decode(s, s->lcount, s->lsym);
        if (s->err) continue;
        if (sym < 0) return fail(s, INFLATE_ERR_CODES);
        if (sym < (int32_t)SYM_END_OF_BLOCK) {
            if (!room) return fail(s, INFLATE_ERR_OUTPUT);
            put(s, out, &got, (uint8_t)sym);
            continue;
        }
        if (sym == (int32_t)SYM_END_OF_BLOCK) { block_end(s); continue; }
        const uint32_t li = (uint32_t)sym - SYM_FIRST_LENGTH;
        if (li >= sizeof len_base / sizeof len_base[0]) return fail(s, INFLATE_ERR_CODES);   /* 286, 287 */
        const uint32_t len = len_base[li] + bits(s, len_extra[li]);
        const int32_t dsym = decode(s, s->dcount, s->dsym);
        if (s->err) continue;
        if (dsym < 0) return fail(s, INFLATE_ERR_CODES);
        const uint32_t dist = dist_base[dsym] + bits(s, dist_extra[dsym]);
        if (s->err) continue;
        if (dist > INFLATE_WINDOW || dist > s->out_total) return fail(s, INFLATE_ERR_DIST);
        s->match_left = (uint16_t)len;
        s->match_dist = (uint16_t)dist;
    }
}
