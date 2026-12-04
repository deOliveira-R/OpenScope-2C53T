/*
 * Host tests for settings persistence — src/util/config.c (the record format
 * and the flash access) and src/util/settings_store.c (capture/apply, dirty
 * tracking, write policy).
 *
 * Build (from firmware/):
 *   gcc -std=c11 -Wall -Wextra -Werror -O1 -o build/test_config_persist \
 *       tests/test_config_persist.c src/util/config.c src/util/settings_store.c \
 *       src/drivers/flash_regions.c src/ui/theme.c src/ui/scope_state.c \
 *       -Isrc/util -Isrc/drivers -Isrc/ui -Isrc/dsp
 * Run:
 *   ./build/test_config_persist
 * Or:  make test-config-persist
 *
 * WHY IT LOOKS LIKE test_flash_regions.c
 * --------------------------------------
 * Same reason, same harness: the backend below is a NOR flash model with real
 * semantics (erase sets 0xFF, program can only clear bits, a page program
 * cannot cross a 256 B page) and it counts every erase and program. So a
 * negative result is asserted as ZERO erases, ZERO programs and a
 * byte-identical chip image — not merely as a return code. Code that returned
 * the right error while still writing would fail here.
 *
 * THE ONE THAT MATTERS MOST is test_writer_cannot_reach_a_readonly_region: the
 * chip holds irreplaceable factory calibration, and the whole point of routing
 * settings through the region layer is that a bug in THIS code cannot reach it.
 * That test aims the settings writer straight at a read-only region and checks
 * the bytes are still there afterwards.
 *
 * TWO BUILDS OF THIS ONE FILE (both from the Makefile; one flash model)
 * ----------------------------------------------------------------------
 *   test_config_persist            -DSETTINGS_PERSIST_WRITES=1   must be green
 *   test_config_persist_nowrite    -DSETTINGS_PERSIST_WRITES=0   must be green
 *       The negative control (settings-persistence spec, S3): the write path
 *       stubbed by the real build-time switch. Runs ONLY the change -> power
 *       cycle -> verify loop and requires that nothing survives — and that the
 *       positive version of that test goes red. A loop that passes with the
 *       writes compiled out is not testing persistence.
 *
 * `make test-config-persist` builds and runs both. Section 9's tests began as
 * a third, known-defects build that was expected to fail (PR #59); the fixes
 * for #57 and #58 turned them green and they now run in the main build.
 */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "config.h"
#include "settings_store.h"
#include "flash_regions.h"
#include "scope_cal.h"
#include "scope_timebase.h"
#include "theme.h"
#include "scope_state.h"
#include "math_channel.h"
#include "startup_policy.h"
#include "fpga_meter_plan.h"
#include "signal_gen.h"
#include "dac_output.h"
#include "sys_prefs.h"
#include "meas_select.h"
#include "ui.h"        /* METER_SUBMODE_COUNT / METER_LAYOUT_* and the globals */

/* model.h (not included: this file has its own flash model_* helpers): the
 * record's last screen as loaded, props_sys.c. */
uint8_t model_last_screen(void);
void    model_last_screen_load(uint8_t raw);

/* ═══════════════════════════════════════════════════════════════════
 * Globals that live in main.c on the device. settings_store.c reads and
 * writes exactly these four; anything else it touched would fail to link,
 * which is itself a useful constraint on what counts as a "setting".
 * ═══════════════════════════════════════════════════════════════════ */

volatile bool     math_enabled  = false;
volatile uint8_t  math_op       = 0;
volatile uint8_t  meter_submode = 0;
volatile uint8_t  meter_layout  = 0;
volatile startup_mode_t startup_mode = STARTUP_RESTORE; /* M6: owned by settings_store now; main.c's initialiser */

/* Since ARCH-1 M3 settings_store.c captures and applies through the property
 * table (src/model/model_persist_v5.c), so the model links in, and with it
 * the rest of the state its getters read. None of these is a setting. */
volatile device_mode_t  current_mode    = MODE_MULTIMETER;
volatile uint8_t        active_channel  = 0;
volatile bool           persist_enabled = false;
volatile scope_view_t   scope_view      = SCOPE_VIEW_TIME;
volatile uint8_t        fuse_type       = 0;
volatile uint8_t        fuse_rating_idx = 6;
volatile uint8_t        fuse_view       = 0;
volatile float          fuse_scan_threshold_mv = 0.1f;
uint8_t key_focus_get(void) { return 0; }

/* The generator's output driver, stubbed: signal_gen.c is the real one, the
 * registers are not. dac_running is what the GEN lead would be doing. */
static bool     dac_running = false;
static uint32_t dac_apply_calls = 0;
static uint16_t dac_buf[SIGGEN_CYCLE_SAMPLES];
void dac_output_apply(const siggen_timing_t *t) { (void)t; dac_running = true; dac_apply_calls++; }
void dac_output_stop(void) { dac_running = false; }
uint16_t *dac_output_get_buffer(void) { return dac_buf; }
uint32_t dac_output_timer_clock_hz(void) { return 240000000u; }

/* ═══════════════════════════════════════════════════════════════════
 * Test harness
 * ═══════════════════════════════════════════════════════════════════ */

static int tests_run = 0;
static int tests_failed = 0;
static int current_failed = 0;
static bool quiet_checks = false;   /* run_expect_red(): failures are the point */

#define CHECK(cond, ...) do {                                   \
    if (!(cond)) {                                              \
        if (!quiet_checks) {                                    \
            printf("  FAIL (line %d): ", __LINE__);             \
            printf(__VA_ARGS__);                                \
            printf("\n");                                       \
        }                                                       \
        current_failed++;                                       \
    }                                                           \
} while (0)

#define CHECK_LOAD(expr, expect) do {                           \
    config_load_result_t r_ = (expr);                           \
    if (r_ != (expect)) {                                       \
        printf("  FAIL (line %d): %s -> \"%s\", expected \"%s\"\n", \
               __LINE__, #expr, config_load_result_name(r_),    \
               config_load_result_name(expect));                \
        current_failed++;                                       \
    }                                                           \
} while (0)

typedef void (*test_fn)(void);

static void run(const char *name, test_fn fn)
{
    current_failed = 0;
    tests_run++;
    fn();
    if (current_failed) {
        tests_failed++;
        printf("FAIL  %s\n", name);
    } else {
        printf("ok    %s\n", name);
    }
}

/* Run a test that MUST fail — the negative control's way of proving that a
 * positive test can go red. Its own CHECK output is suppressed (every line of
 * it would be an expected failure); what is reported is whether it failed. */
static void run_expect_red(const char *name, test_fn fn)
{
    current_failed = 0;
    tests_run++;
    quiet_checks = true;
    fn();
    quiet_checks = false;
    if (current_failed) {
        printf("ok    %s (red as required: %d failed check(s))\n", name, current_failed);
    } else {
        tests_failed++;
        printf("FAIL  %s (passed, but it must fail in this build)\n", name);
    }
    current_failed = 0;
}

/* ═══════════════════════════════════════════════════════════════════
 * NOR flash model (same semantics as tests/test_flash_regions.c)
 * ═══════════════════════════════════════════════════════════════════ */

#define MODEL_SIZE  FLASH_REGION_CHIP_SIZE

typedef struct {
    uint8_t *mem;
    uint32_t erases;
    uint32_t programs;
    uint32_t reads;
    uint32_t touched_lo;
    uint32_t touched_hi;
} nor_model_t;

static nor_model_t model;

/* Power-cut injection. Armed with a budget of programmed bytes and of sector
 * erases; the operation that would exceed either budget is the one the power
 * dies in. A program is cut byte-granular — the bytes before the cut land,
 * the rest stay as they were. An erase is cut one of two ways:
 *   - whole (model_cut_power_after): it either completed before the cut or
 *     never started;
 *   - part-way (model_cut_power_inside_erase): the erase had started moving
 *     the sector's bits towards 1 and stopped. The sector is left neither blank
 *     nor as it was — see ERASE_DISTURB. This is the likeliest cut of all
 *     during a compaction: up to 16 sequential 4 KB sector erases, each one
 *     far longer than a 64-byte record program.
 * From then on the chip is unpowered: every read, program and erase fails and
 * changes nothing, so the code under test unwinds through its own error paths
 * and the flash image is frozen exactly as the cut left it. power_cycle()
 * restores power.
 *
 * This drives the REAL write path in the code's own order, so a torn record
 * here is whatever config_save() -> flash_region_append() actually leaves —
 * not the test's belief about the order. A real NOR tear is bit-granular;
 * the byte prefix is a representative subset of it (the non-prefix subsets
 * are forged from cut_report.torn_* — see save_torn_header()). */
typedef struct {
    bool     armed;
    bool     dead;
    bool     partial_erase;     /* the erase the power dies in is left half done */
    uint32_t program_bytes_left;
    uint32_t erases_left;
} power_cut_t;

static power_cut_t cut;

/* What the last armed cut actually did, so a test can check it landed where
 * the test meant it to (a cut that lands nowhere tests nothing). Unlike `cut`
 * it survives power_cycle(); arming a new cut clears it. */
static struct {
    uint32_t torn_addr;                             /* the program the power died in */
    uint32_t torn_len;                              /* 0: no program was cut          */
    uint8_t  torn_data[FLASH_REGION_PAGE_SIZE];     /* what it was programming        */
    uint32_t disturbed_sector;                      /* the erase it died in, or       */
} cut_report;                                       /* UINT32_MAX                     */

/* A partly erased sector. An erase drives bits 0 -> 1, so a stopped one is the
 * old content with some bits set: OR-ing a fixed pattern over the whole sector
 * models that deterministically. 0x3C is chosen so that no record header in
 * the sector parses afterwards — magic C3 A5 becomes FF BD (neither blank nor
 * REC_MAGIC) and the length 3C 00 becomes 3C 3C (15420, over the record max) —
 * while every slot that held a record is still visibly not blank. */
#define ERASE_DISTURB  0x3Cu

static void model_arm(uint32_t program_bytes, uint32_t erases, bool partial_erase)
{
    cut.armed = true;
    cut.dead = false;
    cut.partial_erase = partial_erase;
    cut.program_bytes_left = program_bytes;
    cut.erases_left = erases;
    memset(&cut_report, 0, sizeof cut_report);
    cut_report.disturbed_sector = UINT32_MAX;
}

static void model_cut_power_after(uint32_t program_bytes, uint32_t erases)
{
    model_arm(program_bytes, erases, false);
}

/* `erases_before` sector erases complete; the power dies part-way through the
 * next one. Programs are not limited. */
static void model_cut_power_inside_erase(uint32_t erases_before)
{
    model_arm(UINT32_MAX, erases_before, true);
}

static void model_restore_power(void)
{
    memset(&cut, 0, sizeof cut);
}

static void model_alloc(void)
{
    if (model.mem == NULL) {
        model.mem = malloc(MODEL_SIZE);
        if (model.mem == NULL) {
            printf("FATAL: cannot allocate %u byte flash model\n", (unsigned)MODEL_SIZE);
            exit(2);
        }
        memset(model.mem, 0xFF, MODEL_SIZE);
    }
}

static void model_counters_reset(void)
{
    model.erases = model.programs = model.reads = 0;
    model.touched_lo = UINT32_MAX;
    model.touched_hi = 0;
}

/* Wipe the chip: a factory-fresh part. */
static void model_blank(void)
{
    model_alloc();
    memset(model.mem, 0xFF, MODEL_SIZE);
    model_counters_reset();
    model_restore_power();
}

static void model_touch(uint32_t addr, uint32_t len)
{
    if (addr < model.touched_lo) model.touched_lo = addr;
    if (addr + len > model.touched_hi) model.touched_hi = addr + len;
}

static int model_read(void *ctx, uint32_t addr, void *buf, uint32_t len)
{
    (void)ctx;
    if (addr >= MODEL_SIZE || len > MODEL_SIZE - addr) {
        printf("  MODEL VIOLATION: read out of range 0x%X+%u\n", addr, len);
        exit(3);
    }
    if (cut.dead) return -1;
    model.reads++;
    memcpy(buf, model.mem + addr, len);
    return 0;
}

static int model_erase(void *ctx, uint32_t addr)
{
    (void)ctx;
    if (addr % FLASH_REGION_SECTOR_SIZE || addr >= MODEL_SIZE) {
        printf("  MODEL VIOLATION: bad erase 0x%X\n", addr);
        exit(3);
    }
    if (cut.dead) return -1;
    if (cut.armed) {
        if (cut.erases_left == 0) {
            cut.dead = true;                /* power dies before / inside this erase */
            if (cut.partial_erase) {
                /* Started, not finished. Not counted in model.erases, which
                 * counts COMPLETED erases. */
                for (uint32_t i = 0; i < FLASH_REGION_SECTOR_SIZE; i++) {
                    model.mem[addr + i] |= ERASE_DISTURB;
                }
                model_touch(addr, FLASH_REGION_SECTOR_SIZE);
                cut_report.disturbed_sector = addr;
            }
            return -1;
        }
        cut.erases_left--;
    }
    model.erases++;
    model_touch(addr, FLASH_REGION_SECTOR_SIZE);
    memset(model.mem + addr, 0xFF, FLASH_REGION_SECTOR_SIZE);
    return 0;
}

static int model_program(void *ctx, uint32_t addr, const void *data, uint32_t len)
{
    (void)ctx;
    const uint8_t *src = data;
    if (addr >= MODEL_SIZE || len > MODEL_SIZE - addr) {
        printf("  MODEL VIOLATION: program out of range 0x%X+%u\n", addr, len);
        exit(3);
    }
    if (len > FLASH_REGION_PAGE_SIZE ||
        (addr / FLASH_REGION_PAGE_SIZE) != ((addr + len - 1) / FLASH_REGION_PAGE_SIZE)) {
        printf("  MODEL VIOLATION: program crosses a page boundary 0x%X+%u\n", addr, len);
        exit(3);
    }
    if (cut.dead) return -1;
    uint32_t landed = len;
    if (cut.armed && cut.program_bytes_left < len) {
        landed = cut.program_bytes_left;    /* power dies inside this program */
        cut.dead = true;
        cut_report.torn_addr = addr;
        cut_report.torn_len = len;
        memcpy(cut_report.torn_data, src, len);
    }
    if (cut.armed) cut.program_bytes_left -= landed;
    model.programs++;
    model_touch(addr, len);
    for (uint32_t i = 0; i < landed; i++) {
        model.mem[addr + i] &= src[i];      /* NOR: bits only go 1 -> 0 */
    }
    return cut.dead ? -1 : 0;
}

static const flash_region_backend_t model_backend = {
    .read = model_read, .erase_sector = model_erase, .program = model_program, .ctx = NULL,
};

/* The device binding, replaced for the host build. settings_store_init() calls
 * this; on hardware it binds the flash_fs raw SPI2 primitives. */
flash_region_status_t flash_regions_bind_w25q(void)
{
    return flash_regions_init(&model_backend);
}

static uint8_t *snapshot(void)
{
    uint8_t *s = malloc(MODEL_SIZE);
    if (!s) { printf("FATAL: snapshot alloc\n"); exit(2); }
    memcpy(s, model.mem, MODEL_SIZE);
    return s;
}

static bool unchanged_since(const uint8_t *snap)
{
    return memcmp(snap, model.mem, MODEL_SIZE) == 0;
}

/* Plausible irreplaceable content everywhere the region table calls read-only,
 * so a stray write or erase shows up as data loss rather than as a change to
 * blank flash. (0x007000 is the start of stock volume "3:"'s data region; an
 * earlier comment here named `3:/System file/cal_ch1.bin`, an invented filename
 * that exists in no dump — the fill is what matters, not the label.) */
static void fill_readonly_regions(void)
{
    for (uint32_t i = 0; i < FLASH_REGION_COUNT; i++) {
        const flash_region_t *r = &flash_region_table[i];
        if (r->kind == FLASH_REGION_KIND_READONLY) {
            memset(model.mem + r->start, 0x5A, r->length);
        }
    }
}

static bool readonly_regions_intact(const uint8_t *snap)
{
    for (uint32_t i = 0; i < FLASH_REGION_COUNT; i++) {
        const flash_region_t *r = &flash_region_table[i];
        if (r->kind != FLASH_REGION_KIND_READONLY) continue;
        if (memcmp(snap + r->start, model.mem + r->start, r->length) != 0) {
            return false;
        }
    }
    return true;
}

/* A hostile table: the real geometry with the one region the settings writer
 * targets swapped for a read-only stand-in.
 *
 * Derived from flash_region_table[] rather than written out by hand. The
 * hand-written version indexed four entries by designated initializer and
 * passed a literal count of 4, so inserting a region mid-enum left a zeroed
 * hole at the inserted id and made the array longer than the count claimed:
 * the structural self-check then refused the table, and two tests that have
 * nothing to do with the new region failed for a reason neither of them is
 * about. FLASH_REGION_FWCACHE did exactly that. Copying the real table keeps
 * these fixtures honest whatever the enum grows next. */
static const flash_region_t *hostile_settings_readonly(void)
{
    static flash_region_t hostile[FLASH_REGION_COUNT];
    memcpy(hostile, flash_region_table, sizeof hostile);
    hostile[FLASH_REGION_SETTINGS].name = "factory";
    hostile[FLASH_REGION_SETTINGS].kind = FLASH_REGION_KIND_READONLY;
    return hostile;
}

/* A factory-fresh device with the region layer bound. */
static void fresh_device(void)
{
    model_blank();
    fill_readonly_regions();
    model_counters_reset();
    config_persist_stats_reset();
    flash_regions_stats_reset();
    if (flash_regions_bind_w25q() != FLASH_REGION_OK) {
        printf("FATAL: could not bind the region layer\n");
        exit(2);
    }
}

/* What the region layer remembers of each log equals a scan of the flash
 * (flash_regions.c, "What a log remembers"). Checked at the end of every
 * powered session of this suite, so through each power-cut sweep. */
static void logs_remembered_as_scanned(void)
{
    if (cut.dead || !flash_regions_ready()) return;
    for (uint32_t i = 0; i < FLASH_REGION_COUNT; i++) {
        const flash_region_t *r = flash_region_get((flash_region_id_t)i);
        bool remembered = false, agrees = false;
        if (r == NULL || r->kind != FLASH_REGION_KIND_APPEND) continue;
        const flash_region_status_t st = flash_region_log_audit((flash_region_id_t)i, &remembered, &agrees);
        CHECK(st == FLASH_REGION_OK && agrees, "what is remembered of the %s log differs from a scan (%s)",
              r->name, flash_region_strerror(st));
    }
}

/* Simulate a power cycle: flash contents survive, all RAM state does not. */
static void power_cycle(void)
{
    logs_remembered_as_scanned();
    model_restore_power();
    model_counters_reset();
    theme_init(THEME_DARK_BLUE);
    scope_state_init(scope_state_get());
    math_enabled = false;
    math_op = 0;
    meter_submode = 0;
    meter_layout = 0;
    startup_mode = STARTUP_RESTORE;          /* main.c's initialiser (the built-in default) */
    model_last_screen_load(0);               /* RAM: nothing loaded yet */
    current_mode = MODE_HOME;                /* where a unit without a record boots (Restore, no
                                              * last screen); only a power-off records the screen */
    sys_prefs_set_brightness(SYS_BRIGHT_DEFAULT);
    sys_prefs_set_volume(SYS_VOL_DEFAULT);
    sys_prefs_set_autooff_mins(0);
    meas_select_defaults();      /* CH2's mask is RAM too (CH1's is scope_state's) */
    siggen_init(NULL);           /* main.c does this before settings_store_init() */
    dac_running = false;
    if (flash_regions_bind_w25q() != FLASH_REGION_OK) {
        printf("FATAL: rebind failed\n");
        exit(2);
    }
}

/* ═══════════════════════════════════════════════════════════════════
 * Record forgery — the tests have to be able to write records the code
 * under test would never produce (torn, wrong version, wrong size).
 * crc32 is re-implemented here rather than shared: an independent copy of
 * the spec means a mismatch shows up as a test failure instead of both
 * sides being wrong together.
 * ═══════════════════════════════════════════════════════════════════ */

#define REC_MAGIC     0xA5C3u
#define REC_HDR_SIZE  8u

static uint32_t crc32_of(const uint8_t *data, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
        }
    }
    return ~crc;
}

