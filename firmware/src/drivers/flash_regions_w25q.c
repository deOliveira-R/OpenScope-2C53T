/*
 * flash_regions_w25q.c — device binding for the region layer.
 *
 * Kept apart from flash_regions.c so the policy code stays free of firmware
 * dependencies and the host tests link the real thing rather than a copy.
 *
 * The three primitives map onto the existing flash_fs raw driver, which already
 * takes the filesystem mutex, so SPI2 access stays serialised against the USB
 * shell's flash commands.
 *
 * NOTE ON THE ESCAPE HATCH: flash_fs_raw_sector_erase() / _program() /
 * _write_block() remain reachable directly and are NOT policed by this layer.
 * They are maintainer bench diagnostics (`flash wtest`, which refuses any sector
 * that is not already blank). Every automated writer should go through
 * flash_regions_* instead; that is the whole point of the region table. If the
 * raw primitives should be locked down too, the hook is a
 * flash_regions_check_abs() call at the top of each public wrapper in
 * flash_fs.c — deliberately not done here, because it would change the
 * behaviour of a bench tool this task does not own.
 */

#include "flash_regions.h"
#include "flash_fs.h"
#include "../util/stock_fat.h"
#include "FreeRTOS.h"
#include "task.h"
#include "watchdog.h"

/* Pacing. One region operation can run for seconds (stock_fat's blank check
 * reads the 7 MB of claimed regions), and the busy SPI loops never block, so a
 * shell command at the shell's priority starved the display task past the
 * health deadline and the monitor restarted the unit (2026-11-30, "STALL ...
 * display"). The display task runs at the lowest priority and needs whole
 * frames of CPU, so a one-tick pause was not enough (it stalled again). A task
 * doing continuous flash work therefore rests W25Q_REST_MS after every
 * W25Q_PACE_MS (a third of the CPU left to the others while it runs); an
 * isolated operation (none in the last W25Q_PACE_MS) is never delayed. */
#define W25Q_PACE_MS   50u
#define W25Q_REST_MS   25u
_Static_assert(W25Q_PACE_MS * 10u <= HEALTH_DEADLINE_MS, "pace well inside the health deadline");

static TickType_t s_pace_since;   /* start of the current continuous run (a gap
                                   * longer than a rest starts a new one)   */
static TickType_t s_pace_last;    /* end of the last operation           */

static bool pace_running(void)
{
    return xTaskGetSchedulerState() == taskSCHEDULER_RUNNING;
}

/* Before an operation: rest if this run has worked for W25Q_PACE_MS. */
static void w25q_pace(void)
{
    if (!pace_running()) {
        return;
    }
    const TickType_t now = xTaskGetTickCount(), pace = pdMS_TO_TICKS(W25Q_PACE_MS);
    if ((TickType_t)(now - s_pace_last) > pdMS_TO_TICKS(W25Q_REST_MS)) {
        s_pace_since = now;                       /* a new run */
    } else if ((TickType_t)(now - s_pace_since) >= pace) {
        vTaskDelay(pdMS_TO_TICKS(W25Q_REST_MS));
        s_pace_since = xTaskGetTickCount();
    }
}

/* After it: the run goes on while the next one starts within a rest. Stamped
 * here, not before, so a sector erase (busy-polled, ~45 ms) does not look like
 * an idle gap to the operation after it. */
static int w25q_done(int rc)
{
    if (pace_running()) {
        s_pace_last = xTaskGetTickCount();
    }
    return rc;
}

static int w25q_read(void *ctx, uint32_t addr, void *buf, uint32_t len)
{
    (void)ctx;
    w25q_pace();
    return w25q_done((flash_fs_raw_read_bytes(addr, buf, len) == FLASH_FS_OK) ? 0 : -1);
}

static int w25q_erase_sector(void *ctx, uint32_t addr)
{
    (void)ctx;
    w25q_pace();
    return w25q_done((flash_fs_raw_sector_erase(addr) == FLASH_FS_OK) ? 0 : -1);
}

/* The region layer only ever hands us a range inside one 256 B page, which is
 * the W25Q page-program contract. flash_fs_raw_program() would split pages
 * anyway; it does not erase, which is what we need. */
static int w25q_program(void *ctx, uint32_t addr, const void *data, uint32_t len)
{
    (void)ctx;
    w25q_pace();
    return w25q_done((flash_fs_raw_program(addr, data, len) == FLASH_FS_OK) ? 0 : -1);
}

static const flash_region_backend_t w25q_backend = {
    .read         = w25q_read,
    .erase_sector = w25q_erase_sector,
    .program      = w25q_program,
    .ctx          = NULL,
};

/* Every bind re-reads this unit's stock FAT: the CLAIMED regions unlock only
 * when its marks are there (util/stock_fat.h). */
flash_region_status_t flash_regions_bind_w25q(void)
{
    flash_region_status_t st = flash_regions_init(&w25q_backend);
    if (st == FLASH_REGION_OK) {
        (void)stock_fat_confirm();
    }
    return st;
}
