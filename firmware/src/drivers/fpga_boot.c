/*
 * OpenScope 2C53T - FPGA design upload
 *
 * The design upload: the FPGA configuration sequence bit-banged on the SPI3
 * pins, the boot choice between the built-in capture core and the flash core store,
 * runtime reload, and the release and re-acquisition of the SPI3 bus.
 * Shared items: fpga_internal.h.
 */

#include "fpga_internal.h"
#include "fpga_builtin_cores.h"   /* the built-in cores, unpacked while they are sent */
#include "watchdog.h"            /* watchdog_boot_feed between the upload's stages */
#include "../dsp/bus_ident.h"    /* the bus core's answer to E2 */

_Static_assert(BUS_IDENT_REPLY_LEN == CORE_IDENT_REPLY_LEN, "both cores answer E2 with the same nine bytes");

/* Which core the last upload left in the FPGA (fpga_boot.h) */
static volatile fpga_core_kind_t core_kind = FPGA_CORE_NONE;
fpga_core_kind_t fpga_core_kind(void) { return core_kind; }

void fpga_core_forget(void)
{
    acq_design_ours = false;
    acq_core_ok_set(false);
    core_kind = FPGA_CORE_NONE;
}

/* Frames opened for a core of each kind while the design in was not one (fpga_frame_open): [CAPTURE] the
 * acquisition's ops (01..0B, E0), [BUS] the bus driver's (10..18, E0, E3). The acquisition task makes a pass
 * only for the design in, and a load is made only with it parked (fpga_reload), so neither ever moves. Not
 * counted: the load's own frames (the arm writes, E2), which go to whatever design came in. */
static volatile uint32_t frames_misdirected[FPGA_CORE_KINDS];

void fpga_frame_open(fpga_core_kind_t of)
{
    if (core_kind != of) frames_misdirected[of]++;
    SPI3_CS_ASSERT();
}

uint32_t fpga_frames_misdirected(fpga_core_kind_t of)
{
    return (unsigned)of < (unsigned)FPGA_CORE_KINDS ? frames_misdirected[of] : 0u;
}

fpga_boot_state_t fboot;

#ifndef FPGA_BB_HALF_DELAY

#define FPGA_BB_HALF_DELAY 0   /* nops per SCK half-period; 0 = as fast as GPIO writes go */

#endif

/* Optional slowdown of the bit-bang clock. `make guest-coldtrace-la` sets
 * FPGA_BB_HALF_DELAY=60, about 1-2 MHz SCK, so a 24 MS/s logic analyzer can
 * resolve it; the upload then takes about 1 s longer. */
static inline void bb_half_delay(void)
{
#if FPGA_BB_HALF_DELAY > 0
    for (volatile int d = 0; d < FPGA_BB_HALF_DELAY; d++) { __asm__ volatile("nop"); }
#endif
}

/* One mode-3 byte, MSB first: SCK falls, MOSI is driven, SCK rises, MISO is
 * sampled. Returns the byte read. */
static uint8_t bb_xfer(uint8_t value)
{
    uint8_t result = 0;
    for (uint8_t i = 0; i < 8u; ++i) {
        GPIOB->clr = BB_SCK;
        if (value & 0x80u) GPIOB->scr = BB_MOSI;
        else               GPIOB->clr = BB_MOSI;
        bb_half_delay();
        GPIOB->scr = BB_SCK;
        bb_half_delay();
        result = (uint8_t)(result << 1);
        value  = (uint8_t)(value << 1);
        if (GPIOB->idt & BB_MISO) result |= 1u;
    }
    return result;
}

/* 32-bit register read: dummy byte (CS high), CS low, opcode + 3 pad, read 4,
 * CS high. Stores the 4 bytes MSB-first into out4 (out4[0] = first byte). */
static void bb_read_reg32(uint8_t opcode, uint8_t *out4)
{
    (void)bb_xfer(0);
    GPIOB->clr = BB_CS;
    (void)bb_xfer(opcode);
    (void)bb_xfer(0);
    (void)bb_xfer(0);
    (void)bb_xfer(0);
    for (uint8_t i = 0; i < 4u; ++i) out4[i] = bb_xfer(0);
    GPIOB->scr = BB_CS;
}