static uint32_t settings_start(void)
{
    return flash_region_table[FLASH_REGION_SETTINGS].start;
}

/* Place a record directly into the model, bypassing the layer. Returns the
 * offset of the next record slot. */
static uint32_t forge_record(uint32_t offset, const void *payload, uint16_t len, uint32_t crc)
{
    uint32_t addr = settings_start() + offset;
    uint8_t hdr[REC_HDR_SIZE] = {
        (uint8_t)(REC_MAGIC & 0xFF), (uint8_t)(REC_MAGIC >> 8),
        (uint8_t)(len & 0xFF), (uint8_t)(len >> 8),
        (uint8_t)(crc & 0xFF), (uint8_t)((crc >> 8) & 0xFF),
        (uint8_t)((crc >> 16) & 0xFF), (uint8_t)((crc >> 24) & 0xFF),
    };
    memcpy(model.mem + addr, hdr, REC_HDR_SIZE);
    memcpy(model.mem + addr + REC_HDR_SIZE, payload, len); flash_regions_logs_forget();   /* written around the layer */
    return offset + REC_HDR_SIZE + ((len + 3u) & ~3u);
}

/* ═══════════════════════════════════════════════════════════════════
 * 1. First boot, round trip, newest-wins
 * ═══════════════════════════════════════════════════════════════════ */

static void test_first_boot_on_blank_flash_yields_defaults(void)
{
    fresh_device();
    uint8_t *snap = snapshot();

    device_config_t cfg;
    memset(&cfg, 0xAB, sizeof cfg);              /* poison: must be overwritten */
    CHECK_LOAD(config_load_or_defaults(&cfg), CONFIG_LOAD_EMPTY);

    device_config_t defaults;
    config_init_defaults(&defaults);
    CHECK(memcmp(&cfg, &defaults, sizeof cfg) == 0, "first boot did not produce defaults");
    CHECK(config_validate(&cfg), "defaults must validate");

    /* A load is a read. It must never write, and in particular must never
     * "initialise" the log by writing a default record. */
    CHECK(model.programs == 0 && model.erases == 0,
          "loading on a blank device wrote to flash (%u programs, %u erases)",
          model.programs, model.erases);
    CHECK(unchanged_since(snap), "loading modified the chip");
    free(snap);
}

/* A DOCUMENTED FACT, NOT A VERDICT. The two places that define a "default"
 * scope state disagree on CH1 volts/div and on the timebase, although each
 * one's comment calls its value 2V/div and 50us/div:
 *   config_init_defaults()   ch1 vdiv index 3, timebase index 10
 *   scope_state_init()       ch1 vdiv index 8, timebase index 12
 * On the device scope_state_init() runs first and settings_store_init() then
 * applies the loaded config, or config.c's defaults, over it (main.c), so a
 * first boot comes up on 3 / 10 — and settings_store_apply()'s out-of-range
 * clamps fall back to 3 / 10 as well. Which pair is right is a question for
 * the scope front end, not for this suite. Pinned so that reconciling them is
 * a deliberate change: whoever does it updates this test. */
static void test_config_defaults_and_scope_state_init_disagree(void)
{
    device_config_t d;
    config_init_defaults(&d);
    scope_state_t s;
    memset(&s, 0, sizeof s);
    scope_state_init(&s);

    CHECK(d.scope_ch1_vdiv == 3u && d.scope_timebase == 10u,
          "config_init_defaults(): ch1 vdiv %u, timebase %u (pinned: 3, 10)",
          d.scope_ch1_vdiv, d.scope_timebase);
    CHECK(s.ch1.vdiv_idx == 8u && s.timebase_idx == 12u,
          "scope_state_init(): ch1 vdiv %u, timebase %u (pinned: 8, 12)",
          s.ch1.vdiv_idx, s.timebase_idx);

    /* What a user sees: a first boot on blank flash is config.c's pair. */
    fresh_device();
    power_cycle();
    settings_store_init();
    CHECK(scope_state_get()->ch1.vdiv_idx == d.scope_ch1_vdiv &&
          scope_state_get()->timebase_idx == d.scope_timebase,
          "a first boot came up on ch1 vdiv %u, timebase %u, not config_init_defaults()'s",
          scope_state_get()->ch1.vdiv_idx, scope_state_get()->timebase_idx);
}

static void test_save_then_power_cycle_round_trips(void)
{
    fresh_device();

    device_config_t saved;
    config_init_defaults(&saved);
    saved.scope_ch1_vdiv = 7;
    saved.scope_timebase = 4;
    saved.theme = 2;
    saved.meter_submode = 5;
    saved.scope_trigger_level = -31;
    CHECK(config_save(&saved), "save failed");

    power_cycle();

    device_config_t loaded;
    memset(&loaded, 0x00, sizeof loaded);
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_OK);
    CHECK(loaded.scope_ch1_vdiv == 7, "vdiv lost: %u", loaded.scope_ch1_vdiv);
    CHECK(loaded.scope_timebase == 4, "timebase lost");
    CHECK(loaded.theme == 2, "theme lost");
    CHECK(loaded.meter_submode == 5, "meter submode lost");
    CHECK(loaded.scope_trigger_level == -31, "trigger level lost");
    CHECK(config_validate(&loaded), "loaded config must validate");
    CHECK(model.erases == 0, "a plain save/load erased a sector");
}

static void test_newest_record_wins(void)
{
    fresh_device();
    device_config_t cfg;
    config_init_defaults(&cfg);

    for (uint8_t i = 1; i <= 5; i++) {
        cfg.scope_ch1_vdiv = i;
        CHECK(config_save(&cfg), "save %u failed", i);
    }

    power_cycle();
    device_config_t loaded;
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_OK);
    CHECK(loaded.scope_ch1_vdiv == 5, "expected the newest record, got vdiv %u",
          loaded.scope_ch1_vdiv);
}

static void test_saving_the_same_settings_twice_is_free(void)
{
    fresh_device();
    device_config_t cfg;
    config_init_defaults(&cfg);
    CHECK(config_save(&cfg), "first save failed");

    uint32_t programs = model.programs;
    for (int i = 0; i < 20; i++) {
        CHECK(config_save(&cfg), "repeat save %d failed", i);
    }
    CHECK(model.programs == programs, "unchanged saves programmed flash (%u -> %u)",
          programs, model.programs);
    CHECK(model.erases == 0, "unchanged saves erased flash");
    CHECK(config_persist_stats()->saves_ok == 21, "elided saves must still count as ok");
}

/* ═══════════════════════════════════════════════════════════════════
 * 2. Damage: torn, corrupt, foreign
 * ═══════════════════════════════════════════════════════════════════ */

static void test_torn_record_falls_back_to_the_previous_one(void)
{
    fresh_device();

    device_config_t good;
    config_init_defaults(&good);
    good.scope_ch1_vdiv = 6;
    CHECK(config_save(&good), "first save failed");

    device_config_t newer = good;
    newer.scope_ch1_vdiv = 9;
    CHECK(config_save(&newer), "second save failed");

    /* Tear the newest record the way a power cut mid-program does: header
     * already programmed, payload only partly written (bits cleared). */
    uint32_t second_off = REC_HDR_SIZE + ((sizeof(device_config_t) + 3u) & ~3u);
    model.mem[settings_start() + second_off + REC_HDR_SIZE + 4] = 0x00; flash_regions_logs_forget();   /* written around the layer */

    power_cycle();
    device_config_t loaded;
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_OK);
    CHECK(loaded.scope_ch1_vdiv == 6,
          "a torn newest record must fall back to the previous good one, got %u",
          loaded.scope_ch1_vdiv);

    /* And the log survives: a later save lands after the damaged record and
     * becomes the newest. */
    device_config_t next = good;
    next.scope_ch1_vdiv = 2;
    CHECK(config_save(&next), "save after a torn record failed");
    power_cycle();
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_OK);
    CHECK(loaded.scope_ch1_vdiv == 2, "save after a torn record did not become newest");
}

static void test_corrupt_checksum_falls_back_to_defaults(void)
{
    fresh_device();

    /* A record that is perfectly well-formed as far as the region layer is
     * concerned — correct CRC32 over the payload — but whose config checksum
     * does not match its contents. Only config_validate() can catch this, so
     * this is the test that the second integrity check is real. */
    device_config_t cfg;
    config_init_defaults(&cfg);
    cfg.scope_ch1_vdiv = 9;                  /* mutate AFTER checksumming */
    uint8_t payload[sizeof cfg];
    memcpy(payload, &cfg, sizeof payload);
    forge_record(0, payload, (uint16_t)sizeof payload, crc32_of(payload, sizeof payload));

    device_config_t loaded;
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_INVALID);

    device_config_t defaults;
    config_init_defaults(&defaults);
    CHECK(memcmp(&loaded, &defaults, sizeof loaded) == 0,
          "a bad-checksum record must leave defaults, not partial data");
    CHECK(loaded.scope_ch1_vdiv != 9, "the rejected record's value leaked into the config");
}

/* config_load() (as opposed to config_load_or_defaults()) promises the
 * caller's struct is untouched on failure. Without that, a rejected record is
 * memcpy'd in first and only then found to be bad — so a caller who ignores
 * the return value ends up running on a record the code just rejected. */
static void test_a_rejected_record_never_lands_in_the_callers_struct(void)
{
    fresh_device();

    device_config_t cfg;
    config_init_defaults(&cfg);
    cfg.scope_ch1_vdiv = 9;
    cfg.meter_submode  = 6;                  /* mutate AFTER checksumming */
    uint8_t payload[sizeof cfg];
    memcpy(payload, &cfg, sizeof payload);
    forge_record(0, payload, (uint16_t)sizeof payload, crc32_of(payload, sizeof payload));

    device_config_t target;
    memset(&target, 0xAB, sizeof target);
    device_config_t before = target;

    CHECK(!config_load(&target), "a bad-checksum record must not load");
    CHECK(memcmp(&target, &before, sizeof target) == 0,
          "the rejected record was written into the caller's struct anyway");
}

static void test_version_mismatch_falls_back_to_defaults(void)
{
    fresh_device();

    /* A fully valid record from a different firmware version: right magic,
     * right size, correct config checksum, correct CRC32. Only the version
     * differs. This is the field-upgrade case. */
    device_config_t cfg;
    config_init_defaults(&cfg);
    cfg.scope_ch1_vdiv = 8;
    cfg.version = 99;
    cfg.checksum = config_compute_checksum(&cfg);
    CHECK(!config_validate(&cfg), "a version-99 config must not validate");

    uint8_t payload[sizeof cfg];
    memcpy(payload, &cfg, sizeof payload);
    forge_record(0, payload, (uint16_t)sizeof payload, crc32_of(payload, sizeof payload));

    device_config_t loaded;
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_INVALID);
    CHECK(loaded.version == CONFIG_VERSION, "defaults must carry the current version");
    CHECK(loaded.scope_ch1_vdiv == 3, "foreign record's value survived into defaults");
}

static void test_wrong_size_record_falls_back_to_defaults(void)
{
    fresh_device();

    /* A record from a build whose struct was smaller. If this were memcpy'd in,
     * the tail of the config would be uninitialised stack. */
    uint8_t payload[16];
    memset(payload, 0x11, sizeof payload);
    forge_record(0, payload, (uint16_t)sizeof payload, crc32_of(payload, sizeof payload));

    device_config_t loaded;
    memset(&loaded, 0x00, sizeof loaded);
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_BAD_SIZE);
    CHECK(config_validate(&loaded), "must be left holding valid defaults");

    /* And one that is too big for the caller's buffer — the region layer
     * reports BOUNDS rather than truncating. */
    fresh_device();
    uint8_t big[sizeof(device_config_t) + 64];
    memset(big, 0x22, sizeof big);
    forge_record(0, big, (uint16_t)sizeof big, crc32_of(big, sizeof big));
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_BAD_SIZE);
    CHECK(config_validate(&loaded), "oversized record must still leave valid defaults");
}

static void test_completely_corrupt_log_falls_back_to_defaults(void)
{
    fresh_device();
    device_config_t cfg;
    config_init_defaults(&cfg);
    CHECK(config_save(&cfg), "save failed");

    /* Clear bits all over the record: header magic intact is not required —
     * this is the "the log is rubble" case. */
    memset(model.mem + settings_start(), 0x00, 512); flash_regions_logs_forget();   /* written around the layer */

    device_config_t loaded;
    config_load_result_t r = config_load_or_defaults(&loaded);
    CHECK(r != CONFIG_LOAD_OK, "a destroyed log must not load");
    CHECK(config_validate(&loaded), "a destroyed log must still leave valid defaults");
}

/* ═══════════════════════════════════════════════════════════════════
 * 3. Containment — the reason this goes through the region layer
 * ═══════════════════════════════════════════════════════════════════ */

/* Aim the settings writer at a read-only region and check the bytes survive.
 * This is the "a bug in your code cannot reach a read-only region" test: the
 * table entry the writer uses is swapped for a read-only one, which is the
 * strongest form of the mistake — the code asks to write to protected flash
 * and the layer is the only thing standing in the way. */
static void test_writer_cannot_reach_a_readonly_region(void)
{
    /* A table where the id config.c writes to (FLASH_REGION_SETTINGS) is
     * READ-ONLY and holds "factory calibration". */
    model_blank();
    /* irreplaceable content in a read-only region */
    memset(model.mem + settings_start(), 0x5A, 301); flash_regions_logs_forget();   /* written around the layer */
    config_persist_stats_reset();
    model_counters_reset();
    CHECK(flash_regions_init_table(&model_backend, hostile_settings_readonly(),
                                   FLASH_REGION_COUNT) == FLASH_REGION_OK,
          "hostile table should be structurally valid");
    uint8_t *snap = snapshot();

    device_config_t cfg;
    config_init_defaults(&cfg);
    for (int i = 0; i < 5; i++) {
        cfg.scope_ch1_vdiv = (uint8_t)i;
        CHECK(!config_save(&cfg), "a save into a read-only region must fail");
    }

    CHECK(model.programs == 0, "%u programs reached read-only flash", model.programs);
    CHECK(model.erases == 0, "%u erases reached read-only flash", model.erases);
    CHECK(unchanged_since(snap), "read-only flash content changed");
    CHECK(model.mem[settings_start()] == 0x5A &&
          model.mem[settings_start() + 300] == 0x5A,
          "the stand-in factory calibration was damaged");
    CHECK(config_persist_stats()->saves_failed == 5, "refusals not counted");
    CHECK(config_persist_stats()->last_save_status == (int32_t)FLASH_REGION_ERR_READ_ONLY,
          "expected a READ_ONLY status, got %d",
          (int)config_persist_stats()->last_save_status);

    /* Loading is refused too, but as "no storage" — a read-only region cannot
     * be an append log — and the caller is still left holding valid defaults
     * rather than nothing. */
    device_config_t loaded;
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_NO_STORAGE);
    CHECK(config_validate(&loaded), "must still be left with valid defaults");
    free(snap);

    fresh_device();      /* restore the shipped table for later tests */
}

static void test_normal_operation_never_leaves_the_settings_region(void)
{
    fresh_device();
    uint8_t *snap = snapshot();

    const flash_region_t *set = flash_region_get(FLASH_REGION_SETTINGS);
    device_config_t cfg;
    config_init_defaults(&cfg);

    /* Enough saves to fill the log several times over, so compaction (the one
     * erase path this code has) runs repeatedly. */
    const uint32_t per_record = REC_HDR_SIZE + ((sizeof(device_config_t) + 3u) & ~3u);
    const uint32_t capacity = set->length / per_record;
    for (uint32_t i = 0; i < capacity * 3u; i++) {
        cfg.scope_ch1_vdiv = (uint8_t)(i % 10u);
        cfg.scope_timebase = (uint8_t)(i % 20u);
        CHECK(config_save(&cfg), "save %u failed", i);
        if (current_failed) break;
    }

    CHECK(config_persist_stats()->compactions >= 2, "expected repeated compaction, saw %u",
          config_persist_stats()->compactions);
    CHECK(model.touched_lo >= set->start, "touched 0x%X, below the settings region",
          model.touched_lo);
    CHECK(model.touched_hi <= set->start + set->length,
          "touched 0x%X, past the end of the settings region", model.touched_hi);
    CHECK(readonly_regions_intact(snap), "a read-only region changed during normal saves");

    /* Nothing outside the settings region moved at all. */
    CHECK(memcmp(snap, model.mem, set->start) == 0, "flash below the settings region changed");
    CHECK(memcmp(snap + set->start + set->length,
                 model.mem + set->start + set->length,
                 MODEL_SIZE - (set->start + set->length)) == 0,
          "flash above the settings region changed");
    free(snap);

    /* The value written last is still the one that loads, across compaction. */
    power_cycle();
    device_config_t loaded;
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_OK);
    CHECK(loaded.scope_ch1_vdiv == cfg.scope_ch1_vdiv, "post-compaction value is wrong");
}

static void test_no_storage_bound_refuses_rather_than_pretending(void)
{
    model_blank();
    fill_readonly_regions();
    config_persist_stats_reset();
    model_counters_reset();

    /* A malformed table leaves the layer dead. That is the same state as
     * "never bound", and it is exactly when the old stub would have claimed
     * success and lost the data. */
    static const flash_region_t broken[] = {
        { "a", 0x000000u, 0x002000u, FLASH_REGION_KIND_RW },
        { "b", 0x001000u, 0x002000u, FLASH_REGION_KIND_RW },   /* overlaps */
    };
    CHECK(flash_regions_init_table(&model_backend, broken, 2) == FLASH_REGION_ERR_TABLE,
          "overlapping table should be rejected");
    CHECK(!flash_regions_ready(), "layer must not be ready");
    uint8_t *snap = snapshot();

    device_config_t cfg;
    config_init_defaults(&cfg);
    CHECK(!config_save(&cfg), "save with no storage must return false");

    device_config_t loaded;
    memset(&loaded, 0x77, sizeof loaded);
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_NO_STORAGE);
    CHECK(config_validate(&loaded), "must still be left with valid defaults");
    CHECK(model.programs == 0 && model.erases == 0, "a dead layer touched flash");
    CHECK(unchanged_since(snap), "a dead layer changed flash");
    free(snap);

    fresh_device();
}

/* ═══════════════════════════════════════════════════════════════════
 * 4. Autosave policy (pure timing, no flash)
 * ═══════════════════════════════════════════════════════════════════ */

static void test_autosave_settle_window(void)
{
    config_autosave_t a;
    config_autosave_init(&a, 2000);
    CHECK(!config_autosave_due(&a, 10000), "nothing pending must never be due");

    config_autosave_mark(&a, 10000);
    CHECK(!config_autosave_due(&a, 10000), "due immediately — the window does nothing");
    CHECK(!config_autosave_due(&a, 11999), "due 1 ms early");
    CHECK(config_autosave_due(&a, 12000), "not due at exactly the settle time");
    CHECK(config_autosave_due(&a, 99999), "not due long after");

    /* A second change restarts the window: a burst collapses to one write. */
    config_autosave_mark(&a, 11000);
    CHECK(!config_autosave_due(&a, 12000), "re-marking did not push the deadline out");
    CHECK(config_autosave_due(&a, 13000), "not due after the restarted window");

    config_autosave_done(&a);
    CHECK(!config_autosave_due(&a, 99999), "done() did not clear pending");
}

static void test_autosave_survives_tick_wrap(void)
{
    /* The FreeRTOS tick wraps every ~49 days at 1 kHz. A naive
     * `now >= marked + settle` compare stalls the save until the counter
     * catches up again. */
    config_autosave_t a;
    config_autosave_init(&a, 2000);
    config_autosave_mark(&a, 0xFFFFFF00u);           /* 256 ms before the wrap */
    CHECK(!config_autosave_due(&a, 0xFFFFFFF0u), "due too early across the wrap");
    CHECK(!config_autosave_due(&a, 0x000006C0u), "due at 1984 ms elapsed, before the window");
    CHECK(config_autosave_due(&a, 0x00000800u), "not due at 2304 ms elapsed, past the wrap");
}

/* ═══════════════════════════════════════════════════════════════════
 * 5. settings_store: capture / apply / write policy
 * ═══════════════════════════════════════════════════════════════════ */

