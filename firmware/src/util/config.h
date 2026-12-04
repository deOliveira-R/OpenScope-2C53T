/*
 * OpenScope 2C53T - Configuration Save/Load
 *
 * Stores and retrieves user-configurable device settings, and — as of
 * 2026-08-13 — actually persists them across a power cycle.
 *
 * STORAGE BACKEND
 * ---------------
 * The append record log in FLASH_REGION_SETTINGS (flash_regions.h), i.e. the
 * 64 KB window at 0xF10000 of the external W25Q128JV. Nothing here ever names
 * an absolute chip address: every access goes through a region id, so the
 * region layer's read-only enforcement stands between this code and the stock
 * UI assets / `3:/System file/` factory-calibration path. A bug in this file
 * cannot reach them — see test_config_persist.c, which proves that by aiming
 * the writer at a read-only table entry and checking the chip is untouched.
 *
 * Records are appended, never rewritten in place: each save is a new record and
 * the newest CRC-valid one wins. The region layer programs the record header
 * BEFORE the payload, so a save interrupted by a power cut leaves a record of
 * known length whose CRC fails; the scanner steps over it and the previous good
 * settings are still loaded.
 *
 * DEFENCE IN DEPTH. Two independent integrity checks guard a load:
 *   1. the region layer's CRC32 over the record payload (catches a torn or
 *      bit-rotted record);
 *   2. this file's magic / version / checksum (catches a well-formed record
 *      that is not a config of this version).
 * Anything that fails either check falls back to defaults rather than loading
 * garbage into live UI state.
 *
 * ZERO-INIT INVARIANT (load-bearing). device_config_t contains compiler
 * padding. config_init_defaults() memsets the whole struct, so padding is a
 * deterministic zero; callers must derive every config from it and then mutate
 * fields, never build one on an uninitialised stack struct. If padding were
 * random, the checksum would still be self-consistent, but the append log's
 * "identical payload" elision would never fire and every save would burn a
 * record.
 */

#ifndef CONFIG_H
#define CONFIG_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define CONFIG_MAGIC    0x4F534332  /* "OSC2" */

/* Bumped to 3 on 2026-08-13: v3 adds the theme/probe/bw-limit/trigger-source/
 * math/meter block below. A v2 record on a device updated in the field fails
 * the version check and the device comes up on defaults — which is the whole
 * point of having the field. */
#define CONFIG_VERSION  6
/* Bumped to 4 on 2026-11-11 (parity G5): v4 gives the signal generator's
 * duty, enable and boot policy the four bytes of the old unused float
 * siggen_offset, so the record keeps its size. A v3 record fails the version
 * check once and the device comes up on defaults.
 * Bumped to 5 on 2026-11-12 (UI round 1, R1-A): v5 appends the per-channel
 * measurement selection (meas_ch1_mask, meas_ch2_mask; 56 -> 60 bytes). A v4
 * record is UPGRADED on load, not dropped (config_upgrade_v4 in config.c):
 * its first 52 bytes are v5's, so the saved settings survive the update and
 * the two new fields come up on their defaults. Older versions still fall
 * back to defaults. */
#define CONFIG_V4_SIZE  56u   /* sizeof(device_config_t) at v4: checksum at 52 */
/* Bumped to 6 on 2026-12-03 (item 1 s3): v6 appends the scope's acquisition
 * mode (scope_acq_mode, tb.acq: normal or peak records; 60 -> 64 bytes). No
 * padding byte was left (the layout assert below). A v5 record is UPGRADED on
 * load like a v4 one (config_upgrade_older in config.c): its first 56 bytes
 * are v6's, and the new field comes up on its default (normal). An older
 * firmware reads a v6 record as the wrong size and starts on defaults. */
#define CONFIG_V5_SIZE  60u   /* sizeof(device_config_t) at v5: checksum at 56 */

/* device_config_t.sys_prefs_mark: brightness/volume/auto-off are real (C15). */
#define CONFIG_SYS_PREFS_MARK  0xC1u

#define CONFIG_MODE_OSCILLOSCOPE  0
#define CONFIG_MODE_MULTIMETER    1
#define CONFIG_MODE_SIGNAL_GEN     2
#define CONFIG_MODE_SETTINGS       3
#define CONFIG_MODE_HOME           4   /* startup only: stock "None" boots to home */
#define CONFIG_MODE_RESTORE        5   /* startup only: the instrument in last_screen, else home.
                                        * An older firmware reads it as the meter. */