/* 2-byte command: dummy byte (CS high), CS low, 2 bytes, CS high. */
void bb_cmd16(uint8_t hi, uint8_t lo)
{
    (void)bb_xfer(0);
    GPIOB->clr = BB_CS;
    (void)bb_xfer(hi);
    (void)bb_xfer(lo);
    GPIOB->scr = BB_CS;
}

/* How the last fpga_bitbang_config_sequence() ended (bb_outcome). */
enum {
    BB_SENT = 0,          /* every byte sent */
    BB_NOT_EMPTY,         /* nothing sent: the FPGA did not answer its IDCODE */
    BB_SOURCE_FAILED,     /* the source stopped part-way: the FPGA is empty */
    BB_NO_MEMORY,         /* nothing sent: no memory to unpack a built-in core */
};

/* Options of the next fpga_bitbang_config_sequence() call, set by its callers
 * (fpga_boot_upload_once, fpga_reload) and cleared after it: send nothing unless
 * the FPGA first answers its IDCODE on the configuration port, which means it
 * is empty. */
static bool            bb_require_empty;

static uint8_t         bb_outcome;       /* BB_* */

static bool            bb_arm_live;      /* BB_NOT_EMPTY: still run the arm writes (a design is running and stays) */

/* heap_4's cost of a block (FreeRTOS heap_4.c): a header (BlockLink_t, a pointer and a size, rounded to
 * portBYTE_ALIGNMENT, its xHeapStructSize) before the size asked, which is rounded up to portBYTE_ALIGNMENT too. */
#define HEAP4_BLOCK_HEADER  ((sizeof(void *) + sizeof(size_t) + portBYTE_ALIGNMENT_MASK) & ~(size_t)portBYTE_ALIGNMENT_MASK)
#define BUILTIN_SRC_BLOCK   ((sizeof(fpga_builtin_src_t) + HEAP4_BLOCK_HEADER + portBYTE_ALIGNMENT_MASK) & \
                             ~(size_t)portBYTE_ALIGNMENT_MASK)
_Static_assert(BUILTIN_SRC_BLOCK < configTOTAL_HEAP_SIZE, "the decoder fits the heap");

/* The decoder's memory comes from the heap for one upload: not a permanent static (the RAM is nearly all taken)
 * and not the stack (the input task enters Bus with about 1 KB of its stack free). pvPortMalloc failing is fatal
 * here (configUSE_MALLOC_FAILED_HOOK), so it is asked only for a block the heap has, the check and the allocation
 * with the scheduler suspended. A heap nothing has used yet (heap_4 sets itself up on its first allocation) reads
 * empty and is all free. Works before the scheduler starts, as pvPortMalloc does. */
fpga_builtin_src_t *fpga_builtin_open(const fpga_builtin_core_t *core)
{
    if (core == NULL) return NULL;
    fpga_builtin_src_t *src = NULL;
    vTaskSuspendAll();
    {
        HeapStats_t hs;
        vPortGetHeapStats(&hs);
        if (hs.xNumberOfSuccessfulAllocations == 0u || hs.xSizeOfLargestFreeBlockInBytes >= BUILTIN_SRC_BLOCK)
            src = pvPortMalloc(sizeof *src);
    }
    (void)xTaskResumeAll();
    if (src != NULL) fpga_builtin_src_init(src, core);
    return src;
}

void fpga_builtin_close(fpga_builtin_src_t *src)
{
    if (src != NULL) vPortFree(src);
}

/* Upload a design over the configuration port, then send the core's control
 * writes and identify the core. The caller holds SPI3 (fpga_acq_pause: the
 * acquisition task parked): fpga_reload, `fpga configbb`; at boot nothing
 * else runs yet. Returns the last byte of the post-upload STATUS, or 0 when
 * it stopped before the control writes; the outcome is left in bb_outcome. */
uint32_t fpga_cfg_status(void)
{
    return ((uint32_t)fboot.cfg_status_reg[0] << 24) | ((uint32_t)fboot.cfg_status_reg[1] << 16) |
           ((uint32_t)fboot.cfg_status_reg[2] << 8)  |  (uint32_t)fboot.cfg_status_reg[3];
}