static void test_live_settings_survive_a_power_cycle(void)
{
    fresh_device();
    power_cycle();
    settings_store_init();

    /* The user changes things. */
    scope_state_t *ss = scope_state_get();
    ss->ch1.vdiv_idx = 8;
    ss->ch2.coupling = COUPLING_AC;
    ss->timebase_idx = 15;
    ss->trigger.mode = TRIG_NORMAL;
    ss->trigger.level = -20;
    theme_set(THEME_NIGHT_RED);
    meter_layout = METER_LAYOUT_STATS;

    /* Button press: notices the change, but the window has not elapsed. */
    settings_store_note_change(1000);
    CHECK(!settings_store_service(1000), "wrote before the settle window elapsed");
    CHECK(model.programs == 0, "wrote to flash before settling");

    /* Next press, after the window. Pressing an unrelated button must NOT
     * push the deadline out again — only a new change does that. */
    uint32_t writes0 = settings_store_get_status()->writes;
    settings_store_note_change(4000);
    CHECK(settings_store_service(4000), "did not write after the settle window");
    CHECK(settings_store_get_status()->writes == writes0 + 1, "write not counted");

    power_cycle();
    settings_store_init();

    ss = scope_state_get();
    CHECK(ss->ch1.vdiv_idx == 8, "vdiv not restored (%u)", ss->ch1.vdiv_idx);
    CHECK(ss->ch2.coupling == COUPLING_AC, "coupling not restored");
    CHECK(ss->timebase_idx == 15, "timebase not restored");
    CHECK(ss->trigger.mode == TRIG_NORMAL, "trigger mode not restored");
    CHECK(ss->trigger.level == -20, "trigger level not restored");
    CHECK(theme_get_id() == THEME_NIGHT_RED, "theme not restored");
    CHECK(meter_layout == METER_LAYOUT_STATS, "meter layout not restored");
    CHECK(settings_store_get_status()->load_result == CONFIG_LOAD_OK,
          "expected a loaded record, got \"%s\"",
          config_load_result_name(settings_store_get_status()->load_result));
}

/* ARCH-1 M3: the record fields nothing applies yet (language,
 * display_persist_mode) are carried through load -> change -> save -> load
 * unchanged, including byte values no property can hold. The FFT block is
 * live settings: a byte no property can hold loads as the property's default
 * (any non-zero max-hold byte as on) and is saved as that value. */
static void test_stored_only_fields_survive_a_load_save_cycle(void)
{
    fresh_device();
    power_cycle();
    device_config_t cfg;
    config_init_defaults(&cfg);
    cfg.language = 7;
    cfg.fft_window = 9;
    cfg.fft_avg_count = 3;
    ((uint8_t *)&cfg)[offsetof(device_config_t, fft_max_hold)] = 0x40;   /* a bool field: the byte */
    cfg.display_persist_mode = 2;
    CHECK(config_save(&cfg), "seed record not saved");

    power_cycle();
    settings_store_init();
    scope_state_get()->ch1.vdiv_idx = 7;              /* a change, so a record is written */
    CHECK(settings_store_flush(5000), "the change was not saved");

    power_cycle();
    device_config_t out;
    CHECK(config_load(&out), "nothing to load");
    CHECK(out.scope_ch1_vdiv == 7, "the change did not land (%u)", out.scope_ch1_vdiv);
    CHECK(out.language == 7 && out.display_persist_mode == 2,
          "stored-only bytes not carried: lang %u persist %u", out.language, out.display_persist_mode);
    device_config_t def;                               /* the properties' defaults, as record bytes */
    config_init_defaults(&def);
    CHECK(out.fft_window == def.fft_window && out.fft_avg_count == def.fft_avg_count &&
          ((uint8_t *)&out)[offsetof(device_config_t, fft_max_hold)] == 1u,
          "FFT settings not saved as their values: win %u avg %u hold 0x%02x",
          out.fft_window, out.fft_avg_count, ((uint8_t *)&out)[offsetof(device_config_t, fft_max_hold)]);
}

/* Parity G5: the generator's settings live in the settings store. Stock's
 * factory values (sine, 1 kHz, 3.0 V, 50 %) with the output OFF at boot
 * unless the user opted in. */
static void test_siggen_factory_defaults_and_boot_off(void)
{
    fresh_device();
    power_cycle();
    settings_store_init();
    const siggen_config_t *c = siggen_get_config();
    CHECK(c->waveform == SIGGEN_SINE && c->frequency_hz == 1000u &&
          c->amplitude_dv == 30u && c->duty_pct == 50u,
          "factory defaults wrong: wave %u %lu Hz %u dV %u%%", c->waveform,
          (unsigned long)c->frequency_hz, c->amplitude_dv, c->duty_pct);
    CHECK(!c->output_enabled && !c->start_on && !dac_running,
          "the generator must boot OFF by default");
}

static void test_siggen_settings_round_trip(void)
{
    fresh_device();
    power_cycle();
    settings_store_init();

    siggen_set_waveform(SIGGEN_SQUARE);
    siggen_set_frequency(12345u);
    siggen_set_amplitude_dv(17u);
    siggen_set_duty(35u);
    settings_store_note_change(1000);
    CHECK(settings_store_flush(1000), "generator change was not written");

    power_cycle();
    settings_store_init();
    const siggen_config_t *c = siggen_get_config();
    CHECK(c->waveform == SIGGEN_SQUARE, "waveform %u", c->waveform);
    CHECK(c->frequency_hz == 12345u, "frequency %lu", (unsigned long)c->frequency_hz);
    CHECK(c->amplitude_dv == 17u, "amplitude %u", c->amplitude_dv);
    CHECK(c->duty_pct == 35u, "duty %u", c->duty_pct);
    CHECK(!c->output_enabled && !dac_running, "boot-off policy violated");
}

static void test_siggen_boot_policy_gates_the_output(void)
{
    /* Running at the last save, boot policy OFF: it must still come up OFF. */
    fresh_device();
    power_cycle();
    settings_store_init();
    siggen_enable(true);
    CHECK(dac_running, "stub: output did not start");
    settings_store_note_change(1000);
    (void)settings_store_flush(1000);
    power_cycle();
    settings_store_init();
    CHECK(!siggen_get_config()->output_enabled && !dac_running,
          "output came back ON with the boot policy off");

    /* Policy ON and running at the save: it comes back, like stock. */
    siggen_set_start_on(true);
    siggen_enable(true);
    settings_store_note_change(5000);
    CHECK(settings_store_flush(5000), "boot policy change was not written");
    power_cycle();
    settings_store_init();
    CHECK(siggen_get_config()->start_on && siggen_get_config()->output_enabled && dac_running,
          "output did not come back with the boot policy on");

    /* Policy ON but stopped at the save: stays stopped. */
    siggen_enable(false);
    settings_store_note_change(9000);
    (void)settings_store_flush(9000);
    power_cycle();
    settings_store_init();
    CHECK(siggen_get_config()->start_on && !siggen_get_config()->output_enabled && !dac_running,
          "a stopped generator restarted at boot");
}

static void test_siggen_run_stop_with_boot_off_costs_no_record(void)
{
    /* With the policy OFF the enable is session state; toggling it must not
     * look like a settings change (flash wear, and a write per Run/Stop). */
    fresh_device();
    power_cycle();
    settings_store_init();
    settings_store_note_change(1000);
    uint32_t w0 = settings_store_get_status()->writes;
    /* One toggle alone, then flush: an even number of toggles would land
     * back on the flash image and hide a recorded enable. */
    siggen_enable(true);
    settings_store_note_change(2000);
    CHECK(!settings_store_flush(2500), "a single Run/Stop caused a write");
    siggen_enable(false);
    settings_store_note_change(3000);
    CHECK(!settings_store_flush(9000), "Run/Stop alone caused a write");
    CHECK(settings_store_get_status()->writes == w0, "write counted");
}

static void test_siggen_corrupt_record_values_are_sanitised(void)
{
    device_config_t cfg;
    config_init_defaults(&cfg);
    cfg.siggen_waveform = 200;
    cfg.siggen_frequency = 1.0e9f;
    cfg.siggen_amplitude = 99.0f;
    cfg.siggen_duty = 250;
    cfg.siggen_start_on = 1;
    cfg.siggen_enabled = 1;
    settings_store_apply(&cfg);
    const siggen_config_t *c = siggen_get_config();
    CHECK(c->waveform == SIGGEN_SINE, "wave %u", c->waveform);
    CHECK(c->frequency_hz == SIGGEN_DEFAULT_FREQ, "freq %lu", (unsigned long)c->frequency_hz);
    CHECK(c->amplitude_dv == SIGGEN_AMP_MAX_DV, "amp %u", c->amplitude_dv);
    CHECK(c->duty_pct == SIGGEN_DEFAULT_DUTY, "duty %u", c->duty_pct);

    /* A record that says "enabled" with the boot policy off (forged or from
     * a future build) must still boot OFF. */
    config_init_defaults(&cfg);
    cfg.siggen_enabled = 1;
    cfg.siggen_start_on = 0;
    settings_store_apply(&cfg);
    CHECK(!siggen_get_config()->output_enabled && !dac_running,
          "enable restored although the boot policy is off");

    config_init_defaults(&cfg);
    cfg.siggen_frequency = 0.0f / 0.0f;     /* NaN */
    cfg.siggen_amplitude = -1.0f;
    settings_store_apply(&cfg);
    c = siggen_get_config();
    CHECK(c->frequency_hz == SIGGEN_DEFAULT_FREQ, "NaN frequency not rejected: %lu",
          (unsigned long)c->frequency_hz);
    CHECK(c->amplitude_dv == SIGGEN_DEFAULT_AMP_DV, "negative amplitude not rejected: %u",
          c->amplitude_dv);
}


/* ═══════════════════════════════════════════════════════════════════
 * Parity M6: startup-into-meter and meter-function persistence
 * ═══════════════════════════════════════════════════════════════════ */

/* What main() does after settings_store_init(): the boot screen. */
static device_mode_t boot_screen(void)
{
    return startup_boot_mode(startup_mode, model_last_screen());
}

static void test_startup_mode_and_meter_function_survive_a_power_cycle(void)
{
    fresh_device();
    power_cycle();
    settings_store_init();
    CHECK(startup_mode == STARTUP_RESTORE, "factory startup is not Restore (%d)", (int)startup_mode);
    CHECK(model_last_screen() == STARTUP_SCREEN_NONE && boot_screen() == MODE_HOME,
          "a unit without a record does not boot to Home");

    /* Scope as the boot target, and stock's Auto as the meter function. */
    startup_mode = STARTUP_SCOPE;
    meter_submode = FPGA_METER_SUBMODE_AUTO;
    CHECK(settings_store_flush(1000), "a changed startup mode / function was not written");

    power_cycle();
    CHECK(startup_mode == STARTUP_RESTORE && meter_submode == 0, "power_cycle() did not reset RAM");
    settings_store_init();
    CHECK(startup_mode == STARTUP_SCOPE, "startup mode not restored (%d)", (int)startup_mode);
    CHECK(meter_submode == FPGA_METER_SUBMODE_AUTO, "Auto function not restored (%u)",
          (unsigned)meter_submode);
    CHECK(boot_screen() == MODE_OSCILLOSCOPE, "boot mode");

    /* and the meter */
    startup_mode = STARTUP_METER;
    CHECK(settings_store_flush(5000), "meter startup not written");
    power_cycle();
    settings_store_init();
    CHECK(startup_mode == STARTUP_METER, "meter startup not restored");
    CHECK(boot_screen() == MODE_MULTIMETER, "boot mode meter");

    /* Stock's other two rows: None (home) and Signal Generator. */
    startup_mode = STARTUP_HOME;
    CHECK(settings_store_flush(9000), "home startup not written");
    power_cycle();
    settings_store_init();
    CHECK(startup_mode == STARTUP_HOME, "home startup not restored (%d)", (int)startup_mode);
    CHECK(boot_screen() == MODE_HOME, "boot mode home");
    startup_mode = STARTUP_SIGGEN;
    CHECK(settings_store_flush(13000), "siggen startup not written");
    power_cycle();
    settings_store_init();
    CHECK(startup_mode == STARTUP_SIGGEN, "siggen startup not restored (%d)", (int)startup_mode);
    CHECK(boot_screen() == MODE_SIGNAL_GEN, "boot mode siggen");
    /* the bench image (warm handoff + meter submodes) honours them too */
}

/* What power_off_now() does (input_handler.c): the flush that names the
 * screen shown now. */
static bool power_off(uint32_t now_ms)
{
    return settings_store_flush_power_off(now_ms, startup_screen_of_mode(current_mode));
}

/* The newest record in flash, read as a boot would. */
static uint8_t stored_last_screen(void)
{
    device_config_t c;
    memset(&c, 0xEE, sizeof c);
    return config_load(&c) ? c.last_screen : 0xEEu;
}

/* Startup on Boot = Restore: the instrument shown at the last orderly
 * power-off, and only a power-off saves it (owner decision, 2026-11-14). */
static void test_restore_boots_the_screen_of_the_last_power_off(void)
{
    static const struct { device_mode_t mode; uint8_t code; const char *name; } inst[4] = {
        { MODE_MULTIMETER, STARTUP_SCREEN_METER, "meter" },
        { MODE_OSCILLOSCOPE, STARTUP_SCREEN_SCOPE, "scope" },
        { MODE_BUS, STARTUP_SCREEN_BUS, "bus" },
        { MODE_SIGNAL_GEN, STARTUP_SCREEN_SIGGEN, "generator" },   /* last: the checks below go on from it */
    };
    static const device_mode_t every[5] = { MODE_OSCILLOSCOPE, MODE_MULTIMETER, MODE_SIGNAL_GEN,
                                            MODE_SETTINGS, MODE_HOME };
    uint32_t t = 1000;

    fresh_device();
    power_cycle();
    settings_store_init();
    CHECK(startup_mode == STARTUP_RESTORE && boot_screen() == MODE_HOME, "first boot");
    current_mode = boot_screen();
    /* Booted to Home with nothing changed: nothing to write. */
    CHECK(settings_store_flush_ex(t) == SETTINGS_FLUSH_CLEAN, "an untouched first boot wrote a record");

    /* A screen change alone writes nothing: not at the flush enter_mode
     * makes, not at the per-key note, not after the settle window. */
    const uint32_t writes0 = settings_store_get_status()->writes;
    for (unsigned i = 0; i < 5; i++) {
        current_mode = every[i];
        t += 4000;
        CHECK(settings_store_flush_ex(t) == SETTINGS_FLUSH_CLEAN, "entering screen %u wrote a record", i);
        settings_store_note_change(t + 10);
        CHECK(!settings_store_service(t + 3900), "a key on screen %u wrote a record", i);
    }
    CHECK(settings_store_get_status()->writes == writes0 && model.programs == 0,
          "screen changes reached the flash (%lu programs)", (unsigned long)model.programs);

    for (unsigned i = 0; i < 4; i++) {
        /* Power off on the instrument: one record, the byte = that screen. */
        current_mode = inst[i].mode;
        t += 4000;
        CHECK(settings_store_flush_ex(t) == SETTINGS_FLUSH_CLEAN, "entering the %s wrote a record", inst[i].name);
        CHECK(power_off(t + 100), "power-off on the %s wrote no record", inst[i].name);
        CHECK(stored_last_screen() == inst[i].code, "%s: byte 22 in flash is %u", inst[i].name,
              (unsigned)stored_last_screen());
        /* sys.lastscreen is the value loaded at boot: the power-off did not move it. */
        CHECK(model_last_screen() == (i ? inst[i - 1].code : STARTUP_SCREEN_NONE),
              "the power-off moved the loaded last screen");

        power_cycle();
        CHECK(model_last_screen() == STARTUP_SCREEN_NONE, "power_cycle() did not reset RAM");
        settings_store_init();
        CHECK(model_last_screen() == inst[i].code, "%s: last screen loaded as %u", inst[i].name,
              (unsigned)model_last_screen());
        CHECK(boot_screen() == inst[i].mode, "%s: plain image boots elsewhere", inst[i].name);
        CHECK(boot_screen() == inst[i].mode, "%s: bench image boots elsewhere", inst[i].name);
            current_mode = boot_screen();
        /* Back on the same screen, and off again there: the record already says so. */
        CHECK(settings_store_flush_ex(t + 200) == SETTINGS_FLUSH_CLEAN,
              "%s: booting back into it wrote a record", inst[i].name);
        CHECK(!power_off(t + 300), "%s: a second power-off on the same screen wrote a record", inst[i].name);
    }

    /* The record says "generator" now. A setting changed on another screen
     * (by a key or from the shell: both end in a capture) writes a record
     * that still says "generator": the byte is the stored one, not the
     * screen shown. */
    for (unsigned i = 0; i < 5; i++) {
        current_mode = every[i];
        t += 4000;
        meter_layout = (uint8_t)((meter_layout + 1u) % METER_LAYOUT_COUNT);
        CHECK(settings_store_flush(t), "a changed setting on screen %u was not written", i);
        CHECK(stored_last_screen() == STARTUP_SCREEN_SIGGEN,
              "a setting saved on screen %u moved the last screen to %u", i, (unsigned)stored_last_screen());
    }
    /* ... through the settle window too (the path a key takes). */
    current_mode = MODE_MULTIMETER;
    t += 4000;
    meter_layout = (uint8_t)((meter_layout + 1u) % METER_LAYOUT_COUNT);
    settings_store_note_change(t);
    CHECK(settings_store_service(t + 3900), "the settled change was not written");
    CHECK(stored_last_screen() == STARTUP_SCREEN_SIGGEN, "a settled save moved the last screen");
    /* A cut without a power-off (reflash, reset, flat battery): still the generator. */
    power_cycle();
    settings_store_init();
    CHECK(model_last_screen() == STARTUP_SCREEN_SIGGEN && boot_screen() == MODE_SIGNAL_GEN,
          "an unclean end on the meter did not keep the last power-off's screen");

    /* Home and Settings are not instruments: switched off there, the next boot is Home. */
    static const device_mode_t none[2] = { MODE_HOME, MODE_SETTINGS };
    for (unsigned i = 0; i < 2; i++) {
        current_mode = MODE_MULTIMETER;
        t += 4000;
        CHECK(power_off(t), "power-off on the meter wrote no record");
        current_mode = none[i];
        t += 4000;
        CHECK(power_off(t), "power-off on home/settings wrote no record");
        power_cycle();
        settings_store_init();
        CHECK(model_last_screen() == STARTUP_SCREEN_NONE && boot_screen() == MODE_HOME,
              "switched off on home/settings: not Home at boot");
    }

    /* A power-off with a pending setting: one record holds both. */
    current_mode = MODE_OSCILLOSCOPE;
    t += 4000;
    meter_submode = 6;
    settings_store_note_change(t);           /* inside the settle window */
    const uint32_t w1 = settings_store_get_status()->writes;
    CHECK(power_off(t + 50) && settings_store_get_status()->writes == w1 + 1u, "power-off with a pending change");
    power_cycle();
    settings_store_init();
    CHECK(meter_submode == 6 && model_last_screen() == STARTUP_SCREEN_SCOPE, "the pending change or the screen was lost");

    /* A fixed choice does not follow the last screen. */
    startup_mode = STARTUP_SCOPE;
    current_mode = MODE_MULTIMETER;
    t += 4000;
    CHECK(power_off(t), "fixed choice not written");
    power_cycle();
    settings_store_init();
    CHECK(model_last_screen() == STARTUP_SCREEN_METER, "the screen is recorded whatever the choice");
    CHECK(boot_screen() == MODE_OSCILLOSCOPE, "Startup = Scope followed the last screen");

    /* A record from before the byte existed, with the old default choice
     * (meter): the choice is kept, the last screen is unknown. */
    fresh_device();
    power_cycle();
    device_config_t old;
    config_init_defaults(&old);
    old.startup_mode = CONFIG_MODE_MULTIMETER;
    CHECK(old.last_screen == 0, "defaults name a last screen");
    CHECK(config_save(&old), "could not plant the old record");
    settings_store_init();
    CHECK(startup_mode == STARTUP_METER && boot_screen() == MODE_MULTIMETER,
          "an existing record lost its startup choice");
    CHECK(model_last_screen() == STARTUP_SCREEN_NONE, "old record: a last screen from nowhere");
    startup_mode = STARTUP_RESTORE;          /* its owner picks Restore in Settings ... */
    current_mode = MODE_SETTINGS;
    CHECK(settings_store_flush(1000), "Restore not written");
    current_mode = MODE_MULTIMETER;          /* ... looks at the meter, and the unit is reflashed: */
    (void)settings_store_flush(5000);
    power_cycle();
    settings_store_init();                   /* no power-off yet, so Home */
    CHECK(startup_mode == STARTUP_RESTORE && boot_screen() == MODE_HOME,
          "Restore with no power-off since does not boot to Home");
}

