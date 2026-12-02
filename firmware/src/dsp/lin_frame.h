/* A LIN frame (ISO 17987 / LIN 2.x) from the bus core's UART records: the UART decodes LIN's bytes as they are (8N1);
 * the break is a UART record of its own (byte 0, framing error and break flags: the bus core's bench, lin_19200), so
 * a frame is a break, then the sync byte 0x55, the protected identifier (6-bit ID and two parity bits), the response's
 * data and its checksum: the last byte. The checksum is the enhanced one (over the PID and the data) or, for the
 * diagnostic IDs and LIN 1.x nodes, the classic one (over the data): either is taken, and which one said. Without a
 * response (a header only: no node answered) the frame has no data. Pure, host tested (tests/test_lin_frame.c, the
 * bus core bench's LIN frame in tests/bus_line_fixture.h). */
#ifndef LIN_FRAME_H
#define LIN_FRAME_H

#include <stdbool.h>
#include <stdint.h>
#include "bus_wave.h"
#include "bus_band.h"

#define LIN_SYNC           0x55u
#define LIN_ID_BITS        6u
#define LIN_DATA_MAX       8u
#define LIN_ID_DIAG_MASTER 0x3Cu     /* the diagnostic frames: classic checksum always (ISO 17987-3) */
#define LIN_ID_DIAG_SLAVE  0x3Du

typedef enum { LIN_CK_NONE = 0, LIN_CK_ENHANCED, LIN_CK_CLASSIC, LIN_CK_BAD } lin_ck_t;

typedef struct {
    bool     brk;                 /* it began with a break */
    bool     sync_ok;             /* the byte after it was 0x55 */
    bool     has_pid;
    uint8_t  pid, id;             /* the protected identifier and its ID */
    bool     pid_ok;              /* its parity bits right */
    uint8_t  ndata;
    uint8_t  data[LIN_DATA_MAX];
    bool     has_ck;
    uint8_t  ck;
    uint8_t  ck_kind;             /* lin_ck_t */
    bool     uart_err;            /* a byte after the break with a framing or parity error */
    bool     cut_start;           /* no break: the frame began before the records the waveform keeps */
    bool     open_end;            /* its last byte is the waveform's last record and a frame's longest time has not
                                     passed by the newest sample: more of it may have come after (unless its last
                                     byte is its checksum) */
} lin_frame_t;

/* The PID of a 6-bit ID: P0 = ID0^ID1^ID2^ID4, P1 = !(ID1^ID3^ID4^ID5). */
uint8_t lin_pid(uint8_t id);
/* The checksum: the inverted 8-bit sum with carry of seed and data (seed: the PID for the enhanced one, 0 classic). */
uint8_t lin_checksum(uint8_t seed, const uint8_t *data, uint8_t n);
/* The frame in records rec[first..last] (a unit: bus_units.h). One cut at either end of the waveform is not judged
 * there: without its start no sync, PID or checksum is read; without its end, no response is not a fault. */
void lin_frame_of(const bus_wave_t *w, uint8_t first, uint8_t last, lin_frame_t *out);
/* ... as a row: "ID 21 [4] 01 02 03 04 ck ok", "ID 05 no response", "ck BAD", "PID parity!", "no sync", "cut: 37 38",
 * "ID 21 ..." (its end cut) */
bool lin_frame_bad(const lin_frame_t *f);
void lin_frame_text(const lin_frame_t *f, char *out, unsigned n);
/* ... on the band (lv: its converter's levels): the break, "sync", "ID 21", the data, "ck"; the first fault (sync, PID
 * parity, checksum) marked at its byte. */
void lin_band(const bus_wave_t *w, const uint8_t *lv, uint8_t first, uint8_t last, bus_band_t *out);

#endif