/* At boot, before the scheduler, no health timer feeds the watchdog, so the
 * upload does it between stages, never inside the open CS frame. A runtime
 * reload must not: the health timer alone decides there. */
/* A progress point of a load. At boot (no tasks yet) the watchdog is fed by stage; at run time the task running the
 * load (the shell's, or the input task entering or leaving Bus) checks in, so a reload (~2.3 s, longer than
 * HEALTH_DEADLINE_MS) is never taken for a stalled task: no wait between two points comes near the deadline. */
static void bb_boot_stage(int sched_running, const char *stage_done)
{
    if (!sched_running) watchdog_boot_feed(stage_done);
    else health_checkin_self();
}

/* The design comes from fn (a built-in core, a core of the flash store), asked for len bytes in FPGA_UPLOAD_CHUNK
 * pieces from offset 0, once. */
static uint8_t fpga_bitbang_config_sequence(fpga_payload_fn fn, void *ctx, uint32_t len)
{
    gpio_init_type gpio_cfg;
    gpio_default_para_init(&gpio_cfg);

    fboot.probe_id_bit       = -1;
    fboot.probe_id_bit_close = -1;
    fboot.upload_len         = len;
    fboot.h2_bytes_sent      = 0;

    int sched_running = (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING);
    fpga_core_forget();                  /* the design in is replaced, or stays unknown: E2 below tells again */

    /* The pins become GPIO for the configuration port. */
    spi3_pins_gpio();

    /* Read IDCODE, USERCODE and STATUS before the upload (shown by `status`). */
    bb_read_reg32(0x11, (uint8_t *)fboot.probe_idcode);
    bb_read_reg32(0x13, (uint8_t *)fboot.probe_user);
    bb_read_reg32(0x41, (uint8_t *)fboot.probe_status);
    /* 0x0120681B is the FPGA's IDCODE: only an empty (unconfigured) part
     * answers it on this port. */
    if (fboot.probe_idcode[0] == 0x01 && fboot.probe_idcode[1] == 0x20 &&
        fboot.probe_idcode[2] == 0x68 && fboot.probe_idcode[3] == 0x1B)
        fboot.probe_id_bit = 0;

    /* A part that does not answer its IDCODE still runs a design, and these
     * pins are that design's own SPI port. An upload would only feed it about
     * 115 KB of stray bytes, so send nothing when asked to require empty. */
    bb_outcome = BB_SENT;
    if (bb_require_empty && fboot.probe_id_bit != 0) {
        bb_outcome = BB_NOT_EMPTY;
        fboot.upload_result = FPGA_UPLOAD_NOT_EMPTY;
        goto bb_restore_pins;
    }

    bb_cmd16(0x12, 0x00);   /* INIT_ADDR */
    bb_cmd16(0x15, 0x00);   /* CONFIG_ENABLE */

    /* 0x3B and the whole design in one CS-low frame. */
    (void)bb_xfer(0);
    GPIOB->clr = BB_CS;
    (void)bb_xfer(0x3B);
    {
        /* The design, a chunk at a time. The clock simply stops between
         * chunks; the frame stays open (CS low). */
        uint8_t  chunk[FPGA_UPLOAD_CHUNK];
        uint32_t off = 0;
        while (off < len) {
            uint32_t n = len - off;
            if (n > sizeof chunk) n = sizeof chunk;
            if (!fn(ctx, off, chunk, n)) { bb_outcome = BB_SOURCE_FAILED; break; }
            for (uint32_t i = 0; i < n; ++i) (void)bb_xfer(chunk[i]);
            off += n;
        }
        fboot.h2_bytes_sent = off;
    }
    GPIOB->scr = BB_CS;
    bb_boot_stage(sched_running, "fpga design sent");
    fboot.upload_result = (bb_outcome == BB_SENT) ? FPGA_UPLOAD_SENT : FPGA_UPLOAD_SOURCE_FAILED;

    /* STATUS after the upload; bit 13 is DONE (the design started). */
    bb_read_reg32(0x41, (uint8_t *)fboot.cfg_status_reg);
    /* IDCODE again: a configured part stops answering, so a mismatch here is
     * the expected result of a good upload. */
    bb_read_reg32(0x11, (uint8_t *)fboot.probe_idcode_close);
    if (fboot.probe_idcode_close[0] == 0x01 && fboot.probe_idcode_close[1] == 0x20 &&
        fboot.probe_idcode_close[2] == 0x68 && fboot.probe_idcode_close[3] == 0x1B)
        fboot.probe_id_bit_close = 0;

    bb_cmd16(0x3A, 0x00);   /* CONFIG_DISABLE */
    fpga_scope_delay_ms(100);
    bb_boot_stage(sched_running, "fpga config close");

bb_restore_pins:
    /* The pins go back to SPI3, so the acquisition task reads records over
     * the peripheral. */
    spi3_pins_peripheral();

    /* fpga_reload() refused or lost its source: no design was loaded, so there
     * is nothing to arm. The boot path asks for the arm writes even so when a
     * running design could not be removed (bb_arm_live): that design stays. */
    if (bb_outcome != BB_SENT && !(bb_outcome == BB_NOT_EMPTY && bb_arm_live)) {
        if (bb_outcome == BB_SOURCE_FAILED) acq_edge_reg = 0x00;   /* the FPGA is empty now */
        return 0;                        /* no design known (fpga_core_forget above) */
    }

    /* Arm writes: after a 600 ms wait (stock's gap after its upload), five
     * register writes to the core (timebase, reg 0x02, trigger source CH1,
     * edge, trigger level 0xAD), then a read of the live status (0x03).
     * Over hardware SPI3 at /256; on a configured part these pins are the
     * design's own control port. The timebase is put back right after; the
     * trigger level and source are put back by main() at boot and by
     * fpga_reload() at runtime. */
    fpga_scope_delay_ms(600);
    bb_boot_stage(sched_running, "fpga start wait");
    spi3_set_br(7);                      /* /256 */
    {
        static const uint8_t arm_cfg[][2] = {
            { FPGA_CORE_OP_TIMEBASE, 0x08 }, { FPGA_CORE_OP_LEGACY02, 0x03 }, { FPGA_CORE_OP_SOURCE, 0x00 },
            { FPGA_CORE_OP_EDGE, FPGA_CORE_EDGE_EITHER }, { FPGA_CORE_OP_LEVEL, 0xAD },
        };
        for (unsigned i = 0; i < 5; i++) {
            SPI3_CS_ASSERT();
            spi3_xfer(arm_cfg[i][0]);
            spi3_xfer(arm_cfg[i][1]);
            SPI3_CS_DEASSERT();
            fpga_scope_delay_ms(2);
        }
        SPI3_CS_ASSERT();
        spi3_xfer(FPGA_CORE_OP_LIVE);
        for (unsigned i = 0; i < 4; i++)
            fboot.scope_status[i] = spi3_xfer(0xFF);
        SPI3_CS_DEASSERT();
        /* The burst wrote 07 00 (edge: either direction). The edge register
         * may be used from here on only on our own core: this upload must
         * have been ours and must have ended with DONE (a design that stayed
         * is unknown). */
        acq_edge_reg = 0x00;
        acq_design_ours = trig_edge_reg_loaded_by_us(bb_outcome == BB_SENT,
                                                    ((fpga_cfg_status() >> GOWIN_STATUS_DONE_BIT) & 1u) != 0u);
        /* Ask our core which build it is (op E2; the E-range is never sent to
         * a design that is not ours). A core older than D5 answers zeros. */
        for (unsigned i = 0; i < FPGA_IDENT_READ_LEN; i++) fboot.core_ident[i] = 0u;
        if (acq_design_ours) {
            SPI3_CS_ASSERT();
            fboot.core_ident[0] = spi3_xfer(FPGA_CORE_OP_IDENT);
            for (unsigned i = 1; i < CORE_IDENT_REPLY_LEN; i++)
                fboot.core_ident[i] = spi3_xfer(0xFF);
            /* a bus core's family extension: asked of a bus core only (the capture core's reply ends at nine) */
            if (fboot.core_ident[FPGA_BUS_ID_I_MAGIC1] == FPGA_BUS_ID_MAGIC1)
                for (unsigned i = CORE_IDENT_REPLY_LEN; i < FPGA_IDENT_READ_LEN; i++)
                    fboot.core_ident[i] = spi3_xfer(0xFF);
            SPI3_CS_DEASSERT();
        }
        {   /* only our core, identified and complete, is acquired from; our bus core is the bus driver's */
            uint8_t r[FPGA_IDENT_READ_LEN];
            for (unsigned i = 0; i < FPGA_IDENT_READ_LEN; i++) r[i] = fboot.core_ident[i];
            const bool capture = core_ident_usable(acq_design_ours, r);
            acq_core_ok_set(capture);
            core_kind = capture ? FPGA_CORE_CAPTURE
                      : (acq_design_ours && bus_ident_parse(r).valid) ? FPGA_CORE_BUS : FPGA_CORE_NONE;
            fboot.core_loads++;
        }
    }
    fpga_reconcile_timebase_after_arm();
    spi3_set_br(0);                      /* restore /2 for normal acquisition */

    return fboot.cfg_status_reg[3];
}