static void test_system_prefs_survive_a_power_cycle(void)
{
    fresh_device();
    power_cycle();
    settings_store_init();
    CHECK(sys_prefs_brightness() == 100 && sys_prefs_volume() == 1 && sys_prefs_autooff_mins() == 0,
          "factory: brightness 100, volume 1, auto-off off");

    sys_prefs_set_brightness(55);
    sys_prefs_set_volume(7);
    sys_prefs_set_autooff_mins(30);
    CHECK(settings_store_flush(1000), "changed brightness / volume / auto-off not written");

    power_cycle();
    CHECK(sys_prefs_brightness() == 100 && sys_prefs_autooff_mins() == 0, "power_cycle() did not reset RAM");
    settings_store_init();
    CHECK(sys_prefs_brightness() == 55, "brightness not restored (%u)", (unsigned)sys_prefs_brightness());
    CHECK(sys_prefs_volume() == 7, "volume not restored (%u)", (unsigned)sys_prefs_volume());
    CHECK(sys_prefs_autooff_mins() == 30, "auto-off not restored (%u)", (unsigned)sys_prefs_autooff_mins());
}

/* A v4 record written before C15 carries the old config defaults (brightness
 * 80, auto-off 30) with sys_prefs_mark 0. No UI could set them, so applying
 * them would arm a 30-minute idle power-off nobody chose. */
static void test_pre_c15_record_gets_stock_factory_prefs(void)
{
    device_config_t cfg;

    config_init_defaults(&cfg);
    cfg.display_brightness = 80;
    cfg.auto_shutdown_mins = 30;
    cfg.sound_enabled      = 1;
    cfg.sys_prefs_mark     = 0;
    sys_prefs_set_brightness(55);
    sys_prefs_set_autooff_mins(60);
    settings_store_apply(&cfg);
    CHECK(sys_prefs_autooff_mins() == 0, "legacy auto-off 30 applied (%u)", (unsigned)sys_prefs_autooff_mins());
    CHECK(sys_prefs_brightness() == 100, "legacy brightness 80 applied (%u)", (unsigned)sys_prefs_brightness());
    CHECK(sys_prefs_volume() == 1, "volume not factory 1 (%u)", (unsigned)sys_prefs_volume());

    cfg.sys_prefs_mark = CONFIG_SYS_PREFS_MARK;
    settings_store_apply(&cfg);
    CHECK(sys_prefs_autooff_mins() == 30 && sys_prefs_brightness() == 80,
          "a C15 record's prefs not applied");

    settings_store_capture(&cfg);
    CHECK(cfg.sys_prefs_mark == CONFIG_SYS_PREFS_MARK, "capture does not stamp the C15 mark");
    sys_prefs_set_brightness(SYS_BRIGHT_DEFAULT);
    sys_prefs_set_autooff_mins(0);
}

static void test_startup_mode_from_a_foreign_record_is_the_default(void)
{
    device_config_t cfg;

    CHECK(startup_mode_from_config(CONFIG_MODE_OSCILLOSCOPE) == STARTUP_SCOPE, "scope");
    CHECK(startup_mode_from_config(CONFIG_MODE_MULTIMETER) == STARTUP_METER, "meter");
    CHECK(startup_mode_from_config(CONFIG_MODE_SIGNAL_GEN) == STARTUP_SIGGEN, "siggen (stock row 3)");
    CHECK(startup_mode_from_config(CONFIG_MODE_HOME) == STARTUP_HOME, "home (stock None)");
    CHECK(startup_mode_to_config(STARTUP_HOME) == CONFIG_MODE_HOME, "to config home");
    CHECK(startup_mode_to_config(STARTUP_SIGGEN) == CONFIG_MODE_SIGNAL_GEN, "to config siggen");
    CHECK(startup_mode_from_config(CONFIG_MODE_RESTORE) == STARTUP_RESTORE, "restore");
    CHECK(startup_mode_to_config(STARTUP_RESTORE) == CONFIG_MODE_RESTORE, "to config restore");
    /* Unknown bytes read as the meter, as they did while the meter was the
     * default: adding Restore (and making it the default) moved no stored value. */
    CHECK(startup_mode_from_config(CONFIG_MODE_SETTINGS) == STARTUP_METER, "settings -> meter");
    CHECK(startup_mode_from_config(CONFIG_MODE_RESTORE + 1) == STARTUP_METER, "6 -> meter");
    CHECK(startup_mode_from_config(250) == STARTUP_METER, "garbage -> meter");

    config_init_defaults(&cfg);
    cfg.startup_mode = 77;
    cfg.meter_submode = 200;
    startup_mode = STARTUP_SCOPE;
    settings_store_apply(&cfg);
    CHECK(startup_mode == STARTUP_METER, "out-of-range startup mode applied");
    CHECK(meter_submode < METER_SUBMODE_COUNT, "out-of-range meter function applied");
    cfg.meter_submode = FPGA_METER_SUBMODE_AUTO;
    settings_store_apply(&cfg);
    CHECK(meter_submode == FPGA_METER_SUBMODE_AUTO, "Auto is a valid function");
}

static void test_boot_mode_policy(void)
{
    /* Every choice is honoured (the full table is tests/test_home_model.c's). */
    CHECK(startup_boot_mode(STARTUP_METER, 0) == MODE_MULTIMETER, "meter");
    CHECK(startup_boot_mode(STARTUP_SCOPE, 0) == MODE_OSCILLOSCOPE, "scope");
    CHECK(startup_boot_mode(STARTUP_HOME, 0) == MODE_HOME, "home");
    CHECK(startup_boot_mode(STARTUP_SIGGEN, 0) == MODE_SIGNAL_GEN, "siggen");
    CHECK(startup_boot_mode(STARTUP_RESTORE, STARTUP_SCREEN_METER) == MODE_MULTIMETER, "restore");
    CHECK(startup_mode_to_config(STARTUP_SCOPE) == CONFIG_MODE_OSCILLOSCOPE, "to config scope");
    CHECK(startup_mode_to_config(STARTUP_METER) == CONFIG_MODE_MULTIMETER, "to config meter");
}

static void test_presses_that_change_nothing_never_write(void)
{
    fresh_device();
    power_cycle();
    settings_store_init();

    uint32_t programs = model.programs;
    uint32_t writes0  = settings_store_get_status()->writes;   /* status is cumulative */
    for (uint32_t t = 0; t < 100; t++) {
        settings_store_note_change(t * 1000u);
        (void)settings_store_service(t * 1000u);
    }
    CHECK(model.programs == programs, "idle presses wrote to flash (%u -> %u)",
          programs, model.programs);
    CHECK(model.erases == 0, "idle presses erased flash");
    CHECK(settings_store_get_status()->writes == writes0, "idle presses counted as writes");
}

static void test_a_change_undone_before_settling_costs_nothing(void)
{
    fresh_device();
    power_cycle();
    settings_store_init();
    uint32_t programs = model.programs;

    scope_state_t *ss = scope_state_get();
    uint8_t original = ss->ch1.vdiv_idx;

    ss->ch1.vdiv_idx = (uint8_t)(original + 1u);
    settings_store_note_change(1000);

    ss->ch1.vdiv_idx = original;              /* user changed their mind */
    settings_store_note_change(1500);

    CHECK(!settings_store_service(9000), "an undone change was still written");
    CHECK(!settings_store_flush(9000), "an undone change was still flushed");
    CHECK(model.programs == programs, "an undone change wrote to flash");
}

static void test_flush_ignores_the_settle_window(void)
{
    fresh_device();
    power_cycle();
    settings_store_init();

    scope_state_t *ss = scope_state_get();
    ss->timebase_idx = 3;

    /* This is the power-off / mode-change path: the change is 1 ms old and
     * must still reach flash. */
    CHECK(settings_store_flush(1), "flush did not write a fresh change");

    power_cycle();
    settings_store_init();
    CHECK(scope_state_get()->timebase_idx == 3, "flushed value did not survive");
}

static void test_corrupt_record_cannot_produce_an_out_of_range_index(void)
{
    fresh_device();
    power_cycle();

    /* A record that passes CRC32 and passes the config checksum, but whose
     * indices are nonsense — an older layout, or a bit flip the byte-sum
     * checksum happens not to catch. Applying it unclamped would index
     * vdiv_table[200] and theme[99]. */
    device_config_t cfg;
    config_init_defaults(&cfg);
    cfg.scope_ch1_vdiv      = 200;
    cfg.scope_ch2_vdiv      = 255;
    cfg.scope_timebase      = 99;
    cfg.scope_trigger_mode  = 77;
    cfg.scope_trigger_edge  = 5;
    cfg.scope_trigger_source = 9;
    cfg.scope_ch1_coupling  = 40;
    cfg.scope_ch1_probe     = 6;
    cfg.theme               = 99;
    cfg.math_op             = 88;
    cfg.meter_submode       = 200;
    cfg.meter_layout        = 60;
    cfg.scope_trigger_level = 30000;
    cfg.meas_ch1_mask       = 0xFFFF;
    cfg.meas_ch2_mask       = 0xF001;
    cfg.checksum = config_compute_checksum(&cfg);
    CHECK(config_validate(&cfg), "the forged record must be internally valid");

    uint8_t payload[sizeof cfg];
    memcpy(payload, &cfg, sizeof payload);
    forge_record(0, payload, (uint16_t)sizeof payload, crc32_of(payload, sizeof payload));

    settings_store_init();
    CHECK(settings_store_get_status()->load_result == CONFIG_LOAD_OK,
          "the record should load — it is valid, just insane");

    const scope_state_t *ss = scope_state_get();
    CHECK(ss->ch1.vdiv_idx < VDIV_COUNT, "ch1 vdiv index %u out of range", ss->ch1.vdiv_idx);
    CHECK(ss->ch2.vdiv_idx < VDIV_COUNT, "ch2 vdiv index %u out of range", ss->ch2.vdiv_idx);
    CHECK(ss->timebase_idx < TIMEBASE_COUNT, "timebase index %u out of range", ss->timebase_idx);
    CHECK(ss->trigger.mode < TRIG_COUNT, "trigger mode out of range");
    CHECK(ss->trigger.edge < TRIG_EDGE_COUNT, "trigger edge out of range");
    CHECK(ss->trigger.source < TRIG_SRC_COUNT, "trigger source out of range");
    CHECK(ss->ch1.coupling < COUPLING_COUNT, "coupling out of range");
    CHECK(ss->ch1.probe < PROBE_COUNT, "probe out of range");
    CHECK(theme_get_id() < THEME_COUNT, "theme id out of range");
    CHECK(math_op < MATH_COUNT, "math op out of range");
    CHECK(meter_submode < METER_SUBMODE_COUNT, "meter submode out of range");
    CHECK(meter_layout < METER_LAYOUT_COUNT, "meter layout out of range");
    CHECK(meas_select_get(0) == SCOPE_PRM_ALL_MASK && meas_select_get(1) == 0x001u,
          "measurement masks not cut to the 12 (0x%03X 0x%03X)", meas_select_get(0), meas_select_get(1));
    CHECK(scope_state_get()->prm_mask == SCOPE_PRM_ALL_MASK,
          "prm_mask (the badges' copy) holds 0x%04X", scope_state_get()->prm_mask);
    CHECK(ss->trigger.level <= 103 && ss->trigger.level >= -103,
          "trigger level %d not clamped", ss->trigger.level);

    /*
     * A restored index is usable by whatever consumes it.
     *
     * This used to index vdiv_table / timebase_table, both of which were
     * removed on 2026-08-18 when volts/div and time/div became derived from
     * bench measurements rather than nominal strings. The intent is unchanged
     * — the consumers are. Both label calls must produce a NUL-terminated
     * string for any index the store can hand back, including the ranges and
     * codes that have no calibration (those legitimately return "--").
     */
    char lbl[16];
    memset(lbl, 0x7F, sizeof(lbl));
    scope_cal_range_label(1u, ss->ch1.vdiv_idx, lbl, sizeof(lbl));
    CHECK(memchr(lbl, '\0', sizeof(lbl)) != NULL,
          "restored ch1 vdiv index %u produced an unterminated label",
          ss->ch1.vdiv_idx);

    memset(lbl, 0x7F, sizeof(lbl));
    scope_cal_range_label(2u, ss->ch2.vdiv_idx, lbl, sizeof(lbl));
    CHECK(memchr(lbl, '\0', sizeof(lbl)) != NULL,
          "restored ch2 vdiv index %u produced an unterminated label",
          ss->ch2.vdiv_idx);

    memset(lbl, 0x7F, sizeof(lbl));
    scope_timebase_label(ss->timebase_idx, lbl, sizeof(lbl));
    CHECK(memchr(lbl, '\0', sizeof(lbl)) != NULL,
          "restored timebase code %u produced an unterminated label",
          ss->timebase_idx);
}

/* If the settings region cannot be written — not blank, flash failing, table
 * wrong — the store must not re-attempt the save on every press. Each attempt
 * scans the whole log in short SPI reads, so an unwritable device would spend
 * ~100 ms of SPI2 traffic per keypress achieving nothing. */
static void test_flush_outcome_tells_saved_from_clean_from_failed(void)
{
    /* The shell prints this to the operator ("startup=Meter (saved)"): a
     * refused write must never read as a save, and "nothing to write" must not
     * read as a failure. */
    fresh_device();
    power_cycle();
    settings_store_init();

    CHECK(settings_store_flush_ex(10) == SETTINGS_FLUSH_CLEAN, "untouched device is clean");
    scope_state_get()->timebase_idx = 4;
    CHECK(settings_store_flush_ex(20) == SETTINGS_FLUSH_SAVED, "a changed setting is saved");
    CHECK(settings_store_flush_ex(30) == SETTINGS_FLUSH_CLEAN, "a second flush has nothing to do");

    /* Unwritable settings region: first attempt FAILED, then BLOCKED. */
    model_blank();
    CHECK(flash_regions_init_table(&model_backend, hostile_settings_readonly(),
                                   FLASH_REGION_COUNT) == FLASH_REGION_OK, "hostile table");
    theme_init(THEME_DARK_BLUE);
    scope_state_init(scope_state_get());
    (void)settings_store_load_and_apply();
    scope_state_get()->timebase_idx = 7;
    CHECK(settings_store_flush_ex(100) == SETTINGS_FLUSH_FAILED, "refused write is FAILED");
    CHECK(settings_store_flush_ex(200) == SETTINGS_FLUSH_BLOCKED, "retry is BLOCKED");
    CHECK(!settings_store_flush(300), "bool flush agrees: not written");

    CHECK(strstr(settings_flush_outcome_text(SETTINGS_FLUSH_SAVED), "NOT") == NULL, "saved text");
    CHECK(strstr(settings_flush_outcome_text(SETTINGS_FLUSH_CLEAN), "NOT") == NULL, "clean text");
    CHECK(strstr(settings_flush_outcome_text(SETTINGS_FLUSH_FAILED), "NOT saved") != NULL, "failed text");
    CHECK(strstr(settings_flush_outcome_text(SETTINGS_FLUSH_BLOCKED), "NOT saved") != NULL, "blocked text");
    fresh_device();
}

static void test_a_failing_write_is_not_retried_on_every_press(void)
{
    model_blank();
    config_persist_stats_reset();
    CHECK(flash_regions_init_table(&model_backend, hostile_settings_readonly(),
                                   FLASH_REGION_COUNT) == FLASH_REGION_OK,
          "hostile table should be structurally valid");

    theme_init(THEME_DARK_BLUE);
    scope_state_init(scope_state_get());
    (void)settings_store_load_and_apply();

    uint32_t failures0 = settings_store_get_status()->write_failures;

    scope_state_get()->timebase_idx = 7;              /* one change */
    settings_store_note_change(1000);
    CHECK(!settings_store_service(9000), "the write should have failed");

    for (uint32_t t = 10; t < 60; t++) {             /* fifty more presses */
        settings_store_note_change(t * 1000u);
        CHECK(!settings_store_service(t * 1000u), "a blocked write reported success");
        CHECK(!settings_store_flush(t * 1000u), "a blocked flush reported success");
    }

    CHECK(settings_store_get_status()->write_failures == failures0 + 1,
          "one change should cost one failed attempt, not one per press (saw %u)",
          settings_store_get_status()->write_failures - failures0);

    /* A NEW change is worth another attempt. */
    scope_state_get()->timebase_idx = 8;
    settings_store_note_change(61000);
    CHECK(!settings_store_service(70000), "still unwritable");
    CHECK(settings_store_get_status()->write_failures == failures0 + 2,
          "a new change must re-arm the attempt");

    fresh_device();
}

/* UI round 1 (R1-A): the Parameter Measurement page's per-channel selection
 * is a setting like any other. */
static void test_measurement_selection_survives_a_power_cycle(void)
{
    device_config_t d;
    config_init_defaults(&d);
    CHECK(d.meas_ch1_mask == MEAS_SELECT_CH1_DEFAULT && d.meas_ch2_mask == MEAS_SELECT_CH2_DEFAULT,
          "config defaults 0x%03X/0x%03X are not meas_select's 0x%03X/0x%03X",
          d.meas_ch1_mask, d.meas_ch2_mask, MEAS_SELECT_CH1_DEFAULT, MEAS_SELECT_CH2_DEFAULT);

    fresh_device();
    power_cycle();
    settings_store_init();
    CHECK(meas_select_get(0) == MEAS_SELECT_CH1_DEFAULT && meas_select_get(1) == MEAS_SELECT_CH2_DEFAULT,
          "a first boot shows 0x%03X/0x%03X, not the defaults", meas_select_get(0), meas_select_get(1));

    meas_select_set(0, (uint16_t)((1u << SCOPE_PRM_VMAX) | (1u << SCOPE_PRM_VMIN)));
    meas_select_set(1, SCOPE_PRM_ALL_MASK);
    settings_store_note_change(1000);
    CHECK(settings_store_service(4000), "a selection change was not written");

    power_cycle();
    CHECK(meas_select_get(1) == MEAS_SELECT_CH2_DEFAULT, "power_cycle() did not reset CH2's RAM copy");
    settings_store_init();
    CHECK(meas_select_get(0) == ((1u << SCOPE_PRM_VMAX) | (1u << SCOPE_PRM_VMIN)),
          "CH1 selection not restored (0x%03X)", meas_select_get(0));
    CHECK(meas_select_get(1) == SCOPE_PRM_ALL_MASK, "CH2 selection not restored (0x%03X)", meas_select_get(1));
}

/* A v4 record (the layout every device ran until v5) as v4 wrote it: v5's
 * first CONFIG_V4_SIZE - 4 bytes, version 4, its byte-sum after them. */
static void forge_v4_record(const device_config_t *v5, bool break_checksum)
{
    uint8_t p[CONFIG_V4_SIZE];
    const uint32_t body = CONFIG_V4_SIZE - 4u;
    memcpy(p, v5, body);
    const uint16_t v4 = 4;
    memcpy(p + offsetof(device_config_t, version), &v4, sizeof v4);
    uint32_t sum = 0;
    for (uint32_t i = 0; i < body; i++) sum += p[i];
    if (break_checksum) sum ^= 1u;
    memcpy(p + body, &sum, sizeof sum);
    forge_record(0, p, (uint16_t)sizeof p, crc32_of(p, sizeof p));
}

/* A v5 record (the layout every device ran until v6) as v5 wrote it: v6's
 * first CONFIG_V5_SIZE - 4 bytes, version 5, its byte-sum after them. */
static void forge_v5_record(const device_config_t *v6, bool break_checksum, uint16_t version)
{
    uint8_t p[CONFIG_V5_SIZE];
    const uint32_t body = CONFIG_V5_SIZE - 4u;
    memcpy(p, v6, body);
    memcpy(p + offsetof(device_config_t, version), &version, sizeof version);
    uint32_t sum = 0;
    for (uint32_t i = 0; i < body; i++) sum += p[i];
    if (break_checksum) sum ^= 1u;
    memcpy(p + body, &sum, sizeof sum);
    forge_record(0, p, (uint16_t)sizeof p, crc32_of(p, sizeof p));
}

