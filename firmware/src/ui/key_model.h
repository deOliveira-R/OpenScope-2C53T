/*
 * OpenScope 2C53T - key model (long presses and the stock key meanings)
 *
 * Two pure pieces, no FreeRTOS and no GPIO, so tests/test_key_model.c runs the
 * very code the ISR and the input task run:
 *
 *   key_scan_tick()  the per-key press state machine. button_scan.c's TMR3 ISR
 *                    reads the matrix and calls it once per 2 ms tick; it says
 *                    which keys produced a short or a long press this tick.
 *   key_map()        (context, key, short/long) -> what to do. The scope's
 *                    screen (ui/scope_screen.c) executes the scope's answers
 *                    and the Oscilloscope Settings page its own; anything
 *                    this does not claim comes back KA_LEGACY (POWER, and
 *                    the keys of a mode whose screen has its own table).
 *
 * Stock evidence (V1.2.0): the scanner at 0x080403A4-0x080404DE keeps one
 * counter per key, fires a code at 70 ticks (0x08040 3CE: cmp #70), fires a
 * second code from 72 ticks on every tick (cmp #72, counter decremented back
 * so it re-fires) and a release code for a tap of 2..69 ticks. The key task
 * (0x08040008) does no counting of its own: it takes one byte from the queue
 * at 0x20002D70 and calls the handler in the table at 0x08046548. So the
 * duration a user feels as "long" is decided by the scan call rate, which is
 * not fixed at 500 Hz (TMR3's ARR follows the timebase for the slow codes).
 * That, and the code table at 0x08046528 (not recoverable from the vendor
 * image, the 2026-04-08 re-audit), is why KEY_LONG_TICKS below is OUR value,
 * not a stock constant. TODO(bench): time stock's long BACK with a stopwatch.
 *
 * Stock's key meanings are in the manual's key tables (section 1.1/2.1/3.1,
 * m.p30); the key names there are BACK = our MENU. The scope's short MOVE is
 * "Switch CH1/CH2 Adjustment" and short SELECT "Select Function for
 * Directional Keys" (UI round 1: until then the two short meanings were the
 * other way round; the long ones were fixed in ccea90b).
 *
 * UI round 1 (research/ui/ROUND1_BRIEF.md): short MENU in the scope opens the
 * Oscilloscope Settings page (osc_menu_model.h) at Display; while the page is
 * up it owns the arrows and OK, the key that opened it closes it and MENU
 * goes back a level. Short PRM and short TRIGGER open it LOCKED inside their
 * pane (Parameter Measurement, Trigger Settings): stock V1.2.0 as the owner
 * saw it on unit #2 (2026-11-12); there MENU closes the page, as the opener
 * does, and nothing leads to the rail. This replaced the inline trigger panel
 * (parity C3) on TRIGGER. Short SAVE is a screenshot and long SAVE the
 * gallery in every mode (owner decision D1).
 */

#ifndef KEY_MODEL_H
#define KEY_MODEL_H

#include <stdint.h>
#include <stdbool.h>
#include "ui.h"          /* button_id_t, device_mode_t, BTN_LONG_FLAG */
#include "osc_menu_model.h"   /* osc_row_t / osc_key_t: the args of KA_OSCMENU_* */
#include "view_table.h"       /* key_focus_t, the views */

/* ── Scan timing (ticks of the 500 Hz scan = 2 ms) ────────────────── */
#define KEY_NUM              15
#define KEY_CONFIRM_TICKS    70    /* 140 ms: a press is real (stock: cmp #70) */
#define KEY_REPEAT_INITIAL   250   /* arrows: 500 ms after the confirm */
#define KEY_REPEAT_INTERVAL  75    /* arrows: then every 150 ms */
#ifndef KEY_LONG_TICKS
#define KEY_LONG_TICKS       500   /* 1.0 s from first contact; see header note */
#endif

/* Bits of the 15-bit raw scan word (button_scan.c). */
#define KEYBIT_POWER    0
#define KEYBIT_AUTO     1
#define KEYBIT_CH1      2
#define KEYBIT_MOVE     3
#define KEYBIT_SELECT   4
#define KEYBIT_TRIGGER  5
#define KEYBIT_PRM      6
#define KEYBIT_CH2      7
#define KEYBIT_SAVE     8
#define KEYBIT_MENU     9
#define KEYBIT_UP       10
#define KEYBIT_DOWN     11
#define KEYBIT_LEFT     12
#define KEYBIT_RIGHT    13
#define KEYBIT_OK       14