/*
 * Reload the FPGA at runtime.
 *
 * PC6 switches the FPGA's supply: after 1 s low the part comes back empty and
 * answers its IDCODE on the configuration port, and the bit-bang upload loads
 * a design as at boot. Sequence (measured on unit #2, 2026-11-15): SPI lines
 * released (Hi-Z), PC6 low 1 s, PC6 high, lines back, upload.
 *
 * A design whose inputs have their clamp diodes on (the stock design; the
 * vendor tool's default) keeps the FPGA alive through the ADC outputs with PC6
 * low. Such a part never answers the IDCODE, so nothing is sent and the status
 * says so: only a power cycle of the unit replaces that design.
 *
 * The caller validates its source BEFORE calling (a bad stored core must never
 * leave the FPGA empty), and has its memory: a built-in core is opened first
 * (fpga_reload_builtin).
 */
fpga_reload_status_t fpga_reload(fpga_payload_fn fn, void *ctx, uint32_t len,
                                 fpga_reload_report_t *rep)
{
    if (fn == NULL || len == 0u) return FPGA_RELOAD_BAD_ARG;

    /* SPI3 held for the whole load: the acquisition task parks at the top of
     * its loop before the supply goes off, and its next pass, after the new
     * design has identified itself (E2), decides by that design. Suspended
     * where it stood instead (before), it finished its pass after the load
     * on whatever came in: ops E0, 09, 04/05 reached the bus core, and the
     * bus driver's ops the capture core. Nothing is touched without it. */
    if (!fpga_acq_pause()) {
        if (rep) { rep->idcode_before = 0u; rep->status = 0u; rep->sent = 0u; }
        return FPGA_RELOAD_BUSY;
    }
    const int sched_running = (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING);
    fpga_core_forget();                  /* from here until E2 no design is known */
    fpga_bus_release();                  /* no line into the FPGA is driven while its supply is off */
    bb_boot_stage(sched_running, "fpga reload start");
    GPIOC->clr = PC6_MASK;               /* FPGA supply off */
    fpga_scope_delay_ms(FPGA_RELOAD_OFF_MS);
    bb_boot_stage(sched_running, "fpga supply off");
    GPIOC->scr = PC6_MASK;               /* and on again */
    fpga_scope_delay_ms(FPGA_RELOAD_ON_MS);
    bb_boot_stage(sched_running, "fpga supply on");
    fpga_spi3_bus_reacquire();

    bb_require_empty = true;
    (void)fpga_bitbang_config_sequence(fn, ctx, len);
    const uint8_t outcome = bb_outcome;
    bb_require_empty = false;
    bb_outcome = BB_SENT;

    const uint32_t status = fpga_cfg_status();
    if (rep) {
        rep->idcode_before = ((uint32_t)fboot.probe_idcode[0] << 24) | ((uint32_t)fboot.probe_idcode[1] << 16) |
                             ((uint32_t)fboot.probe_idcode[2] << 8)  |  (uint32_t)fboot.probe_idcode[3];
        rep->status = (outcome == BB_NOT_EMPTY) ? 0u : status;
        rep->sent   = (outcome == BB_NOT_EMPTY) ? 0u : fboot.h2_bytes_sent;
    }
    fpga_reload_status_t rs = FPGA_RELOAD_OK;
    if (outcome == BB_NOT_EMPTY)                          rs = FPGA_RELOAD_NOT_EMPTY;
    else if (outcome == BB_SOURCE_FAILED)                 rs = FPGA_RELOAD_SRC_FAIL;
    else if (!((status >> GOWIN_STATUS_DONE_BIT) & 1u))  rs = FPGA_RELOAD_NOT_DONE;
    else if (sched_running && core_kind == FPGA_CORE_CAPTURE) {
        /* The arm writes left reg 0x08 at 0xAD and reg 0x06 at CH1; the
         * timebase was already put back. Put the trigger level and source
         * back from the scope state too (at boot main() does this after the
         * settings are restored), or the core triggers at a level and on a
         * channel the UI does not show. Inside this hold: they take it again. */
        (void)fpga_apply_trigger_level(scope_state_get()->trigger.level);
        (void)fpga_apply_trigger_source();
    }
    fpga_acq_resume();                   /* the task's next pass: the design now in */
    return rs;
}