static void test_a_v5_record_is_upgraded_not_dropped(void)
{
    CHECK(sizeof(device_config_t) == CONFIG_V5_SIZE + 4u, "v6 is v5 plus the acquisition mode (and padding)");
    CHECK(CONFIG_V5_SIZE == CONFIG_V4_SIZE + 4u, "v5 is v4 plus the two masks");

    fresh_device();
    device_config_t c;
    config_init_defaults(&c);
    c.scope_ch1_vdiv = 8;
    c.theme = THEME_NIGHT_RED;
    c.meas_ch2_mask = SCOPE_PRM_ALL_MASK;
    c.scope_acq_mode = 1u;                   /* not in a v5 record: must not come through */
    forge_v5_record(&c, false, 5u);

    device_config_t loaded;
    memset(&loaded, 0x5A, sizeof loaded);
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_OK);
    CHECK(config_validate(&loaded), "the upgraded record must validate as v6");
    CHECK(loaded.version == CONFIG_VERSION, "upgraded record says version %u", loaded.version);
    CHECK(loaded.scope_ch1_vdiv == 8 && loaded.theme == THEME_NIGHT_RED && loaded.meas_ch2_mask == SCOPE_PRM_ALL_MASK,
          "v5 settings lost in the upgrade");
    CHECK(loaded.scope_acq_mode == 0u, "the acquisition mode must come up on its default, normal (%u)",
          loaded.scope_acq_mode);

    /* Through the store, as at boot. */
    power_cycle();
    settings_store_init();
    CHECK(scope_state_get()->ch1.vdiv_idx == 8 && scope_state_get()->acq_mode == 0u,
          "the store did not apply the upgraded v5 settings");

    /* A damaged v5 record is still refused, and so is a 60-byte record that does not say version 5. */
    fresh_device();
    forge_v5_record(&c, true, 5u);
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_INVALID);
    CHECK(loaded.scope_ch1_vdiv == 3, "a v5 record with a bad checksum was applied");
    fresh_device();
    forge_v5_record(&c, false, 4u);
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_INVALID);
    CHECK(loaded.scope_ch1_vdiv == 3, "a 60-byte record saying version 4 was upgraded as if v5");
}

/* tb.acq is saved and comes back after a power cycle, like trig.mode beside it. */
static void test_acquisition_mode_survives_a_power_cycle(void)
{
    fresh_device();
    power_cycle();
    settings_store_init();
    CHECK(scope_state_get()->acq_mode == 0u, "a first boot acquires %u, not normal", scope_state_get()->acq_mode);
    scope_state_get()->acq_mode = 1u;
    settings_store_note_change(1000);
    CHECK(settings_store_service(4000), "an acquisition mode change was not written");
    power_cycle();
    CHECK(scope_state_get()->acq_mode == 0u, "power_cycle() did not reset the RAM copy");
    settings_store_init();
    CHECK(scope_state_get()->acq_mode == 1u, "tb.acq peak not restored (%u)", scope_state_get()->acq_mode);
    device_config_t loaded;
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_OK);
    CHECK(loaded.scope_acq_mode == 1u, "the record holds %u", loaded.scope_acq_mode);
    /* a value no firmware writes loads the default */
    loaded.scope_acq_mode = 7u;
    loaded.checksum = config_compute_checksum(&loaded);
    fresh_device();
    forge_record(0, (const uint8_t *)&loaded, (uint16_t)sizeof loaded, crc32_of((const uint8_t *)&loaded, sizeof loaded));
    power_cycle();
    settings_store_init();
    CHECK(scope_state_get()->acq_mode == 0u, "an out-of-range acquisition mode loaded as %u", scope_state_get()->acq_mode);
}

static void test_a_v4_record_is_upgraded_not_dropped(void)
{

    fresh_device();
    device_config_t c;
    config_init_defaults(&c);
    c.scope_ch1_vdiv = 8;
    c.theme = THEME_NIGHT_RED;
    c.siggen_duty = 25;
    c.meter_layout = METER_LAYOUT_STATS;
    forge_v4_record(&c, false);

    device_config_t loaded;
    memset(&loaded, 0x5A, sizeof loaded);
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_OK);
    CHECK(config_validate(&loaded), "the upgraded record must validate as the current version");
    CHECK(loaded.version == CONFIG_VERSION, "upgraded record says version %u", loaded.version);
    CHECK(loaded.scope_ch1_vdiv == 8 && loaded.theme == THEME_NIGHT_RED &&
          loaded.siggen_duty == 25 && loaded.meter_layout == METER_LAYOUT_STATS,
          "v4 settings lost in the upgrade");
    CHECK(loaded.meas_ch1_mask == MEAS_SELECT_CH1_DEFAULT && loaded.meas_ch2_mask == MEAS_SELECT_CH2_DEFAULT,
          "the new fields must come up on their defaults (0x%03X/0x%03X)",
          loaded.meas_ch1_mask, loaded.meas_ch2_mask);

    /* Through the store, as at boot. */
    power_cycle();
    settings_store_init();
    CHECK(scope_state_get()->ch1.vdiv_idx == 8 && theme_get_id() == THEME_NIGHT_RED,
          "the store did not apply the upgraded v4 settings");

    /* A damaged v4 record is still refused. */
    fresh_device();
    forge_v4_record(&c, true);
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_INVALID);
    CHECK(loaded.scope_ch1_vdiv == 3, "a v4 record with a bad checksum was applied");

    /* So is a 56-byte record that does not say version 4 (a v3 is a
     * different layout of the same size). */
    fresh_device();
    {
        uint8_t p[CONFIG_V4_SIZE];
        const uint32_t body = CONFIG_V4_SIZE - 4u;
        memcpy(p, &c, body);
        const uint16_t v3 = 3;
        memcpy(p + offsetof(device_config_t, version), &v3, sizeof v3);
        uint32_t sum = 0;
        for (uint32_t i = 0; i < body; i++) sum += p[i];
        memcpy(p + body, &sum, sizeof sum);
        forge_record(0, p, (uint16_t)sizeof p, crc32_of(p, sizeof p));
    }
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_INVALID);
    CHECK(loaded.scope_ch1_vdiv == 3, "a 56-byte v3 record was upgraded as if v4");
}

static void test_capture_apply_round_trip_is_symmetric(void)
{
    /* Every field capture() writes must be one apply() restores; a field on
     * only one side is a setting that silently does not persist. */
    fresh_device();
    power_cycle();

    scope_state_t *ss = scope_state_get();
    ss->ch1.enabled = false;
    ss->ch1.vdiv_idx = 1;
    ss->ch1.coupling = COUPLING_GND;
    ss->ch1.probe = PROBE_10X;
    ss->ch1.bw_limit = true;
    ss->ch2.enabled = false;
    ss->ch2.vdiv_idx = 9;
    ss->ch2.coupling = COUPLING_AC;
    ss->ch2.probe = PROBE_10X;
    ss->ch2.bw_limit = true;
    ss->timebase_idx = 20;
    ss->trigger.mode = TRIG_SINGLE;
    ss->trigger.edge = TRIG_FALLING;
    ss->trigger.source = TRIG_SRC_CH2;
    ss->trigger.level = 42;
    theme_set(THEME_HIGH_CONTRAST);
    math_enabled = true;
    math_op = MATH_SUB;
    meter_submode = 7;
    meter_layout = METER_LAYOUT_FUSE;
    meas_select_set(0, 0x0A5Au & SCOPE_PRM_ALL_MASK);
    meas_select_set(1, 0x0F00u);

    device_config_t cfg;
    config_init_defaults(&cfg);
    settings_store_capture(&cfg);

    /* Wipe live state, then put it back from the captured config only. */
    scope_state_init(scope_state_get());
    theme_init(THEME_DARK_BLUE);
    math_enabled = false; math_op = 0; meter_submode = 0; meter_layout = 0;
    meas_select_defaults();

    settings_store_apply(&cfg);

    ss = scope_state_get();
    /* Channel enables are NOT persisted (parity C2): a CH2-off must not
     * come back silently after a power cycle. Both are on after apply. */
    CHECK(ss->ch1.enabled && ss->ch2.enabled, "channel enables must boot on, not be restored");
    CHECK(cfg.scope_ch1_enabled && cfg.scope_ch2_enabled, "capture must not store a channel off");
    CHECK(ss->ch1.vdiv_idx == 1 && ss->ch2.vdiv_idx == 9, "vdiv lost");
    CHECK(ss->ch1.coupling == COUPLING_GND && ss->ch2.coupling == COUPLING_AC, "coupling lost");
    CHECK(ss->ch1.probe == PROBE_10X && ss->ch2.probe == PROBE_10X, "probe lost");
    CHECK(ss->ch1.bw_limit && ss->ch2.bw_limit, "bw limit lost");
    CHECK(ss->timebase_idx == 20, "timebase lost");
    CHECK(ss->trigger.mode == TRIG_SINGLE, "trigger mode lost");
    CHECK(ss->trigger.edge == TRIG_FALLING, "trigger edge lost");
    CHECK(ss->trigger.source == TRIG_SRC_CH2, "trigger source lost");
    CHECK(ss->trigger.level == 42, "trigger level lost");
    CHECK(theme_get_id() == THEME_HIGH_CONTRAST, "theme lost");
    CHECK(math_enabled && math_op == MATH_SUB, "math settings lost");
    CHECK(meter_submode == 7, "meter submode lost");
    CHECK(meter_layout == METER_LAYOUT_FUSE, "meter layout lost");
    CHECK(meas_select_get(0) == (0x0A5Au & SCOPE_PRM_ALL_MASK), "CH1 measurement selection lost");
    CHECK(meas_select_get(1) == 0x0F00u, "CH2 measurement selection lost");
}

/* ═══════════════════════════════════════════════════════════════════
 * Shared by sections 6-9
 * ═══════════════════════════════════════════════════════════════════ */

/* One record slot: header + config payload padded to 4 (68 B at v5). */
#define REC_SLOT  (REC_HDR_SIZE + ((uint32_t)(sizeof(device_config_t) + 3u) & ~3u))

/* Header layout (flash_regions.c, "Append log"): magic u16, len u16, crc u32.
 * A cut that lands at or after this many header bytes leaves a header whose
 * magic and length are both readable. */
#define HDR_MAGIC_AND_LEN_BYTES  4u

/* Distinctive ch1 volts/div codes, none of them the config default (3). */
#define MARK_A  1u      /* an older good record                       */
#define MARK_B  7u      /* the damaged / torn record: must never load */
#define MARK_C  4u      /* a newer good record                        */

/* Boot: RAM state gone, store re-initialised from whatever the chip holds. */
static void boot(void)
{
    power_cycle();
    settings_store_init();
}

static uint8_t default_ch1_vdiv(void)
{
    device_config_t d;
    config_init_defaults(&d);
    return d.scope_ch1_vdiv;
}

static bool slot_is_blank(uint32_t offset)
{
    const uint8_t *p = model.mem + settings_start() + offset;
    for (uint32_t i = 0; i < REC_SLOT; i++) {
        if (p[i] != 0xFFu) return false;
    }
    return true;
}

static uint32_t settings_capacity(void)
{
    return flash_region_get(FLASH_REGION_SETTINGS)->length / REC_SLOT;
}

/* A stamped, valid config told apart from the others by ch1 vdiv alone. */
static device_config_t marked_config(uint8_t ch1_vdiv)
{
    device_config_t c;
    config_init_defaults(&c);
    c.scope_ch1_vdiv = ch1_vdiv;
    c.checksum = config_compute_checksum(&c);
    return c;
}

static uint32_t forge_config(uint32_t offset, const device_config_t *c)
{
    uint8_t payload[sizeof *c];
    memcpy(payload, c, sizeof payload);
    return forge_record(offset, payload, (uint16_t)sizeof payload,
                        crc32_of(payload, sizeof payload));
}

/* Was `c` a whole, CRC-valid record in the settings log of `image` (a chip
 * snapshot)? Walks the REC_SLOT grid every record this suite writes sits on. */
static bool record_existed_in(const uint8_t *image, const device_config_t *c)
{
    const flash_region_t *set = flash_region_get(FLASH_REGION_SETTINGS);
    for (uint32_t off = 0; off + REC_SLOT <= set->length; off += REC_SLOT) {
        const uint8_t *rec = image + set->start + off;
        uint32_t magic = (uint32_t)rec[0] | ((uint32_t)rec[1] << 8);
        uint32_t len   = (uint32_t)rec[2] | ((uint32_t)rec[3] << 8);
        uint32_t crc   = (uint32_t)rec[4] | ((uint32_t)rec[5] << 8) |
                         ((uint32_t)rec[6] << 16) | ((uint32_t)rec[7] << 24);
        if (magic != REC_MAGIC || len != sizeof *c) continue;
        if (crc32_of(rec + REC_HDR_SIZE, len) != crc) continue;
        if (memcmp(rec + REC_HDR_SIZE, c, sizeof *c) == 0) return true;
    }
    return false;
}

/* The save a compaction cut interrupts: MARK_B, made unique with a trigger
 * level fill_log() never writes. fill_log() walks ch1 vdiv through every code,
 * so MARK_B alone is no marker there — its record i = 157 (vdiv 7, timebase 10)
 * is byte-identical to marked_config(MARK_B). */
static device_config_t compaction_cut_config(void)
{
    device_config_t c = marked_config(MARK_B);
    c.scope_trigger_level = -77;
    c.checksum = config_compute_checksum(&c);
    return c;
}

/* The boot after a compaction was cut, by whatever means. The config that
 * loads is never the save that was cut, and is either defaults on an empty log
 * or a record that was in the log, whole and CRC-valid, before the compaction
 * began (`before`). Which of the two is NOT pinned: it depends on the order the
 * region is erased in (high-to-low since the #58 fix). */
static void check_boot_after_compaction_cut(const uint8_t *before, const device_config_t *cut_cfg,
                                            const char *what)
{
    device_config_t loaded;
    config_load_result_t r = config_load_or_defaults(&loaded);

    /* If a fix ever writes the new record BEFORE erasing (copy-forward), a
     * complete MARK_B could legitimately survive a later cut; revisit this
     * line then. With erase-then-append it can only be a half-written one. */
    CHECK(memcmp(&loaded, cut_cfg, sizeof loaded) != 0,
          "%s: the save that was cut (MARK_B) is what loaded", what);
    if (r == CONFIG_LOAD_OK) {
        CHECK(record_existed_in(before, &loaded),
              "%s: loaded a record (vdiv %u, timebase %u, level %d) that was not in the log "
              "before the compaction", what, loaded.scope_ch1_vdiv, loaded.scope_timebase,
              loaded.scope_trigger_level);
    } else {
        device_config_t defaults;
        config_init_defaults(&defaults);
        CHECK(r == CONFIG_LOAD_EMPTY, "%s: load result \"%s\", expected \"%s\" (defaults) or "
              "\"%s\" (a pre-compaction record)", what, config_load_result_name(r),
              config_load_result_name(CONFIG_LOAD_EMPTY), config_load_result_name(CONFIG_LOAD_OK));
        CHECK(memcmp(&loaded, &defaults, sizeof loaded) == 0,
              "%s: not loaded, and not left on defaults either", what);
    }
}

/* The power died inside an erase (model_cut_power_inside_erase) and left that
 * sector half erased: in the settings region, changed, not blank, and with no
 * slot that held a record still parsing as one or as blank. A cut that landed
 * nowhere — or that the model quietly completed or skipped — fails here. */
static void check_erase_cut_landed(const uint8_t *before, const char *what)
{
    const flash_region_t *set = flash_region_get(FLASH_REGION_SETTINGS);
    const uint32_t sec = cut_report.disturbed_sector;
    CHECK(sec != UINT32_MAX, "%s: the power did not die inside an erase", what);
    if (sec == UINT32_MAX) return;
    CHECK(sec >= set->start && sec + FLASH_REGION_SECTOR_SIZE <= set->start + set->length,
          "%s: the cut erase 0x%X is outside the settings region", what, sec);

    bool blank = true;
    for (uint32_t i = 0; i < FLASH_REGION_SECTOR_SIZE; i++) {
        if (model.mem[sec + i] != 0xFFu) { blank = false; break; }
    }
    CHECK(!blank, "%s: the cut sector 0x%X reads blank — the erase finished", what, sec);
    CHECK(memcmp(model.mem + sec, before + sec, FLASH_REGION_SECTOR_SIZE) != 0,
          "%s: the cut sector 0x%X is unchanged — the erase never started", what, sec);
    /* Slots sit on a grid from the region's start, which does not line up with
     * a later sector's start: begin at the first slot inside this sector. */
    const uint32_t into_slot = (sec - set->start) % REC_SLOT;
    const uint32_t first_slot = into_slot ? REC_SLOT - into_slot : 0u;
    uint32_t readable = 0, examined = 0, first = UINT32_MAX;
    for (uint32_t off = first_slot; off + 1u < FLASH_REGION_SECTOR_SIZE; off += REC_SLOT) {
        const uint8_t *was = before + sec + off, *now = model.mem + sec + off;
        if ((was[0] | (was[1] << 8)) != REC_MAGIC) continue;     /* held no record */
        examined++;
        uint32_t magic = (uint32_t)now[0] | ((uint32_t)now[1] << 8);
        if (magic == REC_MAGIC || magic == 0xFFFFu) {
            readable++;
            if (first == UINT32_MAX) first = sec + off;
        }
    }
    CHECK(examined > 0, "%s: no record header of the cut sector was examined", what);
    CHECK(readable == 0, "%s: %u slot(s) of the cut sector still read as a record header "
          "or as blank (first 0x%X)", what, readable, first);
}

/* After a boot on a torn or damaged log: three separate changes, then a power
 * cycle. Some save must succeed, and the newest change must be what comes back. */
static void check_later_saves_survive(const char *what)
{
    bool any_saved = false;
    for (uint8_t k = 0; k < 3; k++) {          /* three separate changes */
        scope_state_get()->ch1.vdiv_idx = (uint8_t)(MARK_C + k);
        any_saved |= settings_store_flush(3000u + k);
    }
    CHECK(any_saved, "%s: no later save succeeded (last save status %d = %s)", what,
          (int)config_persist_stats()->last_save_status,
          flash_region_strerror((flash_region_status_t)
                                config_persist_stats()->last_save_status));

    boot();
    CHECK(scope_state_get()->ch1.vdiv_idx == MARK_C + 2u,
          "%s: the newest change did not survive a power cycle (booted on vdiv %u)",
          what, scope_state_get()->ch1.vdiv_idx);
}

/* ═══════════════════════════════════════════════════════════════════
 * 6. Damage anywhere in the log
 *
 * Section 2 damages only the NEWEST record. Here the damaged record B sits
 * either between two good ones ([A][B][C]) or at the end ([A][B]), for every
 * kind of damage the scanner distinguishes.
 *
 * THE INVARIANT, for every row: B is never applied, and the device boots with
 * CONFIG_LOAD_OK on a good record that is in the log (A, or C when there is
 * one). Two rows are held to more than that, because the firmware documents
 * more for them:
 *   - a CRC failure (payload bit flip) is SKIPPED by the length in the header
 *     (flash_regions.c, "Append log"; log_scan()), so mid-log the newest good
 *     record C must win, not A;
 *   - a record that passes CRC32 but fails the config's own magic / version /
 *     checksum: the region layer hands back the newest CRC-valid record and
 *     config.c validates only that one. Mid-log that is C, which loads. At the
 *     end of the log it is B itself, and config.h says what follows ("Anything
 *     that fails either check falls back to defaults"): defaults with
 *     CONFIG_LOAD_INVALID — accepted there, as is A, should the load path ever
 *     learn to fall back to an older record.
 *
 * ROWS THAT SIT ON A LIMIT, not on correct behaviour: damaged magic, zero
 * length, length over the max, plausible-but-wrong length. log_scan() STOPS at
 * each of them — an unparsable header, or a wrong length that steps into the
 * middle of the next record and finds no magic — so the device boots on A and
 * the newer good record C is unreachable. (The worse half, every later save
 * refused, was #57 and is fixed: the next save compacts; section 9.) A is
 * accepted for those rows only because it is not B; a scanner that reaches C
 * stays green, and nothing here should be read as saying A is the right answer
 * mid-log.
 * ═══════════════════════════════════════════════════════════════════ */