/* All user-configurable settings.
 *
 * WHICH FIELDS ARE LIVE: settings_store.c captures and re-applies the scope
 * block, the theme, the math block, the meter block, startup_mode, last_screen and view_mode. The FFT, signal
 * generator (siggen_waveform, siggen_frequency, siggen_amplitude, siggen_duty,
 * siggen_enabled, siggen_start_on) and language and FFT fields are stored
 * and round-tripped. The generator IS captured and applied (settings_store.c,
 * parity G5) and startup_mode too (M6), and brightness, sound volume and auto-shutdown (C15, sys_prefs.c). The FFT fields
 * are the fft.* settings a spectrum view starts with. The language is NOT applied: nothing in the firmware owns it yet. */
typedef struct {
    uint32_t magic;              /* CONFIG_MAGIC for validation */
    uint16_t version;            /* CONFIG_VERSION */
    /* Oscilloscope */
    uint8_t  scope_ch1_vdiv;     /* Volts/div index (0-9) */
    uint8_t  scope_ch2_vdiv;
    uint8_t  scope_timebase;     /* Timebase index (0-20) */
    uint8_t  scope_trigger_mode; /* 0=auto, 1=normal, 2=single */
    uint8_t  scope_trigger_edge; /* 0=rising, 1=falling */
    uint8_t  meter_link;         /* meter.link: 0 = the meter runs with its screen, 1 = always
                                  * (the policy without a USB host). This is the byte the
                                  * compiler padded before the int16 below: offset 11, zero in
                                  * every record written before the field had a name (the
                                  * zero-init invariant above), so an old record loads as 0 =
                                  * "screen" and the layout, the size and CONFIG_VERSION are
                                  * unchanged. An older firmware carries the byte untouched. */
    int16_t  scope_trigger_level;
    uint8_t  scope_ch1_coupling; /* 0=DC, 1=AC, 2=GND */
    uint8_t  scope_ch2_coupling;
    bool     scope_ch1_enabled;
    bool     scope_ch2_enabled;
    /* FFT */
    uint8_t  fft_window;         /* fft_window_t value */
    uint8_t  fft_avg_count;
    bool     fft_max_hold;
    /* Signal Generator */
    uint8_t  siggen_waveform;
    uint8_t  last_screen;        /* The instrument screen shown at the last power-off, for Startup on
                                  * Boot = Restore: 0 = none (Home, Settings), 1 = scope,
                                  * 2 = meter, 3 = generator (STARTUP_SCREEN_*, startup_policy.h).
                                  * The first of the two bytes the compiler padded before the
                                  * float below: offset 22, zero in every record written before
                                  * it had a name (the zero-init invariant above), so an old
                                  * record loads as "none" and the layout, the size and
                                  * CONFIG_VERSION are unchanged. */
    uint8_t  view_mode;          /* the scope's display view, the pair (view.mode, tb.roll):
                                  * 0 = yt, 1 = yt with roll, 2 = xy, 3 = fft, 4 = split,
                                  * 5 = waterfall (model_view_record_of). The second of those two
                                  * padding bytes: offset 23, zero in every record written before
                                  * it had a name (the zero-init invariant above), so an old
                                  * record loads as 0 = yt (the default) and the layout, the size
                                  * and CONFIG_VERSION are unchanged. An older firmware carries
                                  * the byte untouched. A load only keeps it: the view is put in
                                  * force through the setters once the scheduler runs
                                  * (model_boot_apply, model.h). */
    float    siggen_frequency;   /* Hz, integer-valued 0..50000 (v4 reads it) */
    float    siggen_amplitude;   /* volts, 0.1 V steps (dV / 10) */
    uint8_t  siggen_duty;        /* v4 (was the unused float siggen_offset): 0..100 % */
    uint8_t  siggen_enabled;     /* v4: output enable at the last save (stock E58) */
    uint8_t  siggen_start_on;    /* v4: 1 = restore the enable at boot like stock;
                                  * 0 = always boot OFF (default, safety) */
    uint8_t  sys_prefs_mark;     /* v4 (was siggen_reserved, always 0): CONFIG_SYS_PREFS_MARK
                                  * once a C15 firmware wrote the record. 0 = an older v4
                                  * record, whose brightness 80 / auto-off 30 are the old
                                  * config_init_defaults() values no UI could set: ignored,
                                  * so an update never starts an idle power-off nobody chose. */
    /* Display */
    uint8_t  display_brightness;
    uint8_t  display_persist_mode;
    uint8_t  language;           /* 0=English */
    uint8_t  startup_mode;       /* CONFIG_MODE_* */
    /* System */
    uint8_t  auto_shutdown_mins; /* 0=disabled, 15/30/60 (stock; C15) */
    uint8_t  sound_enabled;      /* sound volume 0..10 (C15; 0/1 before) */
    /* v3 block */
    uint8_t  theme;              /* theme_id_t */
    uint8_t  scope_ch1_probe;    /* 0=1x, 1=10x */
    uint8_t  scope_ch2_probe;
    uint8_t  scope_ch1_bw_limit; /* 20MHz limit on/off */
    uint8_t  scope_ch2_bw_limit;
    uint8_t  scope_trigger_source; /* 0=CH1, 1=CH2 */
    uint8_t  math_enabled;
    uint8_t  math_op;
    uint8_t  meter_submode;
    uint8_t  meter_layout;
    /* v5 block (2026-11-12): stock's Parameter Measurement page, bit i =
     * scope_prm_id_t i shown (meas_select.h). Bits above the 12 are dropped
     * on apply. */
    uint16_t meas_ch1_mask;
    uint16_t meas_ch2_mask;
    /* v6 (2026-12-03): the scope's acquisition mode (tb.acq, acq_mode_t:
     * 0 normal, 1 peak-detect records). The three bytes after it are padding
     * (zero by the zero-init invariant). */
    uint8_t  scope_acq_mode;
    /* Checksum */
    uint32_t checksum;           /* Sum of all bytes before this field */
} device_config_t;