/* A built-in core: its decoder's memory taken before the FPGA loses its supply, so that without it nothing is
 * touched (FPGA_RELOAD_NO_MEMORY: the design in stays), and given back after the upload, however it ended. */
fpga_reload_status_t fpga_reload_builtin(uint8_t family, fpga_reload_report_t *rep)
{
    const fpga_builtin_core_t *core = fpga_builtin_core(family);
    if (core == NULL) return FPGA_RELOAD_BAD_ARG;
    fpga_builtin_src_t *src = fpga_builtin_open(core);
    if (src == NULL) {
        if (rep) { rep->idcode_before = 0u; rep->status = 0u; rep->sent = 0u; }
        return FPGA_RELOAD_NO_MEMORY;
    }
    const fpga_reload_status_t rs = fpga_reload(fpga_builtin_payload, src, core->size, rep);
    fpga_builtin_close(src);
    return rs;
}

/* The built-in capture core through the sequence (the boot's, `fpga configbb`), its decoder's memory for this
 * upload only. Without that memory nothing is sent (FPGA_UPLOAD_NO_MEMORY). */
uint8_t fpga_bitbang_upload_capture(void)
{
    const fpga_builtin_core_t *core = fpga_builtin_core(FCORE_FAMILY_CAPTURE);
    fpga_builtin_src_t *src = fpga_builtin_open(core);
    if (src == NULL) {
        bb_outcome          = BB_NO_MEMORY;
        fboot.upload_result = FPGA_UPLOAD_NO_MEMORY;
        fboot.upload_len    = core ? core->size : 0u;
        fboot.h2_bytes_sent = 0u;
        return 0u;
    }
    const uint8_t last = fpga_bitbang_config_sequence(fpga_builtin_payload, src, core->size);
    fpga_builtin_close(src);
    return last;
}