typedef enum {
    DMG_PAYLOAD_BIT,        /* one payload bit flipped: CRC32 fails          */
    DMG_MAGIC,              /* header magic damaged                          */
    DMG_LEN_ZERO,           /* header length 0                               */
    DMG_LEN_OVER_MAX,       /* header length > FLASH_REGION_RECORD_MAX       */
    DMG_LEN_PLAUSIBLE,      /* header length sane, but not what was written  */
    DMG_CONFIG_CHECKSUM,    /* CRC32 good, config checksum bad               */
} damage_t;

static const struct {
    damage_t    kind;
    const char *name;
    bool        mid_needs_c;        /* [A][B][C]: documented to reach C        */
    bool        end_may_default;    /* [A][B]: documented fallback to defaults */
} DAMAGE_CASES[] = {
    { DMG_PAYLOAD_BIT,     "payload bit flip",           true,  false },
    { DMG_MAGIC,           "damaged magic",              false, false },  /* limit */
    { DMG_LEN_ZERO,        "zero length",                false, false },  /* limit */
    { DMG_LEN_OVER_MAX,    "length over the record max", false, false },  /* limit */
    { DMG_LEN_PLAUSIBLE,   "plausible but wrong length", false, false },  /* limit */
    { DMG_CONFIG_CHECKSUM, "CRC good, checksum bad",     true,  true  },
};

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

/* Write record B (ch1 vdiv = MARK_B) at `offset`, damaged as `kind`. Returns
 * the offset of the slot after it, as the undamaged record would occupy. */
static uint32_t forge_damaged(uint32_t offset, damage_t kind)
{
    device_config_t b = marked_config(MARK_B);
    if (kind == DMG_CONFIG_CHECKSUM) {
        b.meter_layout = 2;                 /* mutate AFTER checksumming */
    }
    uint32_t next = forge_config(offset, &b);
    uint8_t *rec = model.mem + settings_start() + offset;

    switch (kind) {
    case DMG_PAYLOAD_BIT:
        /* Not the vdiv byte: if B were applied anyway, MARK_B must show. */
        rec[REC_HDR_SIZE + offsetof(device_config_t, language)] ^= 0x04u;
        break;
    case DMG_MAGIC:
        rec[1] ^= 0x80u;
        break;
    case DMG_LEN_ZERO:
        put_le16(rec + 2, 0u);
        break;
    case DMG_LEN_OVER_MAX:
        put_le16(rec + 2, (uint16_t)(FLASH_REGION_RECORD_MAX + 1u));
        break;
    case DMG_LEN_PLAUSIBLE:
        put_le16(rec + 2, (uint16_t)(sizeof(device_config_t) - 4u));
        break;
    case DMG_CONFIG_CHECKSUM:
        break;
    }
    return next;
}

static void check_damage_case(unsigned row, bool mid_log)
{
    fresh_device();

    device_config_t a = marked_config(MARK_A);
    device_config_t c = marked_config(MARK_C);
    uint32_t off = forge_config(0, &a);
    off = forge_damaged(off, DAMAGE_CASES[row].kind);
    if (mid_log) {
        (void)forge_config(off, &c);
    }
    uint8_t *snap = snapshot();

    boot();

    const char *name  = DAMAGE_CASES[row].name;
    const char *where = mid_log ? "mid-log" : "end of log";
    const uint8_t got = scope_state_get()->ch1.vdiv_idx;
    const config_load_result_t res = settings_store_get_status()->load_result;
    const bool ok          = (res == CONFIG_LOAD_OK);
    const bool on_a        = ok && got == MARK_A;
    const bool on_c        = ok && mid_log && got == MARK_C;
    const bool on_defaults = res == CONFIG_LOAD_INVALID && got == default_ch1_vdiv();

    CHECK(got != MARK_B, "%s, %s: the damaged record was applied (vdiv %u)", name, where, got);
    if (mid_log && DAMAGE_CASES[row].mid_needs_c) {
        CHECK(on_c, "%s, %s: booted on vdiv %u (\"%s\"), expected the newer good record C "
              "(%u): the scan must step over B", name, where, got,
              config_load_result_name(res), MARK_C);
    } else if (!mid_log && DAMAGE_CASES[row].end_may_default) {
        CHECK(on_a || on_defaults, "%s, %s: booted on vdiv %u (\"%s\"), expected A (%u) "
              "or defaults (%u, \"%s\")", name, where, got, config_load_result_name(res),
              MARK_A, default_ch1_vdiv(), config_load_result_name(CONFIG_LOAD_INVALID));
    } else {
        CHECK(on_a || on_c, "%s, %s: booted on vdiv %u (\"%s\"), expected a good record "
              "in the log (A = %u, or C = %u mid-log) with \"%s\"", name, where, got,
              config_load_result_name(res), MARK_A, MARK_C,
              config_load_result_name(CONFIG_LOAD_OK));
    }
    CHECK(unchanged_since(snap), "%s, %s: booting modified the chip", name, where);
    free(snap);
}

static void test_damage_mid_log_is_never_applied(void)
{
    for (unsigned i = 0; i < sizeof DAMAGE_CASES / sizeof DAMAGE_CASES[0]; i++) {
        check_damage_case(i, true);
    }
}

static void test_damage_at_the_end_of_the_log_is_never_applied(void)
{
    for (unsigned i = 0; i < sizeof DAMAGE_CASES / sizeof DAMAGE_CASES[0]; i++) {
        check_damage_case(i, false);
    }
}

/* ═══════════════════════════════════════════════════════════════════
 * 7. Power cuts, injected into the real write path
 *
 * flash_region_append() programs the 8-byte header first and the payload
 * second, as two page programs. Every byte boundary of that sequence is a
 * place the power can die; these tests cut at each one in turn.
 * ═══════════════════════════════════════════════════════════════════ */

/* A fresh device that has saved MARK_A through the store, then a save of
 * MARK_B whose power dies after `budget` programmed bytes. Returns what the
 * cut save reported. The chip is left exactly as the cut left it. */
static bool save_cut_after(uint32_t budget)
{
    fresh_device();
    boot();
    scope_state_get()->ch1.vdiv_idx = MARK_A;
    CHECK(settings_store_flush(1000), "the good save before the cut failed");

    scope_state_get()->ch1.vdiv_idx = MARK_B;
    model_cut_power_after(budget, UINT32_MAX);
    return settings_store_flush(2000);
}

/* Non-prefix header tears. A NOR program does not land byte by byte in order:
 * a header cut part-way can hold ANY subset of the bits it was clearing, not
 * only a byte prefix. Each case starts from save_cut_after(0) — the header
 * program is the one the power dies in, before any of it lands — and then
 * lands only the chosen bits of what that program was writing
 * (cut_report.torn_data), so the forged bits are the code's own. */
typedef enum {
    TEAR_CRC_ONLY,              /* bytes 4..7 landed; magic still 0xFFFF       */
    TEAR_MAGIC_ONE_LEN_BIT,     /* magic landed; one bit of the length cleared */
    TEAR_ONE_MAGIC_BIT,         /* one bit of the magic cleared, nothing else  */
    TEAR_COUNT
} header_tear_t;

static const char *const TEAR_NAMES[TEAR_COUNT] = {
    "tear: only the CRC bytes landed (magic still 0xFFFF)",
    "tear: magic landed, one bit of the length cleared",
    "tear: one bit of the magic cleared, nothing else",
};

/* The lowest bit that programming `want` over erased flash clears (0: none). */
static uint8_t lowest_cleared_bit(uint8_t want)
{
    uint8_t cleared = (uint8_t)~want;
    return (uint8_t)(cleared & (uint8_t)(0u - cleared));
}

/* Returns false if the cut did not fall on MARK_B's header program — the forge
 * would then be meaningless, and the caller says so. */
static bool save_torn_header(header_tear_t kind)
{
    (void)save_cut_after(0);
    if (cut_report.torn_len != REC_HDR_SIZE ||
        cut_report.torn_addr != settings_start() + REC_SLOT) {
        return false;
    }
    const uint8_t *want = cut_report.torn_data;
    uint8_t keep[REC_HDR_SIZE] = { 0 };          /* bits of `want` that land */
    switch (kind) {
    case TEAR_CRC_ONLY:
        keep[4] = keep[5] = keep[6] = keep[7] = 0xFFu;
        break;
    case TEAR_MAGIC_ONE_LEN_BIT:
        keep[0] = keep[1] = 0xFFu;
        keep[3] = lowest_cleared_bit(want[3]);   /* length high byte */
        if (keep[3] == 0u) keep[2] = lowest_cleared_bit(want[2]);
        break;
    case TEAR_ONE_MAGIC_BIT:
        keep[0] = lowest_cleared_bit(want[0]);
        break;
    case TEAR_COUNT:
        break;
    }
    uint8_t *slot = model.mem + cut_report.torn_addr;
    for (uint32_t i = 0; i < REC_HDR_SIZE; i++) {
        slot[i] &= (uint8_t)(want[i] | (uint8_t)~keep[i]);   /* NOR: 1 -> 0 only */
    }
    return true;
}

static void test_a_save_torn_at_any_byte_is_never_applied(void)
{
    for (uint32_t b = 1; b < REC_SLOT && !current_failed; b++) {
        bool wrote = save_cut_after(b);
        CHECK(!wrote, "cut after %u bytes: the torn save reported success", b);
        CHECK(!slot_is_blank(REC_SLOT),
              "cut after %u bytes: nothing landed — the cut did not tear the record", b);

        boot();
        uint8_t got = scope_state_get()->ch1.vdiv_idx;
        CHECK(got != MARK_B, "cut after %u bytes: the torn record was applied", b);
        CHECK(got == MARK_A, "cut after %u bytes: booted on vdiv %u, expected the previous "
              "good record (%u)", b, got, MARK_A);
        CHECK(settings_store_get_status()->load_result == CONFIG_LOAD_OK,
              "cut after %u bytes: load result \"%s\"", b,
              config_load_result_name(settings_store_get_status()->load_result));
    }

    /* And the non-prefix tears. (That saving still works after them is section
     * 9, #57; that they are never applied belongs here.) */
    for (int t = 0; t < TEAR_COUNT && !current_failed; t++) {
        CHECK(save_torn_header((header_tear_t)t),
              "%s: the cut did not fall on the header program", TEAR_NAMES[t]);
        CHECK(!slot_is_blank(REC_SLOT), "%s: nothing landed", TEAR_NAMES[t]);

        boot();
        uint8_t got = scope_state_get()->ch1.vdiv_idx;
        CHECK(got == MARK_A && settings_store_get_status()->load_result == CONFIG_LOAD_OK,
              "%s: booted on vdiv %u (\"%s\"), expected the previous good record (%u)",
              TEAR_NAMES[t], got,
              config_load_result_name(settings_store_get_status()->load_result), MARK_A);
    }
}

/* The guarantee config.h and flash_regions.c document: a torn record "of known
 * length whose CRC fails" is stepped over, with no erase, and the log keeps
 * working. That holds once the header's magic and length have landed — every
 * cut from byte 4 to the last payload byte. (Cuts inside bytes 0..3 are section
 * 9, #57.) */
static void test_a_save_torn_after_its_length_does_not_stop_later_saves(void)
{
    for (uint32_t b = HDR_MAGIC_AND_LEN_BYTES; b < REC_SLOT && !current_failed; b++) {
        bool wrote = save_cut_after(b);
        CHECK(!wrote, "cut after %u bytes: the torn save reported success", b);
        CHECK(!slot_is_blank(REC_SLOT), "cut after %u bytes: nothing landed", b);

        boot();
        const uint32_t erases0 = model.erases;
        scope_state_get()->ch1.vdiv_idx = MARK_C;
        CHECK(settings_store_flush(3000), "cut after %u bytes: the next save failed "
              "(last save status %d)", b, (int)config_persist_stats()->last_save_status);
        /* Stepped over, not compacted away. Since #57 a log the scanner cannot
         * walk is compacted, which would also keep later saves working; this
         * guarantee is the cheaper one, with no erase and no history lost. */
        CHECK(model.erases == erases0,
              "cut after %u bytes: the next save erased %u sector(s) instead of stepping "
              "over the torn record", b, model.erases - erases0);

        boot();
        CHECK(scope_state_get()->ch1.vdiv_idx == MARK_C,
              "cut after %u bytes: the save after the torn record did not survive (vdiv %u)",
              b, scope_state_get()->ch1.vdiv_idx);
    }
}

/* Fill the log with saves until it has no room for one more record. Each save
 * differs from the one before (else it is elided). Returns the last config
 * saved — the newest record in a full log. */
/* A log from before the two banks, filling the whole region: the one layout
 * in which making room must erase the bank holding old records. */
static device_config_t fill_log(void)
{
    device_config_t cfg;
    config_init_defaults(&cfg);
    uint32_t off = 0;
    for (uint32_t i = 0; i < settings_capacity(); i++) {
        cfg.scope_ch1_vdiv = (uint8_t)(i % VDIV_COUNT);
        cfg.scope_timebase = (uint8_t)(i % TIMEBASE_COUNT);
        cfg.checksum = config_compute_checksum(&cfg);   /* == the record's bytes */
        off = forge_config(off, &cfg);
    }
    uint32_t used = 0, free_bytes = 0;
    CHECK(flash_region_log_info(FLASH_REGION_SETTINGS, &used, &free_bytes, NULL) ==
          FLASH_REGION_OK, "log info failed");
    CHECK(free_bytes < REC_SLOT, "the log is not full after filling (%u bytes free)",
          free_bytes);
    CHECK(config_persist_stats()->compactions == 0, "filling the log compacted it early");
    return cfg;
}

/* The next save after a full log is the compaction: erase the region, re-append.
 * Power dies before the first sector erase. Nothing was lost — the full log is
 * still there — and the save after the reboot compacts properly. */
static void test_a_compaction_cut_before_its_erase_keeps_the_old_log(void)
{
    fresh_device();
    device_config_t last = fill_log();
    uint8_t *snap = snapshot();

    device_config_t next = marked_config(MARK_C);
    next.scope_timebase = 2;
    model_cut_power_after(UINT32_MAX, 0);
    CHECK(!config_save(&next), "the cut compaction reported success");
    CHECK(unchanged_since(snap), "a compaction cut before its first erase changed the chip");
    free(snap);

    power_cycle();
    device_config_t loaded;
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_OK);
    CHECK(memcmp(&loaded, &last, sizeof loaded) == 0,
          "the newest record of the full log did not load after the cut");

    uint32_t compactions0 = config_persist_stats()->compactions;
    CHECK(config_save(&next), "the save after the cut failed");
    CHECK(config_persist_stats()->compactions == compactions0 + 1,
          "the save after the cut did not compact");
    power_cycle();
    CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_OK);
    CHECK(loaded.scope_ch1_vdiv == MARK_C, "the save after the cut did not survive");
}

/* Power dies BETWEEN two of the compaction's sector erases: one completed, the
 * next never started. config.c says what that may cost: "A power cut between
 * the reset and the re-append costs the settings and the device comes up on
 * defaults". Held to invariants, not to the erase order: erasing low-to-high
 * (before the #58 fix) left sector 0 blank and booted EMPTY on defaults;
 * erasing high-to-low (since) boots on the newest surviving pre-compaction
 * record instead. Either is fine. What is not: loading the save
 * that was cut, loading anything that was not a whole record before, or a
 * device that cannot save afterwards. */
static void test_a_compaction_cut_between_sector_erases_loads_old_settings_or_defaults(void)
{
    fresh_device();
    (void)fill_log();
    uint8_t *before = snapshot();
    const device_config_t cut_cfg = compaction_cut_config();

    const uint32_t erases0 = model.erases;
    model_cut_power_after(UINT32_MAX, 1);
    CHECK(!config_save(&cut_cfg), "the cut compaction reported success");
    CHECK(model.erases - erases0 == 1u,
          "expected exactly one completed sector erase before the cut, saw %u",
          model.erases - erases0);

    power_cycle();
    check_boot_after_compaction_cut(before, &cut_cfg, "cut after one sector erase");
    free(before);

    boot();
    const uint8_t want = (scope_state_get()->ch1.vdiv_idx == MARK_C) ? MARK_A : MARK_C;
    scope_state_get()->ch1.vdiv_idx = want;
    CHECK(settings_store_flush(1000), "the save after the cut failed (last save status %d = %s)",
          (int)config_persist_stats()->last_save_status,
          flash_region_strerror((flash_region_status_t)
                                config_persist_stats()->last_save_status));
    boot();
    CHECK(scope_state_get()->ch1.vdiv_idx == want,
          "the save after the cut did not survive (booted on vdiv %u)",
          scope_state_get()->ch1.vdiv_idx);
}

/* Power dies PART-WAY THROUGH one of the compaction's sector erases (see
 * ERASE_DISTURB) — each erase in turn, so this holds whatever order, and
 * however many sectors, a compaction erases. The half-erased sector is never
 * applied as a record: the boot comes up on a record that was in the log,
 * whole and CRC-valid, before the compaction began, or on defaults, and
 * booting writes nothing. That saving works afterwards is section 9 (#57). */
static void test_a_compaction_cut_inside_a_sector_erase_is_never_applied(void)
{
    fresh_device();
    (void)fill_log();
    uint8_t *full = snapshot();
    const device_config_t cut_cfg = compaction_cut_config();

    for (uint32_t k = 0; !current_failed; k++) {
        char what[48];
        snprintf(what, sizeof what, "cut inside erase #%u", (unsigned)k);
        memcpy(model.mem, full, MODEL_SIZE); flash_regions_logs_forget();   /* written around the layer */
        power_cycle();

        model_cut_power_inside_erase(k);
        bool saved = config_save(&cut_cfg);
        if (k > 0 && cut_report.disturbed_sector == UINT32_MAX) {
            break;                  /* the compaction erases only k sectors: done */
        }
        CHECK(!saved, "%s: the cut compaction reported success", what);
        CHECK(model.erases == k, "%s: %u sector erases completed before it, expected %u",
              what, model.erases, k);
        check_erase_cut_landed(full, what);
        uint8_t *after = snapshot();

        power_cycle();
        check_boot_after_compaction_cut(full, &cut_cfg, what);
        CHECK(unchanged_since(after), "%s: booting modified the chip", what);
        free(after);
    }
    free(full);
}

/* ═══════════════════════════════════════════════════════════════════
 * 8. Change -> power cycle -> verify, through the store, across compaction
 *
 * The S3 acceptance loop, on the host. Each cycle changes ONE setting through
 * live UI state, commits it the way the device does (alternately: a later
 * press after the settle window, and a flush at a mode change / power off),
 * power-cycles, and checks that the change came back and nothing else moved.
 * Every new value differs from both the current value and the boot default,
 * so with the writes stubbed out a cycle cannot pass by coincidence.
 * ═══════════════════════════════════════════════════════════════════ */

typedef enum {
    F_CH1_VDIV, F_CH2_VDIV, F_TIMEBASE, F_TRIG_LEVEL, F_TRIG_MODE,
    F_CH1_COUPLING, F_THEME, F_MATH_OP, F_METER_SUBMODE, F_METER_LAYOUT,
    F_COUNT
} field_t;

static int field_span(field_t f)
{
    switch (f) {
    case F_CH1_VDIV:      return VDIV_COUNT;
    case F_CH2_VDIV:      return VDIV_COUNT;
    case F_TIMEBASE:      return TIMEBASE_COUNT;
    case F_TRIG_LEVEL:    return 2 * 103 + 1;     /* code k <-> level k - 103 */
    case F_TRIG_MODE:     return TRIG_COUNT;
    case F_CH1_COUPLING:  return COUPLING_COUNT;
    case F_THEME:         return THEME_COUNT;
    case F_MATH_OP:       return MATH_COUNT;
    case F_METER_SUBMODE: return METER_SUBMODE_COUNT;
    case F_METER_LAYOUT:  return METER_LAYOUT_COUNT;
    case F_COUNT:         break;
    }
    return 0;
}

static int field_get(field_t f)
{
    const scope_state_t *ss = scope_state_get();
    switch (f) {
    case F_CH1_VDIV:      return ss->ch1.vdiv_idx;
    case F_CH2_VDIV:      return ss->ch2.vdiv_idx;
    case F_TIMEBASE:      return ss->timebase_idx;
    case F_TRIG_LEVEL:    return ss->trigger.level + 103;
    case F_TRIG_MODE:     return (int)ss->trigger.mode;
    case F_CH1_COUPLING:  return (int)ss->ch1.coupling;
    case F_THEME:         return (int)theme_get_id();
    case F_MATH_OP:       return math_op;
    case F_METER_SUBMODE: return meter_submode;
    case F_METER_LAYOUT:  return meter_layout;
    case F_COUNT:         break;
    }
    return -1;
}

