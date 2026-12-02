/*
 * OpenScope 2C53T - a CAN database (DBC) on the unit: the table that names the signals in received CAN frames
 *
 * The computer compiles a DBC file into a compact table (scripts/dbc_compile.py) and uploads it into the external
 * flash. The table stays there (a car's database runs to ~200 KB, more than the RAM can spare): every read goes
 * through a reader callback, a few bytes at a time (the header once at open, then one record per call), so the
 * screen can ask for the rows it shows. Every offset and length read from the table is checked against the table's
 * own length; the whole table's integrity is the store's CRC.
 *
 * The table, little-endian, offsets from its start:
 *   Header, 40 B:
 *     0 u32 magic "ODB1" (CAN_DBC_MAGIC)     4 u16 version (CAN_DBC_VERSION)   6 u16 n_msgs     8 u32 n_sigs
 *    12 u32 off_msgs (n_msgs Msg records, sorted ascending by (extended, id))
 *    16 u32 off_sigs (n_sigs Sig records; a message's signals are contiguous)
 *    20 u32 off_vals (n_vals Val records; a signal's value-table entries contiguous, sorted by raw value)
 *    24 u32 n_vals   28 u32 off_strs (NUL-terminated UTF-8 strings)   32 u32 len_strs   36 u32 reserved 0
 *   Msg, 16 B: u32 id (11 or 29 bits); u32 name (string offset, from off_strs); u16 first_sig; u16 n_sigs; u8 dlc;
 *     u8 flags (CAN_DBC_MSG_EXT); u8 mux (index within the message's signals of its multiplexor, CAN_DBC_MUX_NONE
 *     none); u8 reserved 0.
 *   Sig, 32 B: u32 name; u32 unit ("" allowed); f32 factor; f32 offset; u16 start (the DBC start bit as written);
 *     u8 len (1..64); u8 flags (CAN_DBC_SIG_*); u16 mux_val (N of "mN"); u16 val_first; u16 val_n (0: no value
 *     table); u16 reserved 0; u32 reserved 0.
 *   Val, 8 B: u32 raw (the raw value's unsigned bits, len bits); u32 text (string offset).
 * Names, units and texts are at most CAN_DBC_NAME_MAX bytes (the compiler cuts longer ones, with a warning).
 *
 * Bits are numbered as in DBC files (and cantools): bit b is bit b % 8 of byte b / 8. An Intel ("@1") signal's start
 * is its least significant bit, its bits go up from there; a Motorola ("@0") signal's start is its most significant
 * bit, its bits go down within a byte and on to bit 7 of the next byte.
 *
 * Pure, host tested (tests/test_can_dbc.c, against values cantools decodes from tests/fixtures/can_dbc_test.dbc).
 */
#ifndef CAN_DBC_H
#define CAN_DBC_H

#include <stdbool.h>
#include <stdint.h>

#define CAN_DBC_MAGIC        0x3142444Fu  /* "ODB1" as a little-endian u32 */
#define CAN_DBC_VERSION      1u
#define CAN_DBC_HDR_SIZE     40u
#define CAN_DBC_MSG_SIZE     16u
#define CAN_DBC_SIG_SIZE     32u
#define CAN_DBC_VAL_SIZE     8u

#define CAN_DBC_MSG_EXT      0x01u        /* Msg flags: an extended (29-bit) ID */
#define CAN_DBC_MUX_NONE     0xFFu        /* Msg mux: the message is not multiplexed */

#define CAN_DBC_SIG_BIG_ENDIAN 0x01u      /* Motorola byte order, "@0" */
#define CAN_DBC_SIG_SIGNED   0x02u        /* "-": two's complement */
#define CAN_DBC_SIG_FLOAT    0x04u        /* an IEEE single (SIG_VALTYPE_ 1, len 32) */
#define CAN_DBC_SIG_MUXER    0x08u        /* the message's multiplexor, "M" */
#define CAN_DBC_SIG_MUXED    0x10u        /* present only when the multiplexor reads mux_val, "mN" */

#define CAN_DBC_DATA_MAX     8u           /* data bytes of a classic CAN frame: the table holds no CAN FD message */
#define CAN_DBC_BITS_MAX     64u          /* ... their bits: the longest signal */
#define CAN_DBC_NAME_MAX     31u          /* bytes of a name, unit or value text: what a row of the screen holds */
#define CAN_DBC_DECIMALS_MAX 4u           /* decimals of a value: a factor's step down to 0.0001 is shown whole */
#define CAN_DBC_PRINT_DIGITS 9u           /* digits before the point at most ... */
#define CAN_DBC_PRINT_MAX    1000000000LL /* ... so from 10^CAN_DBC_PRINT_DIGITS on a value reads "big" */
/* A value's text: sign, digits, point, decimals, a space, the unit, NUL. */
#define CAN_DBC_TEXT_MAX     (1u + CAN_DBC_PRINT_DIGITS + 1u + CAN_DBC_DECIMALS_MAX + 1u + CAN_DBC_NAME_MAX + 1u)