/*
 * Boot upload. Normally the built-in capture core. When an entry of the FPGA core
 * store (util/fpga_cores.h) carries the boot flag (`fpga cores boot N on`) and
 * its payload CRC holds, that core is uploaded instead, so a development core
 * survives a power cycle. The flash region layer is not bound this early in
 * boot, so the store is read through the raw flash primitive at the region's
 * address (reads only). Anything wrong with it: the built-in capture core.
 */
static uint8_t      fpga_boot_from_store;
static fcore_info_t fpga_boot_core;      /* the boot core found, while it is sent and after */

static bool boot_store_read(void *ctx, uint32_t region_off, void *buf, uint32_t n)
{
    (void)ctx;
    return flash_fs_raw_read_bytes(flash_region_table[FCORE_REGION].start + region_off, buf, n) == FLASH_FS_OK;
}

static bool boot_core_payload(void *ctx, uint32_t off, uint8_t *buf, uint32_t n)
{
    const fcore_info_t *core = ctx;
    return boot_store_read(NULL, fcore_entry_offset(core->entry) + FCORE_DATA_OFFSET + off, buf, n);
}

static void boot_store_tick(void)
{
    watchdog_boot_feed("fpga core check");
}

/* What the boot found: 0 = an empty FPGA (cold boot), 1 = a running design that
 * PC6 removed, 2 = a running design that stayed (nothing was uploaded). */
