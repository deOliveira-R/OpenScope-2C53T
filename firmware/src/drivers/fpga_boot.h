/*
 * OpenScope 2C53T - FPGA design upload (fpga_boot.c)
 *
 * The FPGA holds no design of its own that we use: at every boot the firmware
 * uploads the capture core through the FPGA's configuration port, on the SPI3
 * pins driven as plain GPIO. The design comes from the FPGA core store in the
 * external flash (util/fpga_cores.h) when an entry of it carries the boot
 * flag, else from the image itself (fpga_builtin_cores.h, unpacked while it is
 * sent).
 */
#ifndef FPGA_BOOT_H
#define FPGA_BOOT_H

#include <stdint.h>
#include <stdbool.h>
#include "../dsp/core_ident.h"   /* CORE_IDENT_REPLY_LEN */
#include "../dsp/bus_ident.h"    /* BUS_IDENT_EXT_LEN */
#include "fpga_builtin_cores.h"  /* fpga_builtin_core_t, fpga_builtin_src_t */

/* E2 bytes read after a load: the capture core's and the bus core's nine, a family core's extension after them */
#define FPGA_IDENT_READ_LEN  BUS_IDENT_EXT_LEN

/* Upload the built-in capture core: takes PB3..PB6 as GPIO for the
 * configuration commands and the design, then gives PB3..PB5 back to SPI3.
 * Returns the last byte of the configuration STATUS register read after the
 * upload and stores all four in fboot.cfg_status_reg[]; 0 when nothing was
 * sent (fboot.upload_result says why). */
uint8_t fpga_bitbang_upload_capture(void);

/* A built-in core's source for one upload: the decoder's memory (about 1.4 KB) from the heap, or NULL when the
 * heap has no block that large (nothing allocated then; never the fatal malloc-failed hook). Every upload opens
 * before it starts and closes after it, however it ended. */
fpga_builtin_src_t *fpga_builtin_open(const fpga_builtin_core_t *core);
void fpga_builtin_close(fpga_builtin_src_t *src);

/* The configuration STATUS register (0x41) as read after the last upload,
 * first byte clocked in the top byte, and its DONE bit (the design started). */
uint32_t fpga_cfg_status(void);
#define GOWIN_STATUS_DONE_BIT  13u

/* How the last design upload ended (fboot.upload_result, shown by `status`). */
typedef enum {
    FPGA_UPLOAD_NOT_RUN = 0,     /* no upload was attempted since boot */
    FPGA_UPLOAD_SENT,            /* every byte of the design was sent */
    FPGA_UPLOAD_NOT_EMPTY,       /* nothing sent: the FPGA did not answer its IDCODE, so it runs a design */
    FPGA_UPLOAD_SOURCE_FAILED,   /* the design's source stopped part-way: the FPGA is empty */
    FPGA_UPLOAD_NO_MEMORY,       /* nothing sent: no memory to unpack the built-in core */
} fpga_upload_result_t;

/* The upload asks its source for the design this many bytes at a time. */
#define FPGA_UPLOAD_CHUNK  256u

/* Reload while running: switch the FPGA's supply off and on with PC6, then
 * upload the `len` bytes that fn supplies (a stored core: fcore_payload; a
 * built-in one: fpga_reload_builtin). fn fills buf with n bytes of the design
 * at offset off, asked in order from 0, once; false aborts. It holds SPI3
 * (fpga_acq_pause) for the whole load: the acquisition task is parked from
 * before the supply goes off until the new design has identified itself. */
typedef bool (*fpga_payload_fn)(void *ctx, uint32_t off, uint8_t *buf, uint32_t n);
typedef enum {
    FPGA_RELOAD_OK = 0,        /* design loaded, DONE set                          */
    FPGA_RELOAD_NOT_EMPTY,     /* the FPGA did not power down; nothing was sent    */
    FPGA_RELOAD_SRC_FAIL,      /* the source failed mid-upload; the FPGA is empty  */
    FPGA_RELOAD_NOT_DONE,      /* upload sent, DONE not set; the FPGA is empty     */
    FPGA_RELOAD_BAD_ARG,
    FPGA_RELOAD_UNSUPPORTED,   /* this build's upload variant cannot check         */
    FPGA_RELOAD_NO_MEMORY,     /* no memory to unpack a built-in core; nothing touched, the design in stays */
    FPGA_RELOAD_BUSY,          /* SPI3 not given (another task held it, or the acquisition task did not park);
                                  nothing touched, the design in stays */
} fpga_reload_status_t;
typedef struct {
    uint32_t idcode_before;    /* configuration port answer before the upload */
    uint32_t status;           /* STATUS (0x41) after the upload              */
    uint32_t sent;             /* payload bytes sent                          */
} fpga_reload_report_t;
#define FPGA_RELOAD_OFF_MS  1000u   /* PC6 low; measured on unit #2 to empty the FPGA */
#define FPGA_RELOAD_ON_MS    200u   /* supply back before the first configuration command */
#define FPGA_ARM_WRITE_GAP_MS 2u    /* between two control frames after a load (the gap the arm writes always had) */
fpga_reload_status_t fpga_reload(fpga_payload_fn fn, void *ctx, uint32_t len,
                                 fpga_reload_report_t *rep);
