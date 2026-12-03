/*
 * OpenScope 2C53T - a streaming raw DEFLATE decoder (RFC 1951)
 *
 * The built-in FPGA designs are stored packed (scripts/fs2header.py: raw
 * DEFLATE, no zlib header, a 512-byte window) and unpacked while they are
 * uploaded, a chunk at a time. The packed bytes are all in memory (a const
 * array in flash); the output goes to the caller's buffer in any chunk size,
 * and a match may run across chunks.
 *
 * The caller owns the state (about 1.4 KB, sizeof(inflate_state_t)): the
 * window and the Huffman tables live in it, nothing on the stack beyond a few
 * words, no allocation, no recursion. Malformed input ends in an error after
 * bounded work: every step consumes input bits or produces a byte, and the
 * input and the output are both bounded.
 *
 * Pure C, no RTOS: host-tested by tests/test_inflate.c.
 */
#ifndef INFLATE_H
#define INFLATE_H

#include <stdint.h>

/* The window: the packing's (fs2header.py WINDOW_BITS). A stream packed with
 * a larger window is refused at its first distance past this one. */
#define INFLATE_WINDOW_BITS  9u
#define INFLATE_WINDOW       (1u << INFLATE_WINDOW_BITS)   /* 512 bytes */

#define INFLATE_MAX_BITS     15u    /* RFC 1951 3.2.2: no code is longer than 15 bits */
#define INFLATE_MAX_LCODES   286u   /* 3.2.5: literal/length symbols 0..285 */
#define INFLATE_MAX_DCODES   30u    /* 3.2.5: distance symbols 0..29 */
#define INFLATE_FIX_LCODES   288u   /* 3.2.6: the fixed code lists 288 (286 and 287 never occur) */
#define INFLATE_CL_CODES     19u    /* 3.2.7: code length symbols 0..18 */

/* Errors: inflate_read returns one, and every later call returns it again. */
typedef enum {
    INFLATE_ERR_INPUT      = -1,   /* the packed bytes ended inside a block */
    INFLATE_ERR_BLOCK_TYPE = -2,   /* block type 3, reserved (3.2.3) */
    INFLATE_ERR_STORED_LEN = -3,   /* a stored block whose NLEN is not LEN's complement (3.2.4) */
    INFLATE_ERR_CODES      = -4,   /* a bad code set (over-subscribed, incomplete where not allowed, a repeat
                                    * with nothing to repeat or past the end, no end-of-block code), or a code
                                    * or symbol that is not in it */
    INFLATE_ERR_DIST       = -5,   /* a distance past the window or before the first byte */
    INFLATE_ERR_OUTPUT     = -6,   /* more output than the declared length */
    INFLATE_ERR_SHORT      = -7,   /* the stream ended before the declared length */
} inflate_err_t;

typedef struct {
    const uint8_t *src;          /* the packed bytes */
    uint32_t       src_len;
    uint32_t       in_pos;       /* next packed byte */
    uint32_t       bitbuf;       /* bits read and not used, first bit lowest (3.1.1) */
    uint32_t       bitcnt;
    uint32_t       out_len;      /* declared length of the output */
    uint32_t       out_total;    /* bytes produced so far */
    uint16_t       wpos;         /* next window slot */
    uint16_t       match_left;   /* bytes of a match still to copy */
    uint16_t       match_dist;
    uint16_t       stored_left;  /* bytes of a stored block still to copy */
    uint8_t        mode;         /* inflate.c: a block header next, in a stored block, in a Huffman block, done */
    uint8_t        final;        /* the block being read is the last */
    int8_t         err;          /* 0, or the inflate_err_t that stopped it */
    uint16_t       lcount[INFLATE_MAX_BITS + 1u];   /* literal/length code: codes per length */
    uint16_t       lsym[INFLATE_FIX_LCODES];        /*   and its symbols in code order */
    uint16_t       dcount[INFLATE_MAX_BITS + 1u];   /* distance code (the code length code while a header is read) */
    uint16_t       dsym[INFLATE_MAX_DCODES];
    uint8_t        lengths[(INFLATE_FIX_LCODES + INFLATE_MAX_DCODES + 1u) / 2u];   /* code lengths, 4 bits each */
    uint8_t        window[INFLATE_WINDOW];          /* the last bytes produced, for matches */
} inflate_state_t;

/* Start (or restart) decoding src_len packed bytes that unpack to out_len bytes. */
void inflate_init(inflate_state_t *st, const uint8_t *src, uint32_t src_len, uint32_t out_len);

/* Up to n more bytes into out: returns the count, which is n until the declared length is reached, or an
 * inflate_err_t. The call that reaches the declared length also reads the stream to its end, so trailing output
 * is caught there (INFLATE_ERR_OUTPUT). */
int32_t inflate_read(inflate_state_t *st, uint8_t *out, uint32_t n);

#endif /* INFLATE_H */