static uint8_t  fpga_boot_live_state;

/* One upload attempt of the boot design (the store's boot core if allowed and
 * good, else the built-in one), sending nothing unless the FPGA answers its
 * IDCODE. Returns the sequence's outcome (BB_*). */
static uint8_t fpga_boot_upload_once(bool core_ok, bool arm_live)
{
    uint8_t outcome;

    fpga_boot_from_store = 0;
    bb_require_empty = true;
    bb_arm_live = arm_live;
    if (core_ok) {
        (void)fpga_bitbang_config_sequence(boot_core_payload, &fpga_boot_core, fpga_boot_core.len);
        outcome = bb_outcome;
        bb_outcome = BB_SENT;
        if (outcome == BB_SENT) fpga_boot_from_store = 1;
        if (outcome != BB_SOURCE_FAILED) goto done;
        /* the flash read failed mid-upload: the FPGA is still empty */
    }
    (void)fpga_bitbang_upload_capture();
    outcome = bb_outcome;
    bb_outcome = BB_SENT;
done:
    bb_require_empty = false;
    bb_arm_live = false;
    return outcome;
}

void fpga_boot_upload(void)
{
    bool core_ok = false;

    fpga_boot_live_state = 0;
    /* Only in images that carry the bench shell: `fpga cores boot N off` lives
     * there, and the flag is on the W25Q, where a reflash does not clear it. An
     * image without the shell must never be steered by a flag it cannot reset. */
#if defined(FEATURE_BENCHSHELL) && FEATURE_BENCHSHELL
    const bool core_allowed = true;
#else
    const bool core_allowed = false;
#endif
    if (core_allowed) {
        core_ok = fcore_boot_find(boot_store_read, NULL, &fpga_boot_core, boot_store_tick) == FCORE_OK;
        watchdog_boot_feed("fpga core check");
    }

    /* An MCU reset that kept the unit powered (a firmware flash) finds the FPGA
     * still running its design. The upload would then be 115 KB of stray bytes
     * into that design's own SPI port. So: nothing is sent unless the FPGA
     * answers its IDCODE. If it does not, switch its supply off through PC6
     * (SPI lines released, as fpga_reload does) and try again. A design that
     * survives that (input clamps on: the stock design) stays and is armed. */
    if (fpga_boot_upload_once(core_ok, false) == BB_NOT_EMPTY) {
        gpio_init_type g;
        gpio_default_para_init(&g);
        g.gpio_pins = BB_SCK | BB_MOSI | BB_CS;
        g.gpio_mode = GPIO_MODE_INPUT;
        g.gpio_pull = GPIO_PULL_NONE;
        gpio_init(GPIOB, &g);            /* Hi-Z: no back-feed through the SPI lines */
        GPIOC->clr = PC6_MASK;           /* FPGA supply off */
        watchdog_boot_feed("fpga first try");
        fpga_scope_delay_ms(FPGA_RELOAD_OFF_MS);
        watchdog_boot_feed("fpga supply off");
        GPIOC->scr = PC6_MASK;
        fpga_scope_delay_ms(FPGA_RELOAD_ON_MS);
        watchdog_boot_feed("fpga supply on");
        fpga_boot_live_state = (fpga_boot_upload_once(core_ok, true) == BB_NOT_EMPTY) ? 2 : 1;
    }
}

uint8_t fpga_boot_live(void)
{
    return fpga_boot_live_state;
}

/* Name of the store's core uploaded at boot, or NULL for the built-in capture core. */
const char *fpga_boot_design(void)
{
    return fpga_boot_from_store ? fpga_boot_core.name : NULL;
}