static void field_set(field_t f, int v)
{
    scope_state_t *ss = scope_state_get();
    switch (f) {
    case F_CH1_VDIV:      ss->ch1.vdiv_idx = (uint8_t)v; break;
    case F_CH2_VDIV:      ss->ch2.vdiv_idx = (uint8_t)v; break;
    case F_TIMEBASE:      ss->timebase_idx = (uint8_t)v; break;
    case F_TRIG_LEVEL:    ss->trigger.level = (int16_t)(v - 103); break;
    case F_TRIG_MODE:     ss->trigger.mode = (trigger_mode_t)v; break;
    case F_CH1_COUPLING:  ss->ch1.coupling = (coupling_t)v; break;
    case F_THEME:         theme_set((theme_id_t)v); break;
    case F_MATH_OP:       math_op = (uint8_t)v; break;
    case F_METER_SUBMODE: meter_submode = (uint8_t)v; break;
    case F_METER_LAYOUT:  meter_layout = (uint8_t)v; break;
    case F_COUNT:         break;
    }
}

static void fields_read(int out[F_COUNT])
{
    for (int f = 0; f < F_COUNT; f++) out[f] = field_get((field_t)f);
}

/* A value for f that is neither its current nor its boot-default value. Every
 * field in the table has at least three values, so one always exists. */
static int next_value(field_t f, int current, int boot_default, uint32_t cycle)
{
    int span = field_span(f);
    for (int step = 1 + (int)(cycle % 5u); ; step++) {
        int v = (current + step) % span;
        if (v != current && v != boot_default) return v;
    }
}

typedef struct {
    uint32_t cycles;
    uint32_t commits_ok;        /* commits that reported a record written      */
    uint32_t survived;          /* cycles whose change came back after reboot  */
    uint32_t intact;            /* cycles where EVERY tracked setting came back */
    int32_t  first_bad;         /* first cycle not fully intact, or -1         */
    int32_t  first_compaction;  /* cycle whose commit compacted the log, or -1 */
    uint32_t compactions;
} cycle_result_t;

static cycle_result_t change_cycle_verify(uint32_t cycles)
{
    cycle_result_t r = { .cycles = cycles, .first_bad = -1, .first_compaction = -1 };
    int boot_default[F_COUNT], expect[F_COUNT], got[F_COUNT];

    boot();
    fields_read(boot_default);
    memcpy(expect, boot_default, sizeof expect);
    const uint32_t compactions0 = config_persist_stats()->compactions;
    uint32_t now = 1000u;

    for (uint32_t i = 0; i < cycles; i++) {
        field_t f = (field_t)(i % F_COUNT);
        int v = next_value(f, expect[f], boot_default[f], i);
        field_set(f, v);
        expect[f] = v;

        uint32_t before = config_persist_stats()->compactions;
        bool wrote;
        if (i & 1u) {
            wrote = settings_store_flush(now);              /* MENU / power off */
        } else {
            settings_store_note_change(now);                /* the change...    */
            settings_store_note_change(now + SETTINGS_STORE_SETTLE_MS);  /* a later press */
            wrote = settings_store_service(now + SETTINGS_STORE_SETTLE_MS);
        }
        now += 10u * SETTINGS_STORE_SETTLE_MS;
        if (wrote) r.commits_ok++;
        if (config_persist_stats()->compactions != before && r.first_compaction < 0) {
            r.first_compaction = (int32_t)i;
        }

        boot();
        fields_read(got);
        if (got[f] == v) r.survived++;
        if (memcmp(got, expect, sizeof got) == 0) {
            r.intact++;
        } else if (r.first_bad < 0) {
            r.first_bad = (int32_t)i;
        }
        /* Judge each cycle on its own change: carry on from what came back. */
        memcpy(expect, got, sizeof expect);
    }
    r.compactions = config_persist_stats()->compactions - compactions0;
    return r;
}

static void test_changes_survive_power_cycles_across_compaction(void)
{
    fresh_device();

    /* One record per cycle; the log holds settings_capacity() of them, so
     * this many cycles compacts it once and keeps going well past that. */
    const uint32_t cycles = settings_capacity() + 64u;
    cycle_result_t r = change_cycle_verify(cycles);

    CHECK(r.commits_ok == cycles, "%u of %u commits wrote a record", r.commits_ok, cycles);
    CHECK(r.survived == cycles, "%u of %u changes survived a power cycle", r.survived, cycles);
    CHECK(r.intact == cycles, "%u of %u cycles came back intact; first bad cycle %d",
          r.intact, cycles, (int)r.first_bad);
    CHECK(r.compactions >= 1, "the loop never compacted the log — it did not test the wrap");
    CHECK(r.first_compaction >= 0 && (uint32_t)r.first_compaction + 32u < cycles,
          "compaction at cycle %d leaves too few verified cycles after it",
          (int)r.first_compaction);
}

/* ── Negative control (built with SETTINGS_PERSIST_WRITES=0) ─────────── */

static void test_with_writes_stubbed_no_change_survives(void)
{
    fresh_device();
    uint8_t *snap = snapshot();

    const uint32_t cycles = 2u * F_COUNT;
    cycle_result_t r = change_cycle_verify(cycles);

    CHECK(r.commits_ok == 0, "%u commits claimed a write with writes compiled out",
          r.commits_ok);
    CHECK(r.survived == 0, "%u of %u changes survived with writes compiled out",
          r.survived, cycles);
    CHECK(r.intact == 0, "%u cycles came back intact with writes compiled out", r.intact);
    CHECK(unchanged_since(snap), "the chip changed with writes compiled out");

    /* config.h: a refusal we chose is not a failure we suffered. */
    const config_persist_stats_t *cs = config_persist_stats();
    CHECK(!cs->writes_enabled, "stats claim writes are enabled in a stubbed build");
    CHECK(cs->saves_disabled == cycles, "expected %u refused saves, counted %u",
          cycles, cs->saves_disabled);
    CHECK(cs->saves_failed == 0, "%u chosen refusals were counted as failures",
          cs->saves_failed);
    free(snap);
}

/* ═══════════════════════════════════════════════════════════════════
 * 9. POWER CUTS THAT WEDGED OR REWOUND THE LOG (#57, #58)
 *
 * Each test asserts the behaviour the firmware's own comments promise. They
 * were written (PR #59) as a known-defects build that failed until the
 * firmware was fixed; do not "fix" them by weakening the assertion.
 *
 * Two defects, filed as issues and fixed 2026-10-07:
 *   #57  a header that does not parse (a torn or damaged magic / length, or a
 *        half-erased sector) stopped log_scan() short of a non-blank slot, and
 *        every later save was refused with NEEDS_ERASE — permanently. Append
 *        now reports FLASH_REGION_ERR_LOG_DAMAGED and config_save() compacts
 *        on it as it does on FULL;
 *   #58  a compaction cut after some, not all, of its sector erases later
 *        resurrected the pre-compaction settings as the newest record. An
 *        append region is now erased top down.
 * Each test checks that its cut or damage actually landed before it asserts
 * anything else, so a broken model cannot make one pass vacuously.
 * ═══════════════════════════════════════════════════════════════════ */

/* #57: a power cut inside the 8-byte header program, before the magic
 * and length have both landed, stops every later save — permanently.
 *
 * config.h promises "a save interrupted by a power cut leaves a record of
 * known length whose CRC fails; the scanner steps over it". That is true only
 * once bytes 0..3 (magic, length) are down. With the cut earlier, log_scan()
 * (flash_regions.c, the magic / length checks) stops at the unparsable header
 * and reports next_offset = that slot; flash_region_append()'s blank-slot check
 * finds the bytes that did land and refuses with NEEDS_ERASE; config_save()
 * compacts only on FULL and deliberately not on NEEDS_ERASE — and FULL is now
 * unreachable, because the scan never gets past the torn header. Loads still
 * return the last good record, so nothing looks wrong at boot: every setting
 * change from then on is silently lost.
 *
 * Byte-prefix cuts first (what the model's program cut leaves), then the
 * non-prefix tears a real bit-granular NOR cut can also leave (save_torn_header):
 * the CRC landed with the magic still blank, one stray bit in the length, one
 * stray bit in the magic. All of them wedged the log the same way. */
static void test_a_save_torn_inside_its_magic_or_length_does_not_stop_later_saves(void)
{
    char what[48];
    for (uint32_t b = 1; b < HDR_MAGIC_AND_LEN_BYTES; b++) {
        bool wrote = save_cut_after(b);
        CHECK(!wrote, "cut after %u bytes: the torn save reported success", b);
        CHECK(!slot_is_blank(REC_SLOT), "cut after %u bytes: nothing landed", b);

        boot();
        CHECK(scope_state_get()->ch1.vdiv_idx == MARK_A,
              "cut after %u bytes: did not boot on the last good record", b);

        snprintf(what, sizeof what, "cut after %u bytes", (unsigned)b);
        check_later_saves_survive(what);
    }

    for (int t = 0; t < TEAR_COUNT; t++) {
        CHECK(save_torn_header((header_tear_t)t),
              "%s: the cut did not fall on the header program", TEAR_NAMES[t]);
        CHECK(!slot_is_blank(REC_SLOT), "%s: nothing landed", TEAR_NAMES[t]);

        boot();
        CHECK(scope_state_get()->ch1.vdiv_idx == MARK_A,
              "%s: did not boot on the last good record", TEAR_NAMES[t]);

        check_later_saves_survive(TEAR_NAMES[t]);
    }
}

/* #57: the same wedge from damage instead of a cut. One header anywhere
 * in the log that no longer parses (a flipped bit in the magic) hides every
 * record after it AND stops every later save, for the same reason as above. */
static void test_a_damaged_header_mid_log_does_not_stop_later_saves(void)
{
    fresh_device();
    device_config_t a = marked_config(MARK_A);
    device_config_t c = marked_config(MARK_C);
    uint32_t off = forge_config(0, &a);
    off = forge_damaged(off, DMG_MAGIC);
    (void)forge_config(off, &c);

    boot();
    scope_state_get()->ch1.vdiv_idx = 9;
    CHECK(settings_store_flush(1000), "a save after a damaged header failed (last save "
          "status %d = %s)", (int)config_persist_stats()->last_save_status,
          flash_region_strerror((flash_region_status_t)
                                config_persist_stats()->last_save_status));
    boot();
    CHECK(scope_state_get()->ch1.vdiv_idx == 9,
          "the save after a damaged header did not survive (booted on vdiv %u)",
          scope_state_get()->ch1.vdiv_idx);
}

/* #57, by erase instead of by program: power dies PART-WAY THROUGH the
 * first sector erase of a compaction — of every cut a compaction can take, the
 * likeliest, because the sector erases are its long operations. The half-erased
 * sector holds headers that parse as neither blank nor a record (ERASE_DISTURB),
 * so log_scan() stops at its first slot; flash_region_append() finds that slot
 * not blank and refuses with NEEDS_ERASE; config_save() compacts only on FULL,
 * which a stopped scan never reports. The device booted (on defaults) and
 * every save from then on is refused, silently and permanently.
 *
 * The cut is checked where it actually landed (cut_report), not assumed to be
 * region offset 0, so the test means the same thing under any erase order: a
 * high-to-low erase puts the half-erased sector at the top of the region and
 * wedges the log there instead. */
static void test_a_compaction_cut_inside_the_first_sectors_erase_does_not_stop_later_saves(void)
{
    fresh_device();
    (void)fill_log();
    uint8_t *full = snapshot();
    const device_config_t cut_cfg = compaction_cut_config();

    model_cut_power_inside_erase(0);
    CHECK(!config_save(&cut_cfg), "the cut compaction reported success");
    check_erase_cut_landed(full, "cut inside the first erase");
    free(full);

    boot();
    check_later_saves_survive("cut inside the first erase");
}

/* #58: a compaction cut after it erased some, not all, of the region
 * later resurrects the PRE-compaction settings as the newest record.
 *
 * The log has no sequence number: log_scan() takes the LAST CRC-valid record
 * it reaches as the newest, and it walks from offset 0 until a header does
 * not parse. So the danger is a new record followed, in the scan, by an old
 * one. Erased bottom up (sector 0 first, the order before the fix), a cut
 * after k sector erases leaves sectors 0..k-1 blank and sectors k.. still
 * holding the old log. New saves refill the blank sectors from offset 0. When
 * the record slot tiles a sector (the v4 record's 64-byte slot did: 64 x 64 =
 * 4096), a new record ends exactly on the boundary k x 4096, where an OLD
 * header starts; the scan walks on through the old log and the newest of
 * THOSE wins. The device boots on settings from before the compaction, over
 * every newer save. (The next save finds the log full and compacts, which
 * hides the symptom again until the next boot-before-save.) Erased top down
 * (flash_region_reset() since the fix), the old records left by a cut are a
 * prefix of the log, and new saves land after them, never before them.
 *
 * Two parts.
 *
 * 1. The real settings record through config_save(), cut after one erase.
 *    Since v5 its slot is 68 bytes, which tiles no sector boundary in the
 *    region (4096 x k is a multiple of 68 = 4 x 17 only for k = 17), so the
 *    erase order does not matter for it. Bottom up, the new record that
 *    reaches the boundary straddles it, its header in the erased sector and
 *    its tail in the old one; the scan stops at that blank header and the
 *    append finds the slot not blank, LOG_DAMAGED, and config_save()
 *    compacts (#57's path). Top down, the new records follow the old prefix
 *    and the log fills (FULL). This part pins that the record as it is never
 *    resurrects, and that its refill does reach the boundary and compact.
 *
 * 2. The region layer itself, with a record slot that does tile the sector:
 *    the layout in which a bottom-up erase resurrects. Without it this test
 *    could not tell the erase orders apart once the settings record stopped
 *    tiling the sector (v5, 2026-11-12), and the mutation runner
 *    (scripts/test_config_persist.py) found the order untested. Every cut
 *    position of the compaction is swept. */

/* Part 2's record: a slot of a quarter sector, so 4 slots tile a sector. Any
 * tiling slot shows the fault; a large one keeps the sweep cheap (64 records
 * fill the 64 KB region) while its payload still fits FLASH_REGION_RECORD_MAX
 * (1016 <= 1024). */
#define TILING_SLOTS_PER_SECTOR  4u
#define TILING_SLOT              (FLASH_REGION_SECTOR_SIZE / TILING_SLOTS_PER_SECTOR)
#define TILING_PAYLOAD           (TILING_SLOT - REC_HDR_SIZE)
_Static_assert(TILING_SLOT * TILING_SLOTS_PER_SECTOR == FLASH_REGION_SECTOR_SIZE &&
               TILING_PAYLOAD % 4u == 0u && TILING_PAYLOAD <= FLASH_REGION_RECORD_MAX,
               "part 2's record slot must tile a sector exactly (no padding, no remainder)");

/* Tags that tell part 2's records apart: the old log, the save the cut
 * interrupts, and the saves after the cut, each numbered from its base. */
#define TILING_TAG_OLD  0x01000000u
#define TILING_TAG_CUT  0x02000000u
#define TILING_TAG_NEW  0x03000000u
/* A tag's base: the top byte, the bits the three bases above differ in. The
 * low 24 bits number records within a base (at most 64 per region here). */
#define TILING_TAG_BASE_MASK  0xFF000000u

/* What fills a payload after its tag: any value that is neither 0xFF (blank)
 * nor 0x00 serves; this suite's read-only fill is the same byte. */
#define TILING_PAYLOAD_FILL  0x5Au

static void tiling_payload(uint8_t *p, uint32_t tag)
{
    memset(p, TILING_PAYLOAD_FILL, TILING_PAYLOAD);
    memcpy(p, &tag, sizeof tag);
}

/* One save the way every store saves. */
static flash_region_status_t tiling_save(uint32_t tag)
{
    uint8_t p[TILING_PAYLOAD];
    tiling_payload(p, tag);
    return flash_region_log_save(FLASH_REGION_SETTINGS, p, TILING_PAYLOAD, NULL);
}

/* Tag of the newest record the boot would read, or 0 when none reads. */
static uint32_t tiling_newest_tag(void)
{
    uint8_t p[TILING_PAYLOAD];
    uint32_t len = 0, tag = 0;
    if (flash_region_read_latest(FLASH_REGION_SETTINGS, p, sizeof p, &len) != FLASH_REGION_OK ||
        len != TILING_PAYLOAD) {
        return 0u;
    }
    memcpy(&tag, p, sizeof tag);
    return tag;
}

static void check_tiling_log_never_resurrects(void)
{
    const flash_region_t *set = flash_region_get(FLASH_REGION_SETTINGS);
    const uint32_t sectors = set->length / FLASH_REGION_SECTOR_SIZE / 2u;   /* the bank it erases */
    const uint32_t capacity = set->length / TILING_SLOT;

    /* k = 0 is a cut before any erase (the old log is untouched, tested above)
     * and k = sectors a compaction that finished: every cut in between. */
    for (uint32_t k = 1; k < sectors && !current_failed; k++) {
        fresh_device();
        uint8_t p[TILING_PAYLOAD];
        uint32_t off = 0;
        for (uint32_t i = 0; i < capacity; i++) {        /* a full old log */
            tiling_payload(p, TILING_TAG_OLD + i);
            off = forge_record(off, p, (uint16_t)TILING_PAYLOAD, crc32_of(p, TILING_PAYLOAD));
        }
        CHECK(off == set->length, "the old log does not fill the region exactly");

        const uint32_t erases0 = model.erases;
        model_cut_power_after(UINT32_MAX, k);
        CHECK(tiling_save(TILING_TAG_CUT) != FLASH_REGION_OK,
              "cut after %u erases: the compaction reported success", k);
        CHECK(model.erases - erases0 == k, "cut after %u erases: %u erases completed",
              k, model.erases - erases0);
        power_cycle();

        /* What the top-down erase buys now that append refuses a dirty tail: the
         * old records left by the cut are a prefix, so the boot still finds one.
         * Bottom up, the log would start with a blank sector and read as empty. */
        CHECK((tiling_newest_tag() & TILING_TAG_BASE_MASK) == TILING_TAG_OLD,
              "cut after %u erases: the boot found no record of the old log", k);

        /* The k blank sectors hold k x TILING_SLOTS_PER_SECTOR records: one
         * more save than that has crossed the boundary into the old log in
         * the bottom-up layout, and compacted in either layout. */
        const uint32_t saves = k * TILING_SLOTS_PER_SECTOR + 1u;
        for (uint32_t i = 0; i < saves && !current_failed; i++) {
            const uint32_t want = TILING_TAG_NEW + i;
            CHECK(tiling_save(want) == FLASH_REGION_OK,
                  "cut after %u erases: save %u after the cut failed", k, i + 1u);
            power_cycle();
            const uint32_t got = tiling_newest_tag();
            CHECK(got == want, "cut after %u erases: after %u saves since the cut, the boot "
                  "read %s record 0x%08X instead of the newest save 0x%08X", k, i + 1u,
                  (got & TILING_TAG_BASE_MASK) == TILING_TAG_OLD ? "the PRE-COMPACTION" : "another",
                  got, want);
        }
    }
}

/* ═══════════════════════════════════════════════════════════════════
 * A power cut while the log moves on must not lose the newest save
 *
 * The log is full and the next save has to make room. Wherever the power dies
 * in that save (before, between or inside erases, or at any byte of its
 * programming), the boot must load the newest save that completed, or the new
 * one if it landed whole. Never an older record, never defaults.
 * ═══════════════════════════════════════════════════════════════════ */
#define ROOM_CUT_MAX_ERASES  17u     /* one more than the sectors of a whole region */
#define ROOM_CUT_MAX_BYTES   96u     /* past every header and the record's payload */