/* meter_link, last_screen and view_mode took padding bytes: nothing moved. */
_Static_assert(offsetof(device_config_t, scope_trigger_edge) == 10u &&
               offsetof(device_config_t, meter_link) == 11u &&
               offsetof(device_config_t, scope_trigger_level) == 12u &&
               offsetof(device_config_t, siggen_waveform) == 21u &&
               offsetof(device_config_t, last_screen) == 22u &&
               offsetof(device_config_t, view_mode) == 23u &&
               offsetof(device_config_t, siggen_frequency) == 24u &&
               offsetof(device_config_t, meas_ch2_mask) == 54u &&
               offsetof(device_config_t, scope_acq_mode) == 56u &&
               offsetof(device_config_t, checksum) == 60u &&
               sizeof(device_config_t) == 64u, "v6 record layout");

/* Initialize config with defaults. Memsets first — see the zero-init
 * invariant above. */
void config_init_defaults(device_config_t *cfg);

/* Compute checksum for config validation */
uint32_t config_compute_checksum(const device_config_t *cfg);

/* Validate a config (magic, version, checksum) */
bool config_validate(const device_config_t *cfg);

/* Serialize config to a byte buffer (for saving to flash).
 * Returns number of bytes written, or 0 on failure. */
uint32_t config_serialize(const device_config_t *cfg, uint8_t *buf, uint32_t buf_size);

/* Deserialize config from a byte buffer (loaded from flash).
 * Returns false if magic, version, or checksum is invalid.
 * NOTE: on failure *cfg has already been overwritten with the rejected bytes.
 * Use config_load()/config_load_or_defaults(), which never leave a caller's
 * struct holding a rejected record. */
bool config_deserialize(device_config_t *cfg, const uint8_t *buf, uint32_t buf_size);

/* ── Write enable — OFF BY DEFAULT ───────────────────────────────────
 *
 * SETTINGS_PERSIST_WRITES gates every flash WRITE this module can make.
 * Reads (config_load, config_load_or_defaults) are never gated.
 *
 * Why it defaults to 0, as of 2026-08-13: this is the first code in the
 * project's history to write the W25Q at runtime, and it has never done so on
 * any physical unit — every result behind it is a host model of NOR behaviour.
 * Models are where this project's bugs have historically lived.
 *
 * The exposure is NOT the factory calibration. Cal is in FLASH_REGION_SYSVOL
 * (0x000000-0x1FFFFF), marked READONLY and enforced by address; every write
 * here goes to FLASH_REGION_SETTINGS at 0xF10000, ~14 MB away and a different
 * region kind. tests/test_config_persist.c aims the writer at sysvol on
 * purpose and every write is refused, with the chip byte-identical after.
 *
 * The exposure is that the region map was derived from full-chip dumps of ONE
 * unit (bench unit #1), where 0xF00000+ is blank. Whether stock's FAT12 on a
 * different unit or firmware revision claims those clusters is unverified.
 * Worst case there is losing settings or a screenshot, not calibration.
 *
 * It stayed off because the failure is asymmetric: low probability, and —
 * until a factory-cal backup exists — no recovery path if the reasoning above
 * is wrong somewhere. The flip condition was: run the supervised bench check
 * (`make guest-persist`), and change this default only once it passed.
 *
 * IT PASSED — 2026-08-20, bench unit #1. First record ever written (one
 * 56-byte record at 0xF10000, verified raw over the shell), restored and
 * pushed to the FPGA across THREE consecutive power cycles, byte-identical
 * no-op elision confirmed across each power-off flush, and `flash wtest`
 * green. The default is therefore now 1. The interlock did its job in both
 * directions, at a price: between 2026-08-13 and 2026-08-20 nobody ran the
 * commissioning step, every flush on every bench build silently refused, and
 * a bench session blamed the write path — because the store's status counted
 * this CHOSEN refusal as a write FAILURE, the exact conflation the paragraph
 * below warned against, and nothing printed writes_enabled until the
 * `settings` shell command grew the line on 2026-08-20.
 *
 * With writes disabled config_save() returns false and counts saves_disabled,
 * NOT saves_failed. A refusal we chose is not a failure we suffered, and any
 * diagnostic that conflates them is lying in the way this project keeps
 * getting burned by.
 */