/* ═══════════════════════════════════════════════════════════════════
 * The SPI3 pins: PB3 SCK, PB4 MISO, PB5 MOSI, PB6 chip select
 *
 * They have three states, and the three functions below are the only code
 * that sets them. PB4 is an input with pull-up in all three, so a line the
 * FPGA does not drive reads 0xFF. No other pin is touched here: PC6 (the
 * FPGA's supply) belongs to fpga_init and fpga_reload, PB11 to the front end.
 * ═══════════════════════════════════════════════════════════════════ */

static void spi3_pin_miso_input(void)
{
    gpio_init_type g;
    gpio_default_para_init(&g);
    g.gpio_pins = BB_MISO;
    g.gpio_mode = GPIO_MODE_INPUT;
    g.gpio_pull = GPIO_PULL_UP;
    gpio_init(GPIOB, &g);
}

/* The peripheral drives the bus: PB3 and PB5 alternate function, PB6 a GPIO
 * output (software chip select, idle high), SPI3 master in mode 3 at /2
 * (60 MHz from the 120 MHz APB1), 8 bits, MSB first. */
void spi3_pins_peripheral(void)
{
    gpio_init_type g;
    gpio_default_para_init(&g);

    crm_periph_clock_enable(CRM_SPI3_PERIPH_CLOCK, TRUE);

    g.gpio_pins = BB_SCK | BB_MOSI;
    g.gpio_mode = GPIO_MODE_MUX;
    g.gpio_out_type = GPIO_OUTPUT_PUSH_PULL;
    g.gpio_drive_strength = GPIO_DRIVE_STRENGTH_STRONGER;
    gpio_init(GPIOB, &g);
    spi3_pin_miso_input();
    SPI3_CS_DEASSERT();
    g.gpio_pins = BB_CS;
    g.gpio_mode = GPIO_MODE_OUTPUT;
    gpio_init(GPIOB, &g);

    FPGA_SPI->ctrl1 = SPI3_CTRL1_MODE3_MASTER;
    FPGA_SPI->ctrl2 = 0;
    FPGA_SPI->ctrl1 |= SPI3_CTRL1_ENABLE;
}

/* The MCU drives the bus as GPIO, for the FPGA's configuration port: PB3,
 * PB5 and PB6 push-pull outputs. The idle levels of mode 3 (SCK high, chip
 * select high, MOSI low) are loaded first, so the pins do not glitch. */
void spi3_pins_gpio(void)
{
    gpio_init_type g;
    gpio_default_para_init(&g);

    GPIOB->scr = BB_SCK | BB_CS;
    GPIOB->clr = BB_MOSI;
    g.gpio_pins = BB_SCK | BB_MOSI | BB_CS;
    g.gpio_mode = GPIO_MODE_OUTPUT;
    g.gpio_out_type = GPIO_OUTPUT_PUSH_PULL;
    g.gpio_drive_strength = GPIO_DRIVE_STRENGTH_STRONGER;
    gpio_init(GPIOB, &g);
    spi3_pin_miso_input();
}

/* Nothing drives the bus from the MCU: SPI3 off, PB3, PB5 and PB6 floating
 * inputs. */
void spi3_pins_released(void)
{
    gpio_init_type g;
    gpio_default_para_init(&g);

    FPGA_SPI->ctrl1 &= ~SPI3_CTRL1_ENABLE;
    g.gpio_pins = BB_SCK | BB_MOSI | BB_CS;
    g.gpio_mode = GPIO_MODE_INPUT;
    g.gpio_pull = GPIO_PULL_NONE;
    gpio_init(GPIOB, &g);
    spi3_pin_miso_input();
}

/* Give the bus up and take it back. Two users: fpga_reload(), so that no
 * line feeds the FPGA while its supply is off, and the toolkit's
 * `fpga busrelease`, for an external SPI master on the test pads. While
 * fboot.bus_released is set, the acquisition task stays off the bus. */
void fpga_bus_release(void)
{
    fboot.bus_released = true;    /* first, so the acquisition task stops using SPI3 */
    spi3_pins_released();
}

void fpga_spi3_bus_reacquire(void)
{
    spi3_pins_peripheral();
    fboot.bus_released = false;
}