/* Keys that have a long-press action. For these the short press is delivered
 * on RELEASE (held 70..LONG-1 ticks) and the long press once, at LONG; a
 * short-at-confirm plus a long later would double-fire (long SELECT would
 * flip the probe on its way to the meter). The other keys fire at the confirm
 * exactly as before. POWER is never in the set: its handler polls the pin
 * itself for the shutdown countdown.
 *
 * AUTO/OK/SAVE are in the set because stock gives them long actions (baseline
 * correction, 50 % centre, gallery). All three are built (C10 scope_selfcal,
 * C16 gallery). */
#define KEY_LONG_MASK  ((1u << KEYBIT_AUTO)   | (1u << KEYBIT_CH1)    | \
                        (1u << KEYBIT_MOVE)   | (1u << KEYBIT_SELECT) | \
                        (1u << KEYBIT_TRIGGER)| (1u << KEYBIT_PRM)    | \
                        (1u << KEYBIT_CH2)    | (1u << KEYBIT_SAVE)   | \
                        (1u << KEYBIT_MENU)   | (1u << KEYBIT_OK))

/* Keys that auto-repeat while held (the arrows). */
#define KEY_REPEAT_MASK ((1u << KEYBIT_UP)   | (1u << KEYBIT_DOWN) | \
                         (1u << KEYBIT_LEFT) | (1u << KEYBIT_RIGHT))

typedef struct {
    uint16_t held[KEY_NUM];     /* ticks held, saturating (a byte would stop at 510 ms) */
    uint16_t rep[KEY_NUM];      /* ticks since the confirm, for the repeat */
} key_scan_t;

typedef struct {
    uint8_t bit;                /* KEYBIT_* */
    bool    is_long;
} key_scan_event_t;

void key_scan_init(key_scan_t *s);

/* One scan tick. `raw` is the 15-bit pressed set. Writes the events of this
 * tick to out[] (room for KEY_NUM) and returns how many. */
uint8_t key_scan_tick(key_scan_t *s, uint16_t raw, key_scan_event_t out[KEY_NUM]);

/* ── What the arrows adjust (short SELECT cycles it) ──────────────
 * The jobs (key_focus_t) and the list each view offers are in view_table.h.
 * A job is on offer when the view lists it and what it adjusts exists: the
 * cursor job while cursors are on, the mask job while a mask exists. */

/* The job after cur in the view's list, skipping the ones not on offer. */
key_focus_t key_focus_next(view_sel_t view, key_focus_t cur, bool cursors_on, bool mask_present);
/* cur if the view offers it now, else the view's first job (the view
 * changed, cursors were turned off, the mask was cleared). */
key_focus_t key_focus_sanitize(view_sel_t view, key_focus_t cur, bool cursors_on, bool mask_present);
/* The cursor mode changed: switching the cursors on puts the arrows on the
 * view's cursor job (cur when the view draws no cursors); switching them off
 * takes them off it, to the view's first job. */
key_focus_t key_focus_after_cursor_change(view_sel_t view, key_focus_t cur, bool cursors_on);
const char *key_focus_name(key_focus_t f);     /* short shell word */
const char *key_focus_popup(key_focus_t f);    /* popup text */

/* ── Key -> action ────────────────────────────────────────────────── */
typedef struct {
    device_mode_t mode;
    view_sel_t    view;              /* scope mode: view.mode and split's pair */
    key_focus_t   focus;
    bool          cursors_on;
    bool          mask_present;
    uint8_t       active_channel;    /* 0 = CH1, 1 = CH2 */
    bool          osc_menu_open;     /* the Oscilloscope Settings page is up */
    bool          osc_menu_locked;   /* ... locked to one pane (PRM / TRIGGER) */
    uint8_t       osc_menu_opener;   /* button_id_t that opened (or last deep-linked) it */
} key_ctx_t;