static void test_a_cut_while_making_room_keeps_the_newest_save(void)
{
    fresh_device();
    device_config_t last;
    config_init_defaults(&last);
    uint32_t free_bytes = UINT32_MAX;
    /* Past the first move, so the bank that must be erased holds old records. */
    for (uint32_t i = 0; (free_bytes >= REC_SLOT || config_persist_stats()->compactions == 0u) &&
                         !current_failed; i++) {
        last.scope_trigger_level = (int16_t)(i % 100u) - 50;
        last.scope_ch1_vdiv = (uint8_t)((i / 100u) % 8u);
        CHECK(config_save(&last), "filling: save %u failed", i);
        CHECK(flash_region_log_info(FLASH_REGION_SETTINGS, NULL, &free_bytes, NULL) ==
              FLASH_REGION_OK, "filling: no log info");
    }
    uint8_t *full = snapshot();
    const device_config_t next = compaction_cut_config();

    for (uint32_t kind = 0; kind < 3u && !current_failed; kind++) {
        const uint32_t cuts = kind == 2u ? ROOM_CUT_MAX_BYTES : ROOM_CUT_MAX_ERASES;
        for (uint32_t k = 0; k < cuts && !current_failed; k++) {
            memcpy(model.mem, full, MODEL_SIZE); flash_regions_logs_forget();   /* written around the layer */
            if (kind == 0u)      model_cut_power_after(UINT32_MAX, k);
            else if (kind == 1u) model_cut_power_inside_erase(k);
            else                 model_cut_power_after(k, UINT32_MAX);
            const bool saved = config_save(&next);
            power_cycle();

            device_config_t got;
            config_init_defaults(&got);
            const config_load_result_t r = config_load_or_defaults(&got);
            const bool is_next = got.scope_trigger_level == next.scope_trigger_level &&
                                 got.scope_ch1_vdiv == next.scope_ch1_vdiv;
            const bool is_last = got.scope_trigger_level == last.scope_trigger_level &&
                                 got.scope_ch1_vdiv == last.scope_ch1_vdiv;
            CHECK(r == CONFIG_LOAD_OK, "cut kind %u at %u: load result \"%s\"", kind, k,
                  config_load_result_name(r));
            CHECK(saved ? is_next : (is_last || is_next),
                  "cut kind %u at %u (save %s): booted on level %d vdiv %u; newest was level %d vdiv %u",
                  kind, k, saved ? "reported done" : "cut", got.scope_trigger_level,
                  got.scope_ch1_vdiv, last.scope_trigger_level, last.scope_ch1_vdiv);
        }
    }
    free(full);
}

/* ═══════════════════════════════════════════════════════════════════
 * A blank gap with old records behind it
 *
 * A real erase stopped part-way leaves each bit either old or set, so one slot
 * of a sector can read blank while later slots of that sector still hold whole,
 * valid records. The scan stops at the gap. A record written there would sit in
 * front of older ones, and the next scan would walk through it and take the
 * last of them as the newest. Checked for each log and each record size in use,
 * and for a size that tiles nothing in particular: safety must not depend on
 * how slots fall on sectors.
 * ═══════════════════════════════════════════════════════════════════ */
#define GAP_LOG_RECORDS  12u      /* few enough to stay in one sector at every size */
#define GAP_SLOT_INDEX   (GAP_LOG_RECORDS / 2u)
#define GAP_TAG_OLD      0x11000000u
#define GAP_TAG_NEW      0x22000000u
#define GAP_MAX_PAYLOAD  304u     /* USERCAL_REC_LEN, the largest size below */

static flash_region_status_t gap_save(flash_region_id_t id, uint32_t tag, uint32_t len)
{
    uint8_t p[GAP_MAX_PAYLOAD];
    memset(p, TILING_PAYLOAD_FILL, len);
    memcpy(p, &tag, sizeof tag);
    return flash_region_log_save(id, p, len, NULL);
}

static uint32_t gap_newest_tag(flash_region_id_t id)
{
    uint8_t p[GAP_MAX_PAYLOAD];
    uint32_t len = 0, tag = 0;
    if (flash_region_read_latest(id, p, sizeof p, &len) != FLASH_REGION_OK) return 0u;
    memcpy(&tag, p, sizeof tag);
    return tag;
}

static void test_a_save_into_an_erase_gap_stays_the_newest(void)
{
    static const flash_region_id_t logs[] = {
        FLASH_REGION_USER_CAL, FLASH_REGION_SETTINGS, FLASH_REGION_SESSION,
    };
    static const uint32_t sizes[] = { sizeof(device_config_t), 64u, GAP_MAX_PAYLOAD };

    for (uint32_t l = 0; l < sizeof logs / sizeof logs[0]; l++) {
        for (uint32_t s = 0; s < sizeof sizes / sizeof sizes[0] && !current_failed; s++) {
            const flash_region_t *r = flash_region_get(logs[l]);
            const uint32_t len = sizes[s];
            const uint32_t slot = REC_HDR_SIZE + ((len + 3u) & ~3u);
            fresh_device();
            for (uint32_t i = 0; i < GAP_LOG_RECORDS; i++) {
                CHECK(gap_save(logs[l], GAP_TAG_OLD + i, len) == FLASH_REGION_OK,
                      "%s, %u bytes: filling the log failed", r->name, len);
            }
            memset(model.mem + r->start + GAP_SLOT_INDEX * slot, 0xFF, slot); flash_regions_logs_forget();   /* written around the layer */
            power_cycle();

            for (uint32_t k = 0; k < 2u && !current_failed; k++) {
                CHECK(gap_save(logs[l], GAP_TAG_NEW + k, len) == FLASH_REGION_OK,
                      "%s, %u bytes: save %u after the gap failed", r->name, len, k);
                power_cycle();
                const uint32_t got = gap_newest_tag(logs[l]);
                CHECK(got == GAP_TAG_NEW + k,
                      "%s, %u bytes: after save %u the boot read 0x%08X, not the newest 0x%08X",
                      r->name, len, k, got, GAP_TAG_NEW + k);
            }
        }
    }
}

/* The same guarantee for every log and record size, through the layer itself:
 * this is the path that protects the saved calibration. */
static void test_every_log_keeps_its_newest_record_across_a_cut(void)
{
    static const flash_region_id_t logs[] = {
        FLASH_REGION_USER_CAL, FLASH_REGION_SETTINGS, FLASH_REGION_SESSION,
    };
    static const uint32_t sizes[] = { sizeof(device_config_t), 64u, GAP_MAX_PAYLOAD };

    for (uint32_t l = 0; l < sizeof logs / sizeof logs[0]; l++) {
        for (uint32_t s = 0; s < sizeof sizes / sizeof sizes[0] && !current_failed; s++) {
            const flash_region_t *r = flash_region_get(logs[l]);
            const uint32_t len = sizes[s];
            const uint32_t slot = REC_HDR_SIZE + ((len + 3u) & ~3u);
            fresh_device();
            uint32_t tag = GAP_TAG_OLD, moves = 0, free_bytes = UINT32_MAX;
            while ((moves == 0u || free_bytes >= slot) && !current_failed) {
                uint8_t p[GAP_MAX_PAYLOAD];
                bool moved = false;
                memset(p, TILING_PAYLOAD_FILL, len);
                tag++;
                memcpy(p, &tag, sizeof tag);
                CHECK(flash_region_log_save(logs[l], p, len, &moved) == FLASH_REGION_OK,
                      "%s, %u bytes: filling failed", r->name, len);
                moves += moved ? 1u : 0u;
                CHECK(flash_region_log_info(logs[l], NULL, &free_bytes, NULL) == FLASH_REGION_OK,
                      "%s: no log info", r->name);
            }
            uint8_t *full = snapshot();
            for (uint32_t kind = 0; kind < 3u && !current_failed; kind++) {
                const uint32_t cuts = kind == 2u ? len + ROOM_CUT_MAX_BYTES : ROOM_CUT_MAX_ERASES;
                for (uint32_t k = 0; k < cuts && !current_failed; k++) {
                    memcpy(model.mem, full, MODEL_SIZE); flash_regions_logs_forget();   /* written around the layer */
                    if (kind == 0u)      model_cut_power_after(UINT32_MAX, k);
                    else if (kind == 1u) model_cut_power_inside_erase(k);
                    else                 model_cut_power_after(k, UINT32_MAX);
                    const bool saved = gap_save(logs[l], GAP_TAG_NEW, len) == FLASH_REGION_OK;
                    power_cycle();
                    const uint32_t got = gap_newest_tag(logs[l]);
                    CHECK(saved ? got == GAP_TAG_NEW : (got == tag || got == GAP_TAG_NEW),
                          "%s, %u bytes, cut kind %u at %u: read 0x%08X, newest was 0x%08X",
                          r->name, len, kind, k, got, tag);
                }
            }
            free(full);
        }
    }
}

/* A log written before the banks existed is read where it is, keeps taking
 * records, and its bytes are not touched when the log first moves on. */
static void test_a_pre_bank_log_is_kept_in_place(void)
{
    const flash_region_t *set = flash_region_get(FLASH_REGION_SETTINGS);
    fresh_device();
    uint8_t p[sizeof(device_config_t)];
    uint32_t off = 0, tag = GAP_TAG_OLD;
    for (uint32_t i = 0; i < GAP_LOG_RECORDS; i++) {
        memset(p, TILING_PAYLOAD_FILL, sizeof p);
        tag++;
        memcpy(p, &tag, sizeof tag);
        off = forge_record(off, p, (uint16_t)sizeof p, crc32_of(p, sizeof p));
    }
    uint8_t *before = snapshot();
    CHECK(gap_newest_tag(FLASH_REGION_SETTINGS) == tag, "the old log's newest record did not read");
    CHECK(gap_save(FLASH_REGION_SETTINGS, GAP_TAG_NEW, sizeof p) == FLASH_REGION_OK, "first save failed");
    CHECK(gap_newest_tag(FLASH_REGION_SETTINGS) == GAP_TAG_NEW, "the new record is not the newest");
    CHECK(memcmp(model.mem + set->start, before + set->start, off) == 0, "the old records changed");

    uint32_t free_bytes = UINT32_MAX, k = 0;
    while (free_bytes >= REC_SLOT && !current_failed) {
        k++;
        CHECK(gap_save(FLASH_REGION_SETTINGS, GAP_TAG_NEW + k, sizeof p) == FLASH_REGION_OK, "fill failed");
        CHECK(flash_region_log_info(FLASH_REGION_SETTINGS, NULL, &free_bytes, NULL) == FLASH_REGION_OK, "info");
    }
    bool moved = false;
    memset(p, TILING_PAYLOAD_FILL, sizeof p);
    const uint32_t last = GAP_TAG_NEW + k + 1u;
    memcpy(p, &last, sizeof last);
    CHECK(flash_region_log_save(FLASH_REGION_SETTINGS, p, sizeof p, &moved) == FLASH_REGION_OK && moved,
          "the save into the full bank did not move on");
    power_cycle();
    CHECK(gap_newest_tag(FLASH_REGION_SETTINGS) == last, "the moved record is not the newest");
    CHECK(memcmp(model.mem + set->start, before + set->start, off) == 0, "moving on changed the old records");
    free(before);
}

static void test_a_compaction_cut_mid_erase_never_resurrects_old_settings(void)
{
    /* Part 1: the settings record as it is. */
    fresh_device();
    device_config_t old_newest = fill_log();

    device_config_t next = marked_config(MARK_B);
    model_cut_power_after(UINT32_MAX, 1);
    CHECK(!config_save(&next), "the cut compaction reported success");
    power_cycle();

    /* Two saves more than whole records fit the one erased sector: the
     * refill reaches the end of the space the cut left and compacts exactly
     * once (on a full log, or on the slot that straddles into old data,
     * LOG_DAMAGED), whichever end of the region was erased. Checked below, so
     * a refill too short to reach the boundary cannot pass vacuously. */
    const uint32_t per_sector = FLASH_REGION_SECTOR_SIZE / REC_SLOT;
    const uint32_t compactions0 = config_persist_stats()->compactions;
    device_config_t cfg;
    config_init_defaults(&cfg);
    for (uint32_t i = 0; i < per_sector + 2u && !current_failed; i++) {
        cfg.scope_trigger_level = (int16_t)(i % 100u) - 50;    /* each save differs */
        cfg.scope_ch1_vdiv = (uint8_t)(i % 2u ? MARK_A : MARK_C);
        CHECK(config_save(&cfg), "save %u after the cut failed", i);

        power_cycle();
        device_config_t loaded;
        CHECK_LOAD(config_load_or_defaults(&loaded), CONFIG_LOAD_OK);
        CHECK(loaded.scope_trigger_level == cfg.scope_trigger_level &&
              loaded.scope_ch1_vdiv == cfg.scope_ch1_vdiv,
              "after %u saves since the cut, the boot loaded %s (vdiv %u, level %d) instead "
              "of the newest save (vdiv %u, level %d)", i + 1u,
              memcmp(&loaded, &old_newest, sizeof loaded) == 0
                  ? "the PRE-COMPACTION newest record" : "some other record",
              loaded.scope_ch1_vdiv, loaded.scope_trigger_level,
              cfg.scope_ch1_vdiv, cfg.scope_trigger_level);
    }
    CHECK(config_persist_stats()->compactions - compactions0 == 1u,
          "the saves after the cut compacted %u times, expected once",
          config_persist_stats()->compactions - compactions0);

    /* Part 2: the record layout that tells the erase orders apart. */
    check_tiling_log_never_resurrects();
}

/* ═══════════════════════════════════════════════════════════════════
 * main
 * ═══════════════════════════════════════════════════════════════════ */

enum { MODE_MAIN, MODE_NEGATIVE_CONTROL };
#if !SETTINGS_PERSIST_WRITES
#define BUILD_MODE  MODE_NEGATIVE_CONTROL
#else
#define BUILD_MODE  MODE_MAIN
#endif

int main(void)
{
    printf("=== settings persistence (%s) ===\n",
           BUILD_MODE == MODE_MAIN ? "SETTINGS_PERSIST_WRITES=1"
                                   : "negative control: SETTINGS_PERSIST_WRITES=0");
    printf("(device_config_t is %u bytes; record slot %u)\n",
           (unsigned)sizeof(device_config_t), (unsigned)REC_SLOT);

    if (BUILD_MODE == MODE_MAIN) {
        run("first boot on blank flash yields defaults", test_first_boot_on_blank_flash_yields_defaults);
        run("config defaults and scope_state_init disagree (pinned fact)",
            test_config_defaults_and_scope_state_init_disagree);
        run("save then power cycle round-trips", test_save_then_power_cycle_round_trips);
        run("newest record wins", test_newest_record_wins);
        run("saving unchanged settings is free", test_saving_the_same_settings_twice_is_free);

        run("torn record falls back to the previous one", test_torn_record_falls_back_to_the_previous_one);
        run("corrupt checksum falls back to defaults", test_corrupt_checksum_falls_back_to_defaults);
        run("a rejected record never lands in the caller's struct",
            test_a_rejected_record_never_lands_in_the_callers_struct);
        run("version mismatch falls back to defaults", test_version_mismatch_falls_back_to_defaults);
        run("wrong-size record falls back to defaults", test_wrong_size_record_falls_back_to_defaults);
        run("a destroyed log falls back to defaults", test_completely_corrupt_log_falls_back_to_defaults);

        run("the writer cannot reach a read-only region", test_writer_cannot_reach_a_readonly_region);
        run("normal operation never leaves the settings region",
            test_normal_operation_never_leaves_the_settings_region);
        run("no storage bound refuses rather than pretending",
            test_no_storage_bound_refuses_rather_than_pretending);

        run("autosave settle window", test_autosave_settle_window);
        run("autosave survives a tick wrap", test_autosave_survives_tick_wrap);

        run("live settings survive a power cycle", test_live_settings_survive_a_power_cycle);
        run("startup mode and Auto function survive a power cycle",
            test_startup_mode_and_meter_function_survive_a_power_cycle);
        run("brightness, volume and auto-off survive a power cycle", test_system_prefs_survive_a_power_cycle);
        run("a pre-C15 record gets stock factory brightness / auto-off",
            test_pre_c15_record_gets_stock_factory_prefs);
        run("Restore boots the screen of the last power-off; a screen change writes nothing", test_restore_boots_the_screen_of_the_last_power_off);
        run("a foreign startup mode is the default",
            test_startup_mode_from_a_foreign_record_is_the_default);
        run("boot mode policy", test_boot_mode_policy);
        run("siggen: factory defaults, output OFF at boot", test_siggen_factory_defaults_and_boot_off);
        run("siggen: settings round-trip", test_siggen_settings_round_trip);
        run("siggen: boot policy gates the output", test_siggen_boot_policy_gates_the_output);
        run("siggen: Run/Stop with boot OFF costs no record",
            test_siggen_run_stop_with_boot_off_costs_no_record);
        run("siggen: corrupt record values are sanitised",
            test_siggen_corrupt_record_values_are_sanitised);
        run("presses that change nothing never write", test_presses_that_change_nothing_never_write);
        run("a change undone before settling costs nothing",
            test_a_change_undone_before_settling_costs_nothing);
        run("flush ignores the settle window", test_flush_ignores_the_settle_window);
        run("a corrupt record cannot produce an out-of-range index",
            test_corrupt_record_cannot_produce_an_out_of_range_index);
        run("flush outcome: saved / clean / failed / blocked",
            test_flush_outcome_tells_saved_from_clean_from_failed);
        run("a failing write is not retried on every press",
            test_a_failing_write_is_not_retried_on_every_press);
        run("capture/apply round trip is symmetric", test_capture_apply_round_trip_is_symmetric);
        run("measurement selection survives a power cycle (v5)",
            test_measurement_selection_survives_a_power_cycle);
        run("a v4 record is upgraded, not dropped", test_a_v4_record_is_upgraded_not_dropped);
        run("a v5 record is upgraded, not dropped (v6)", test_a_v5_record_is_upgraded_not_dropped);
        run("the acquisition mode survives a power cycle (v6)", test_acquisition_mode_survives_a_power_cycle);
        run("stored-only fields survive a load/save cycle (M3); FFT settings saved as loaded",
            test_stored_only_fields_survive_a_load_save_cycle);

        run("damage mid-log is never applied", test_damage_mid_log_is_never_applied);
        run("damage at the end of the log is never applied",
            test_damage_at_the_end_of_the_log_is_never_applied);
        run("a save torn at any byte is never applied", test_a_save_torn_at_any_byte_is_never_applied);
        run("a save torn after its length does not stop later saves",
            test_a_save_torn_after_its_length_does_not_stop_later_saves);
        run("a compaction cut before its erase keeps the old log",
            test_a_compaction_cut_before_its_erase_keeps_the_old_log);
        run("a compaction cut between sector erases loads old settings or defaults",
            test_a_compaction_cut_between_sector_erases_loads_old_settings_or_defaults);
        run("a compaction cut inside a sector erase is never applied",
            test_a_compaction_cut_inside_a_sector_erase_is_never_applied);
        run("changes survive power cycles across compaction",
            test_changes_survive_power_cycles_across_compaction);

        /* section 9: #57 and #58 */
        run("a save torn inside its magic or length does not stop later saves",
            test_a_save_torn_inside_its_magic_or_length_does_not_stop_later_saves);
        run("a damaged header mid-log does not stop later saves",
            test_a_damaged_header_mid_log_does_not_stop_later_saves);
        run("a compaction cut inside the first sector's erase does not stop later saves",
            test_a_compaction_cut_inside_the_first_sectors_erase_does_not_stop_later_saves);
        run("a cut while making room keeps the newest save", test_a_cut_while_making_room_keeps_the_newest_save);
        run("a save into an erase gap stays the newest", test_a_save_into_an_erase_gap_stays_the_newest);
        run("every log keeps its newest record across a cut", test_every_log_keeps_its_newest_record_across_a_cut);
        run("a log from before the banks is kept in place", test_a_pre_bank_log_is_kept_in_place);
        run("a compaction cut mid-erase never resurrects old settings",
            test_a_compaction_cut_mid_erase_never_resurrects_old_settings);
    }

    if (BUILD_MODE == MODE_NEGATIVE_CONTROL) {
        run("with writes stubbed, no change survives a power cycle",
            test_with_writes_stubbed_no_change_survives);
        run_expect_red("with writes stubbed, \"changes survive power cycles across compaction\" goes red",
                       test_changes_survive_power_cycles_across_compaction);
    }

    printf("\n%d tests, %d failed\n", tests_run, tests_failed);
    if (tests_failed == 0) {
        printf("%d tests OK\n", tests_run);
    }
    free(model.mem);
    return tests_failed == 0 ? 0 : 1;
}