/* fpga_reload of the built-in core of that family (an fcore_family_t), its source opened before the FPGA's supply
 * goes off and closed after. */
fpga_reload_status_t fpga_reload_builtin(uint8_t family, fpga_reload_report_t *rep);

/* Which of our cores the FPGA holds, from its answer to E2 after the last upload (the bit-bang upload, at
 * boot and in fpga_reload): the acquisition reads a capture core (fpga_acq.c), the bus driver a bus core
 * (fpga_bus.c); anything else (an empty part, a design that is not ours, an incomplete core) is neither.
 * NONE from before a load touches the FPGA (fpga_core_forget) until the new design has identified itself. */
typedef enum { FPGA_CORE_NONE = 0, FPGA_CORE_CAPTURE, FPGA_CORE_BUS, FPGA_CORE_KINDS } fpga_core_kind_t;
fpga_core_kind_t fpga_core_kind(void);
/* No design is known from here on: its identity, the capture core's flags and the kind are cleared. A load
 * calls it before it touches the FPGA (the supply, the configuration port); E2 after the upload tells again. */
void fpga_core_forget(void);

/* Chip select low for a command frame of the core of kind `of` (the acquisition's: CAPTURE; the bus
 * driver's: BUS). A frame opened while the design in the FPGA is not of that kind is counted
 * (fpga_frames_misdirected, `fpga core`): the count must stay 0. */
void fpga_frame_open(fpga_core_kind_t of);
uint32_t fpga_frames_misdirected(fpga_core_kind_t of);

/* Name of the stored core the boot upload sent, or NULL when it sent the
 * built-in capture core. */
const char *fpga_boot_design(void);
/* What the boot found on the FPGA: 0 empty (cold boot), 1 a running design, removed
 * through PC6 and replaced, 2 a running design that stayed (nothing uploaded). */
uint8_t fpga_boot_live(void);

/* Give the SPI3 pins up (PB3, PB5, PB6 to inputs) so that a programmer on the
 * board's test pads can drive the FPGA's configuration port, and take them
 * back. While released, fboot.bus_released is set and the acquisition task
 * stays off the bus. Toolkit use. */
void fpga_bus_release(void);
void fpga_spi3_bus_reacquire(void);

/* State of the design upload and of the SPI3 pins (fpga_boot.c writes; the shell reads). */
typedef struct {
    volatile bool     bus_released;  /* the SPI3 pins are given up (fpga_bus_release); the acquisition task stays off the bus */
    volatile uint32_t h2_bytes_sent;  /* design bytes sent by the last upload */
    volatile uint32_t upload_len;  /* design bytes the last upload had to send */
    volatile uint8_t  upload_result;  /* a fpga_upload_result_t */
    volatile uint8_t  core_ident[FPGA_IDENT_READ_LEN];  /* reply to op E2 after a load of our core (all 0: not asked;
                                                         past CORE_IDENT_REPLY_LEN only a bus core is asked) */
    volatile uint32_t core_loads;  /* designs uploaded and identified since power-on: a driver takes a core as its own
                                    * once per load, whoever loaded it (fpga_bus.c) */
    volatile uint8_t  scope_status[4];  /* reply to op 03 after the upload */
    volatile uint8_t  cfg_status_reg[4];  /* configuration STATUS register (0x41) after the upload, as clocked.
                                            * Bits: 0 CRC error, 1 bad command, 2 ID verify failed,
                                            * 13 DONE, 15 READY, 16 POR. All FF = the FPGA does not drive MISO. */
    /* Replies of the configuration port, 8 bytes each, read at /256 (the only
     * SPI3 divider at which that port's replies are readable). probe_id_bit:
     * the bit offset at which IDCODE 0x0120681B was found, -1 = not found. */
    volatile uint8_t  probe_idcode[8];  /* 0x11 IDCODE, before the upload */
    volatile uint8_t  probe_status[8];  /* 0x41 STATUS */
    volatile uint8_t  probe_user[8];  /* 0x13 USERCODE */
    volatile int8_t   probe_id_bit;
    /* IDCODE read after the last design byte and before the port is closed
     * (0x3A), so the FPGA still answers it after a good upload. Printed by
     * the bench shell only; DONE in cfg_status_reg is the result. */
    volatile uint8_t  probe_idcode_close[8];
    volatile int8_t   probe_id_bit_close;
} fpga_boot_state_t;

extern fpga_boot_state_t fboot;   /* defined in fpga_boot.c */

#endif /* FPGA_BOOT_H */