typedef enum {
    KA_LEGACY = 0,        /* not part of the model: the per-mode handlers decide */
    KA_NONE,              /* claimed, nothing to do */
    KA_ENTER_HOME,        /* long BACK: the home page (home_model.h) */
    KA_ENTER_METER,       /* long SELECT */
    KA_ENTER_SCOPE,       /* long MOVE */
    KA_ENTER_SIGGEN,      /* long TRIGGER */
    KA_MEAS_HIDE_TOGGLE,  /* long PRM: arg = the view's results setting (view_results_t) */
    KA_CH_ENABLE_TOGGLE,  /* long CH1/CH2: arg = channel (0/1) */
    KA_SIGGEN_BOOT_TOGGLE,/* long AUTO in the generator: output-at-boot policy (ours) */
    KA_SIGGEN_RUNSTOP,    /* long OK in the generator: output Run/Stop (manual 2.1) */
    KA_GALLERY_OPEN,      /* long SAVE, every mode: screenshot gallery (stock "nine palace grid", D1) */
    KA_SCREENSHOT,        /* short SAVE, every mode: whole-screen capture to the gallery (D1) */
    KA_BASECAL,           /* long AUTO in the scope: baseline correction (stock 0x0800DF58) */
    KA_CENTER50,          /* long OK in the scope: 50 % centre (stock 0x0800DA3A) */
    KA_FOCUS_NEXT,        /* short SELECT, every view: "Select Function for Directional Keys" */
    KA_ADJ_CH_SWITCH,     /* short MOVE: "Switch CH1/CH2 Adjustment" */
    KA_TB_STEP,           /* arg = -1 faster, +1 slower */
    KA_VDIV_STEP,         /* arg = +1 UP */
    KA_CHPOS_STEP,        /* arg = +1 UP */
    KA_TRIGCOL_STEP,      /* arg = -1 left, +1 right */
    KA_TRIGLVL_STEP,      /* arg = +1 UP */
    KA_CURSOR_MOVE,       /* arg = -1 UP, +1 DOWN */
    KA_CURSOR_NEXT,
    KA_SPECTRUM_CURSOR_MOVE,  /* the selected line on a spectrum: arg = -1 UP, +1 DOWN */
    KA_MASK_TOL_V,        /* arg = +1 UP */
    KA_MASK_TOL_H,        /* arg = +1 right */
    KA_MASK_STOPFAIL,     /* short MOVE in the mask stage (no channel to switch there) */
    /* The Oscilloscope Settings page (osc_menu_model.h), any scope view. */
    KA_OSCMENU_OPEN,      /* arg = osc_row_t: open it there, or jump there while open */
    KA_OSCMENU_PANE,      /* arg = osc_row_t: open it locked inside that pane (PRM, TRIGGER) */
    KA_OSCMENU_KEY,       /* arg = osc_key_t: arrows/OK, MENU = OSC_KEY_BACK */
    KA_OSCMENU_CLOSE,     /* the key that opened it, pressed again */
    KA_POWER_PROMPT,      /* short POWER, every screen: MENU+POWER update screen, else the
                           * hold-to-power-off countdown (key_map_global only) */
    /* The rest of the scope's plot keys (ARCH-1 B7: until then KA_LEGACY and
     * a per-key switch). ui/scope_screen.c executes every scope action. */
    KA_COUPLING_TOGGLE,   /* short CH1/CH2, every view: arg = channel (0/1); it becomes the
                           * active channel and its coupling flips DC <-> AC */
    KA_RUNSTOP,           /* short OK, every view: RUN/STOP (SINGLE: re-arm; a held mask
                           * failure: resume) */
    KA_AUTOSET,           /* short AUTO on the time domain: autoset (stock 0x0800CB50), or
                           * the mask's cancel / clear while a mask exists */
    KA_FFT_AUTO,          /* short AUTO on the spectrum: fit its span */
    KA_FFT_REF,           /* UP/DOWN in the spectrum job: reference level, arg = +1 UP */
    KA_FFT_ZOOM           /* LEFT/RIGHT in the spectrum job: arg = -1 in (LEFT), +1 out */
} key_action_t;

typedef struct {
    key_action_t act;
    int8_t       arg;
} key_cmd_t;

key_cmd_t key_map(const key_ctx_t *c, button_id_t btn, bool is_long);

/* The keys that act the same in every screen, overlays and settings pages
 * included (the screen router's step 4, screen.h): long MENU -> home, long
 * MOVE -> meter, long SELECT -> scope, long TRIGGER -> generator, long SAVE
 * -> gallery, short SAVE -> screenshot, short POWER -> the power prompt.
 * Anything else comes back KA_LEGACY: the screens decide. The answer does
 * not depend on the context today (c may be NULL); it takes one so a screen
 * can veto a global later without a signature change.
 *
 * key_map() asks this first and returns its answer, POWER excepted (key_map
 * leaves POWER KA_LEGACY, as it always has), so key_map's answers did not
 * change when this was split out of it (ARCH-1 B1). */
key_cmd_t key_map_global(const key_ctx_t *c, button_id_t btn, bool is_long);

/* Read-only views of the scope screen's UI state, for the status bar (R1-B)
 * and ui.focus / ui.ach. Defined in ui/scope_screen.c (the arrow stage lives
 * there, the active channel in main.c), not in key_model.c, so the host
 * test links without them. */
uint8_t key_focus_get(void);             /* key_focus_t: what the arrows adjust */
view_sel_t scope_view_sel(void);         /* the view on screen: view.mode, view.upper, view.lower */
bool scope_view_takes_peak(void);        /* every view on screen draws peak records (view_takes_peak) */
uint8_t key_active_channel_get(void);    /* 0 = CH1, 1 = CH2 */

#endif /* KEY_MODEL_H */