/* Reads len bytes at off from the table's start into buf; false when it cannot. */
typedef bool (*can_dbc_read_fn)(void *ctx, uint32_t off, void *buf, uint32_t len);

typedef struct {
    can_dbc_read_fn rd;
    void    *ctx;
    uint32_t len;                         /* the table's bytes */
    uint32_t n_msgs, n_sigs, n_vals;
    uint32_t off_msgs, off_sigs, off_vals, off_strs, len_strs;
} can_dbc_t;

typedef struct {
    uint32_t key;                         /* as can_catalog.h's: CAN_KEY_IDE | id */
    uint32_t name;                        /* string offset */
    uint16_t first_sig, n_sigs;
    uint8_t  dlc;
    uint8_t  mux;                         /* the multiplexor's index within the message's signals, CAN_DBC_MUX_NONE */
} can_dbc_msg_t;

typedef struct {
    uint32_t name, unit;                  /* string offsets */
    float    factor, offset;
    uint16_t start;                       /* the DBC start bit */
    uint8_t  len;                         /* 1..64 */
    uint8_t  flags;                       /* CAN_DBC_SIG_* */
    uint16_t mux_val;
    uint16_t val_first, val_n;
} can_dbc_sig_t;

/* Reads the header and checks it: the magic and version, every array and the string area inside blob_len. False,
 * and *why (when not NULL) says what was wrong, otherwise. */
bool can_dbc_open(can_dbc_t *db, can_dbc_read_fn rd, void *ctx, uint32_t blob_len, const char **why);

/* The i-th message (in (extended, id) order); false past the end or for a record that does not hold together. */
bool can_dbc_msg(const can_dbc_t *db, uint32_t i, can_dbc_msg_t *msg);
/* The message of a can_catalog key (CAN_KEY_IDE | id), by binary search. */
bool can_dbc_find(const can_dbc_t *db, uint32_t key, can_dbc_msg_t *msg);
/* The i-th signal of a message. */
bool can_dbc_sig(const can_dbc_t *db, const can_dbc_msg_t *msg, uint32_t i, can_dbc_sig_t *sig);

/* The signal's raw value from a frame's data: its bits, sign-extended to 64 when the signal is signed (a float
 * signal: its 32 bits in the low half). False when its bits are not all inside the ndata bytes. */
bool can_dbc_raw(const can_dbc_sig_t *sig, const uint8_t *data, uint32_t ndata, uint64_t *raw);
/* False for a multiplexed signal whose multiplexor reads another value in this frame (or cannot be read). */
bool can_dbc_active(const can_dbc_t *db, const can_dbc_msg_t *msg, const can_dbc_sig_t *sig,
                    const uint8_t *data, uint32_t ndata);
/* The signal's bits as a byte mask over the frame's data (bit b of mask[b / 8]); false when a bit lies past the
 * frame's 8 bytes. */
bool can_dbc_mask(const can_dbc_sig_t *sig, uint8_t mask[CAN_DBC_DATA_MAX]);

/* The value as text: the value table's text when raw is in it, else raw * factor + offset with as many decimals as
 * the factor's and offset's decimal step needs, as far as their floats hold it (200000.1 is held as 200000.09375 and
 * still reads one decimal; 12345.67891 reads back as 12345.679, the compiler warns), exactly; CAN_DBC_DECIMALS_MAX
 * for a finer step (a float signal: up to that many, the trailing zeros dropped), rounded half away from zero, then a space and the unit when it has one. "big" from
 * CAN_DBC_PRINT_MAX on, "nan" for a float signal that is not a number. False when it does not fit n bytes
 * (CAN_DBC_TEXT_MAX always does) or the table cannot be read. */
bool can_dbc_value_text(const can_dbc_t *db, const can_dbc_sig_t *sig, uint64_t raw, char *out, uint32_t n);
/* A string of the table (a name, a unit), copied into out and cut to n - 1 bytes; false for an offset outside the
 * string area or a read that failed. */
bool can_dbc_str(const can_dbc_t *db, uint32_t off, char *out, uint32_t n);

#endif