#ifndef SETTINGS_PERSIST_WRITES
#define SETTINGS_PERSIST_WRITES 1
#endif

/* ── Persistence ─────────────────────────────────────────────────────
 * These require flash_regions_init()/flash_regions_bind_w25q() to have run.
 * With no backend bound they refuse (config_save returns false) rather than
 * pretending: a save that silently goes nowhere is exactly the bug this
 * replaced. */

/* Append the config as a new record. magic/version/checksum are (re)stamped
 * from the current build, so a caller cannot save a record it has mislabelled.
 * A save whose payload is byte-identical to the newest record is elided by the
 * region layer and still returns true. Returns false if the layer is not bound,
 * refused the write, or could not verify it. */
bool config_save(const device_config_t *cfg);

/* At boot, after the load: has the region layer read the settings log through
 * (flash_region_log_prepare), so that the first save of the session costs what
 * the later ones do. Nothing is written. No-op without storage or with writes
 * disabled at build time. */
void config_prepare_saves(void);

/* Load the newest valid record. Returns false — leaving *cfg BYTE-FOR-BYTE
 * untouched — when there is no storage, no record, or the record fails any
 * integrity check. Nothing partially-parsed is ever left in the caller's
 * struct; that is a tested property, not an intention. */
bool config_load(device_config_t *cfg);

typedef enum {
    CONFIG_LOAD_OK = 0,             /* a valid record was loaded              */
    CONFIG_LOAD_NO_STORAGE,         /* region layer not bound                 */
    CONFIG_LOAD_EMPTY,              /* first boot: no record in the log       */
    CONFIG_LOAD_BAD_SIZE,           /* record is not a config of this build   */
    CONFIG_LOAD_INVALID,            /* magic / version / checksum mismatch    */
    CONFIG_LOAD_IO,                 /* flash read failed                      */
} config_load_result_t;

/* Load, or fill *cfg with defaults. *cfg is always left valid, so the caller
 * has no "did it work" branch to get wrong. */
config_load_result_t config_load_or_defaults(device_config_t *cfg);

const char *config_load_result_name(config_load_result_t r);

typedef struct {
    uint32_t saves_ok;         /* including elided no-op saves */
    uint32_t saves_failed;
    uint32_t saves_disabled;   /* refused because SETTINGS_PERSIST_WRITES==0.
                                * Deliberately NOT counted as saves_failed —
                                * nothing was attempted and nothing went wrong. */
    bool     writes_enabled;   /* mirrors SETTINGS_PERSIST_WRITES, so a reader
                                * of these stats never has to guess which build
                                * produced them. */
    uint32_t compactions;      /* the log moved to its other bank       */
    uint32_t loads_ok;
    uint32_t loads_defaulted;
    int32_t  last_save_status; /* flash_region_status_t of the last append */
    int32_t  last_load_status;
} config_persist_stats_t;

const config_persist_stats_t *config_persist_stats(void);
void config_persist_stats_reset(void);

/* ── Autosave policy ─────────────────────────────────────────────────
 * Pure timing policy, no I/O, so it can be tested without a flash model.
 * A settings change marks the state dirty; the write happens only once the
 * change has settled for settle_ms. Deliberately wrap-safe: FreeRTOS tick
 * counts roll over and a naive `now > marked + settle` compare would stall a
 * save for 49 days at the wrap. */
typedef struct {
    bool     pending;
    uint32_t marked_ms;
    uint32_t settle_ms;
} config_autosave_t;

void config_autosave_init(config_autosave_t *a, uint32_t settle_ms);
void config_autosave_mark(config_autosave_t *a, uint32_t now_ms);
bool config_autosave_due(const config_autosave_t *a, uint32_t now_ms);
void config_autosave_done(config_autosave_t *a);

#endif /* CONFIG_H */
