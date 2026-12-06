/*
 * Host test for the executor (src/model/model_exec.c) and the shell's raw
 * route (src/model/model_shell.c), behind a host port instead of FreeRTOS:
 *
 *   - not up -> BUSY; called on the executor -> BUSY (no self-wait)
 *   - queue order (posts and requests applied in arrival order)
 *   - seq-tagged result slots; a late answer is never read as the next one's
 *   - timeout: withdrawn (never applied later) vs in progress (threaded case)
 *   - seq wrap past 0xFFFFFFFF (0 is skipped, the withdrawal compare holds)
 *   - all-or-nothing validation on both sides; stop at the first failure
 *     with failed/applied; check-in between pairs; one redraw per request
 *   - the not-wired list refuses before anything is queued
 *   - queue full -> BUSY; foreign-context counter
 *   - shell lines: OK / CLAMPED / NOT_SET / INVALID / REFUSED / TIMEOUT, and
 *     every `get *` line parses back through prop_line_parse to its value
 *
 * Build/run:  make -C firmware test-model-exec
 */
#define MODEL_INTERNAL
#include "model.h"
#include "model_exec.h"
#include "model_shell.h"
#include "scope_state.h"
#include "meas_select.h"
#include "signal_gen.h"
#include "sys_prefs.h"
#include "theme.h"
#include "math_channel.h"
#include "ui.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; \
    printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKF(c, ...) do { checks++; if (!(c)) { fails++; \
    printf("FAIL %s:%d  %s: ", __FILE__, __LINE__, #c); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ═══ the globals main.c / input_handler.c own in the firmware ═══════ */
volatile device_mode_t  current_mode  = MODE_OSCILLOSCOPE;
volatile startup_mode_t startup_mode  = STARTUP_METER;
volatile uint8_t        active_channel = 0;
volatile uint8_t        meter_submode = 0;
volatile uint8_t        meter_layout  = 0;
volatile bool           math_enabled  = false;
volatile uint8_t        math_op       = 0;
volatile bool           persist_enabled = false;
volatile scope_view_t   scope_view    = SCOPE_VIEW_TIME;
volatile uint8_t        fuse_type     = 0;
volatile uint8_t        fuse_rating_idx = 6;
volatile uint8_t        fuse_view     = 0;
volatile float          fuse_scan_threshold_mv = 0.1f;
uint8_t key_focus_get(void) { return 0; }
volatile uint32_t input_events_done;

void dac_output_apply(const siggen_timing_t *t) { (void)t; }
void dac_output_stop(void) {}
static uint16_t g_dac_buf[SIGGEN_CYCLE_SAMPLES];
uint16_t *dac_output_get_buffer(void) { return g_dac_buf; }
uint32_t dac_output_timer_clock_hz(void) { return 240000000u; }

/* ═══ fake hardware ops ═════════════════════════════════════════════ */
static char     g_log[2048];
static bool     g_fail, g_busy;
static unsigned g_fail_at, g_calls;
static volatile bool g_block_vdiv, g_in_vdiv;   /* threaded case: the op holds */

static void logf_(const char *fmt, ...)
{
    char t[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    strncat(g_log, t, sizeof g_log - strlen(g_log) - 1);
}
static bool nok(void) { return g_fail || (g_fail_at && ++g_calls == g_fail_at); }

/* The two ops that defer, as model_hw_fw.c does in the bench image: the
 * range relays are the meter's on the meter screen, and the meter function
 * is posted only on it (model.h DEFERRED). */
static bool f_vdiv(uint8_t ch, uint8_t i)
{
    g_in_vdiv = true;
    while (g_block_vdiv) usleep(1000);
    g_in_vdiv = false;
    if (current_mode == MODE_MULTIMETER) {
        logf_("vdiv-stored(%u,%u);", ch, i);
        model_hw_deferred("stored: scope FE off");
        return true;
    }
    logf_("vdiv(%u,%u);", ch, i);
    return !nok();
}
static bool f_meter_func(uint8_t m, bool keep)
{
    (void)keep;
    if (current_mode != MODE_MULTIMETER) {
        logf_("meter-stored(%u);", m);
        model_hw_deferred("stored: meter FE off");
        return true;
    }
    logf_("meter_func(%u);", m);
    return !nok();
}
static bool f_coupling(uint8_t ch, uint8_t c) { logf_("coupling(%u,%u);", ch, c); return !nok(); }
/* SPI3 regs 0x01/0x06/0x08: stored in the meter like the relays (model_hw_fw.c) */
static bool fe_off(const char *what, int v)
{
    if (current_mode != MODE_MULTIMETER) return false;
    char t[24];
    snprintf(t, sizeof t, "%s-stored(%d);", what, v);
    logf_("%s", t);
    model_hw_deferred("stored: scope FE off");
    return true;
}
static bool f_timebase(uint8_t c)
{
    if (fe_off("tb", c)) return true;
    logf_("tb(%u);", c);
    return !nok();
}
static bool f_roll(void)
{
    const scope_state_t *ss = scope_state_get();
    if (fe_off("roll", ss->roll)) return true;
    logf_("roll(%d,%u);", ss->roll, ss->roll_step);
    return !nok();
}
static bool f_trig_src(void)
{
    const scope_state_t *ss = scope_state_get();
    if (fe_off("src", ss->trigger.source)) return true;
    logf_("src(%d);", ss->trigger.source);
    return !nok();
}
static bool f_trig_level(int16_t l)
{
    if (fe_off("lvl", l)) return true;
    logf_("lvl(%d);", l);
    return !nok();
}
static void f_gen_freq(uint32_t f)            { logf_("gen_freq(%u);", (unsigned)f); siggen_set_frequency(f); }
static void f_gen_amp(uint8_t a)              { logf_("gen_amp(%u);", a); siggen_set_amplitude_dv(a); }
static void f_gen_out(bool on)                { logf_("gen_out(%d);", on); siggen_enable(on); }
static bool f_busy(void)                      { return g_busy; }
/* The mode switch (op_mode -> input_mode_switch). */
static bool f_mode(uint8_t m)                 { logf_("mode(%u);", m); current_mode = (device_mode_t)m; return !nok(); }
static bool     g_shell_persist = true;      /* `persist off` for bench sweeps when false */
static unsigned g_notes;                     /* settings_store_note_change calls */
static bool f_shell_persist(void)             { return g_shell_persist; }
static void f_note_change(void)               { g_notes++; }

/* The mask's mailbox: the acquisition task applies the newest request when
 * it next polls (mask_poll); until then it is pending. */
static uint8_t  g_tolv = 8, g_tolh = 2, g_mbox_v, g_mbox_h;
static bool     g_mbox_full, g_mask_post_ok = true;
static unsigned g_mask_posts;
static void mask_poll(void) { if (g_mbox_full) { g_tolv = g_mbox_v; g_tolh = g_mbox_h; g_mbox_full = false; } }
static void f_mask_get(uint8_t *v, uint8_t *h, bool *s) { *v = g_tolv; *h = g_tolh; *s = true; }
static bool f_mask_tol(uint8_t v, uint8_t h)
{
    logf_("mask_tol(%u,%u);", v, h);
    if (!g_mask_post_ok) return false;
    g_mask_posts++; g_mbox_v = v; g_mbox_h = h; g_mbox_full = true;
    return true;
}
static bool f_mask_tol_pending(void) { return g_mbox_full; }

/* fpga.c keeps the interleave switch: on, as its initialiser has it */
static bool g_il_on = true;
static bool f_il_enable(bool on)              { g_il_on = on; return true; }
static bool f_il_enabled(void)                { return g_il_on; }

static const model_hw_ops_t k_fake = {
    .mask_get = f_mask_get, .mask_tol = f_mask_tol, .mask_tol_pending = f_mask_tol_pending,
    .mask_pending = f_mask_tol_pending,
    .il_enable = f_il_enable, .il_enabled = f_il_enabled,
    .vdiv = f_vdiv, .coupling = f_coupling, .timebase = f_timebase,
    .gen_freq = f_gen_freq, .gen_amp = f_gen_amp, .gen_out = f_gen_out, .meter_func = f_meter_func,
    .roll = f_roll, .trigger_source = f_trig_src, .trigger_level = f_trig_level,
    .mode = f_mode, .selfcal_busy = f_busy, .shell_persist = f_shell_persist, .note_change = f_note_change,
};

/* ═══ the single-threaded host port ═════════════════════════════════ */
static model_req_t q[MODEL_EXEC_QUEUE_LEN];
static unsigned q_head, q_count;
static unsigned n_wakes, n_sleeps, n_checkins, n_changed, n_service;
static bool     responsive = true;     /* a sleep lets the "input task" run the drain */
static bool     in_exec;               /* the drain is running (on_executor)          */
static int      last_origin = -1;      /* origin of the last request queued            */
static unsigned n_sent;

static bool tp_send(const model_req_t *r)
{
    last_origin = r->origin;
    n_sent++;
    if (q_count == MODEL_EXEC_QUEUE_LEN) return false;
    q[(q_head + q_count) % MODEL_EXEC_QUEUE_LEN] = *r;
    q_count++;
    return true;
}
static bool tp_receive(model_req_t *r)
{
    if (!q_count) return false;
    *r = q[q_head];
    q_head = (q_head + 1u) % MODEL_EXEC_QUEUE_LEN;
    q_count--;
    return true;
}
static void run_executor(void) { in_exec = true; (void)model_exec_drain(); in_exec = false; }
static void tp_wake(void)      { n_wakes++; }
static void tp_sleep(uint32_t ms) { (void)ms; n_sleeps++; if (responsive) run_executor(); }
static void tp_checkin(void)   { n_checkins++; }
static uint16_t last_changed;          /* the groups of the last redraw request */
static void tp_changed(uint16_t g) { n_changed++; last_changed = g; }
static void tp_service(void)   { n_service++; }
static bool tp_on_exec(void)   { return in_exec; }
/* As the firmware's list (model_hw_fw.c): the idle timer is not callable yet. */
static const char *tp_unwired(uint16_t id)
{
    return (id == PROP_ID_SYS_AUTOOFF) ? "idle timer: keys (B4)" : NULL;
}

static const model_exec_port_t k_port = {
    .send = tp_send, .receive = tp_receive, .wake = tp_wake, .sleep_ms = tp_sleep,
    .checkin = tp_checkin, .changed = tp_changed, .service = tp_service,
    .on_executor = tp_on_exec, .unwired = tp_unwired,
};

static void fresh_state(void)
{
    scope_state_init(scope_state_get());
    meas_select_defaults();
    siggen_init(NULL);
    sys_prefs_set_brightness(SYS_BRIGHT_DEFAULT);
    sys_prefs_set_volume(SYS_VOL_DEFAULT);
    theme_init(THEME_DARK_BLUE);
    model_bind_hw(&k_fake);
    (void)model_load_defaults(PF_PERSIST | PF_SESSION | PF_USERCAL, NULL, false);
    current_mode = MODE_OSCILLOSCOPE;    /* (sys.instrument's built-in default is the meter) */
    g_log[0] = '\0';
    g_fail = g_busy = false;
    g_fail_at = g_calls = 0;
    g_block_vdiv = false;
    g_shell_persist = true;
    g_notes = 0;
}

static void fresh(uint32_t first_seq)
{
    fresh_state();
    q_head = q_count = 0;
    last_origin = -1;
    n_sent = 0;
    n_wakes = n_sleeps = n_checkins = n_changed = n_service = 0;
    responsive = true;
    in_exec = false;
    model_exec_test_reset(first_seq);
    model_exec_init(&k_port);
}

static prop_pair_t pr(uint16_t id, int32_t v) { prop_pair_t p = { id, v }; return p; }

static prop_status_t req1(uint16_t id, int32_t v, uint32_t ms, model_result_t *r)
{
    prop_pair_t p = pr(id, v);
    return prop_request(&p, 1, ORIGIN_SHELL, ms, r);
}

/* ═══ executor ══════════════════════════════════════════════════════ */

static void test_not_up(void)
{
    fresh_state();
    model_exec_test_reset(1);
    model_result_t r;
    CHECK(req1(PROP_ID_CH1_VDIV, 4, 600, &r) == PS_BUSY);
    CHECK(!prop_post(PROP_ID_CH1_VDIV, 4, ORIGIN_AUTO));
    CHECK(model_exec_drain() == 0);
    CHECK(prop_get(P(CH1_VDIV)) == 3);
}

static void test_basic(void)
{
    fresh(1);
    model_result_t r;
    CHECK(req1(PROP_ID_CH1_VDIV, 4, 600, &r) == PS_OK);
    CHECK(r.seq == 1 && r.status == PS_OK && r.failed == 1 && r.applied == 1 && !r.in_progress);
    CHECK(prop_get(P(CH1_VDIV)) == 4);
    CHECKF(strcmp(g_log, "vdiv(0,4);") == 0, "%s", g_log);
    CHECK(n_wakes == 1 && n_sleeps == 1 && n_changed == 1);
    CHECK(model_foreign_sets == 0);
    /* the same value again: OK, no change, no redraw */
    CHECK(req1(PROP_ID_CH1_VDIV, 4, 600, &r) == PS_OK && r.seq == 2);
    CHECK(n_changed == 1);
    /* an int is clamped: CLAMPED and the clamped value */
    CHECK(req1(PROP_ID_GEN_FREQ, 99999, 600, &r) == PS_CLAMPED);
    CHECK(prop_get(P(GEN_FREQ)) == 50000);
    model_exec_stats_t st;
    model_exec_stats(&st);
    CHECK(st.requests == 3 && st.applied == 3 && st.timeouts == 0 && st.withdrawn == 0);
}

static void test_order(void)
{
    fresh(1);
    CHECK(prop_post(PROP_ID_CH1_VDIV, 5, ORIGIN_AUTO));
    CHECK(prop_post(PROP_ID_GEN_FREQ, 2000, ORIGIN_AUTO));
    CHECK(prop_post(PROP_ID_CH1_VDIV, 6, ORIGIN_AUTO));
    CHECK(q_count == 3 && n_wakes == 3);
    model_result_t r;
    prop_pair_t p = pr(PROP_ID_CH2_COUPLING, 1);
    CHECK(prop_request(&p, 1, ORIGIN_SHELL, 600, &r) == PS_OK);   /* the drain takes all four */
    CHECKF(strcmp(g_log, "vdiv(0,5);gen_freq(2000);vdiv(0,6);coupling(1,1);") == 0, "%s", g_log);
    CHECK(prop_get(P(CH1_VDIV)) == 6 && prop_get(P(CH2_COUPLING)) == 1);
    CHECK(r.seq == 1);                  /* posts carry no seq: the first request is 1 */
    /* one redraw per request (posts are AUTO: they redraw too) */
    CHECK(n_changed == 4);
}

static void test_all_or_nothing(void)
{
    fresh(1);
    model_result_t r;
    /* caller side: the second pair is out of range -> nothing queued */
    prop_pair_t a[2] = { pr(PROP_ID_CH1_VDIV, 4), pr(PROP_ID_CH1_COUPLING, 7) };
    CHECK(prop_request(a, 2, ORIGIN_SHELL, 600, &r) == PS_INVALID);
    CHECK(r.failed == 1 && q_count == 0 && n_wakes == 0 && g_log[0] == '\0');
    CHECK(prop_get(P(CH1_VDIV)) == 3);
    /* executor side: a post with a bad value applies nothing */
    CHECK(prop_post(PROP_ID_CH1_COUPLING, 7, ORIGIN_AUTO));
    run_executor();
    CHECK(g_log[0] == '\0' && prop_get(P(CH1_COUPLING)) == 0);
    /* a read-only property */
    CHECK(req1(PROP_ID_UI_FOCUS, 1, 600, &r) == PS_INVALID && q_count == 0);
    /* 5 PF_HW pairs, 9 pairs */
    prop_pair_t h[9] = { pr(PROP_ID_CH1_VDIV, 1), pr(PROP_ID_CH2_VDIV, 1), pr(PROP_ID_TB_CODE, 1),
                         pr(PROP_ID_CH1_COUPLING, 1), pr(PROP_ID_CH2_COUPLING, 1),
                         pr(PROP_ID_CH1_PROBE, 1), pr(PROP_ID_CH2_PROBE, 1), pr(PROP_ID_TRIG_EDGE, 1),
                         pr(PROP_ID_VIEW_TRUESCALE, 1) };
    CHECK(prop_request(h, 5, ORIGIN_SHELL, 600, &r) == PS_INVALID && r.failed == 5);
    CHECK(prop_request(h, 9, ORIGIN_SHELL, 600, &r) == PS_INVALID && r.failed == 9);
    CHECK(q_count == 0 && g_log[0] == '\0');
    /* 4 PF_HW + 4 plain = 8 pairs: fine */
    prop_pair_t ok[8] = { h[0], h[1], h[2], h[3], h[5], h[6], h[7], h[8] };
    CHECK(prop_request(ok, 8, ORIGIN_SHELL, 1500, &r) == PS_OK && r.applied == 8);
    CHECK(n_checkins >= 7 + 1);         /* between pairs, and after the request */
}

static void test_stop_at_failure(void)
{
    fresh(1);
    model_result_t r;
    prop_pair_t a[3] = { pr(PROP_ID_CH1_VDIV, 2), pr(PROP_ID_CH2_VDIV, 2), pr(PROP_ID_TB_CODE, 5) };
    g_fail_at = 2;                       /* the second owner call says no */
    CHECK(prop_request(a, 3, ORIGIN_SHELL, 1500, &r) == PS_NOT_SET);
    CHECK(r.failed == 1 && r.applied == 1);
    CHECKF(strcmp(r.note.text, "relay apply failed") == 0, "%s", r.note.text);
    CHECK(prop_get(P(CH1_VDIV)) == 2);   /* applied, not rolled back */
    CHECK(prop_get(P(CH2_VDIV)) == 5);   /* NOT_SET keeps the old value */
    CHECK(prop_get(P(TB_CODE)) == 10);   /* never reached */
    CHECKF(strcmp(g_log, "vdiv(0,2);vdiv(1,2);") == 0, "%s", g_log);
    /* self-cal running: scope sets from the shell are BUSY */
    g_fail_at = 0;
    g_busy = true;
    CHECK(req1(PROP_ID_CH1_VDIV, 4, 600, &r) == PS_BUSY && r.failed == 0);
    CHECK(prop_get(P(CH1_VDIV)) == 2);
    g_busy = false;
}

static void test_unwired(void)
{
    fresh(1);
    model_result_t r;
    CHECK(req1(PROP_ID_SYS_AUTOOFF, 2, 600, &r) == PS_REFUSED);
    CHECK(r.failed == 0 && q_count == 0 && n_wakes == 0);
    CHECK(strcmp(r.note.text, "idle timer: keys (B4)") == 0);
    CHECK(prop_unwired_reason(P(SYS_AUTOOFF)) != NULL);
    CHECK(prop_unwired_reason(P(CH1_VDIV)) == NULL);
    /* sys.mode / sys.instrument are wired (B1's input_mode_switch) */
    CHECK(prop_unwired_reason(P(SYS_MODE)) == NULL && prop_unwired_reason(P(SYS_INSTRUMENT)) == NULL);
    /* the drain refuses a post too */
    CHECK(prop_post(PROP_ID_SYS_AUTOOFF, 2, ORIGIN_AUTO));
    run_executor();
    CHECK(prop_get(P(SYS_AUTOOFF)) == 0);
}

static void test_timeout_withdrawn(void)
{
    fresh(1);
    model_result_t r;
    responsive = false;                  /* the input task is stuck (gallery, countdown) */
    CHECK(req1(PROP_ID_CH1_VDIV, 7, 50, &r) == PS_TIMEOUT);
    CHECK(!r.in_progress && r.seq == 1 && r.applied == 0);
    CHECK(n_sleeps == 5);                /* 50 ms in 10 ms polls, then gave up */
    CHECK(q_count == 1);
    /* the input task comes back: the withdrawn request is skipped */
    responsive = true;
    CHECK(req1(PROP_ID_CH1_VDIV, 2, 600, &r) == PS_OK);
    CHECK(r.seq == 2 && prop_get(P(CH1_VDIV)) == 2);
    CHECKF(strcmp(g_log, "vdiv(0,2);") == 0, "%s", g_log);   /* 7 was never applied */
    model_exec_stats_t st;
    model_exec_stats(&st);
    CHECK(st.withdrawn == 1 && st.timeouts == 1 && st.applied == 1);
}

static void test_queue_full(void)
{
    fresh(1);
    model_result_t r;
    responsive = false;
    for (int i = 0; i < 4; i++) CHECK(prop_post(PROP_ID_GEN_FREQ, 100 + i, ORIGIN_AUTO));
    CHECK(!prop_post(PROP_ID_GEN_FREQ, 200, ORIGIN_AUTO));
    CHECK(req1(PROP_ID_CH1_VDIV, 4, 600, &r) == PS_BUSY);
    CHECK(strcmp(r.note.text, "request queue full") == 0 && n_sleeps == 0);
    model_exec_stats_t st;
    model_exec_stats(&st);
    CHECK(st.full == 2);
    run_executor();
    CHECK(prop_get(P(GEN_FREQ)) == 103 && q_count == 0);
}

static void test_seq_wrap(void)
{
    fresh(0xFFFFFFFEu);
    model_result_t r;
    CHECK(req1(PROP_ID_CH1_VDIV, 1, 600, &r) == PS_OK && r.seq == 0xFFFFFFFEu);
    responsive = false;
    CHECK(req1(PROP_ID_CH1_VDIV, 8, 30, &r) == PS_TIMEOUT && r.seq == 0xFFFFFFFFu);
    responsive = true;
    CHECK(req1(PROP_ID_CH1_VDIV, 2, 600, &r) == PS_OK);
    CHECK(r.seq == 1u);                  /* 0 is skipped */
    CHECK(prop_get(P(CH1_VDIV)) == 2);
    CHECKF(strcmp(g_log, "vdiv(0,1);vdiv(0,2);") == 0, "%s", g_log);   /* 8: withdrawn */
    CHECK(req1(PROP_ID_CH1_VDIV, 3, 600, &r) == PS_OK && r.seq == 2u);
}

static void test_context(void)
{
    fresh(1);
    model_result_t r;
    in_exec = true;                      /* a request from the executor would wait for itself */
    CHECK(req1(PROP_ID_CH1_VDIV, 4, 600, &r) == PS_BUSY && q_count == 0);
    model_exec_check_context();
    CHECK(model_foreign_sets == 0);
    in_exec = false;
    model_exec_check_context();          /* an apply op on another task */
    CHECK(model_foreign_sets == 1);
    (void)model_exec_drain();            /* a drain on another task */
    CHECK(model_foreign_sets == 2);
    CHECK(n_service == 1);
}

/* ═══ threaded: a real executor, a hold in the owner call ═══════════ */

static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t exec_thread;
/* The executor names itself before its first pass: pthread_create may store exec_thread only after the new thread is
 * already running, and a drain in that gap counted as a foreign set (seen once, under the gate's load). */
static pthread_t exec_self;
static volatile bool exec_up;
static volatile bool exec_stop;

static bool th_send(const model_req_t *r)  { pthread_mutex_lock(&mx); bool b = tp_send(r); pthread_mutex_unlock(&mx); return b; }
static bool th_receive(model_req_t *r)     { pthread_mutex_lock(&mx); bool b = tp_receive(r); pthread_mutex_unlock(&mx); return b; }
/* While the owner call is held, the caller's clock waits for the executor
 * to be inside it, so "in progress" does not depend on host scheduling. */
static void th_sleep(uint32_t ms)
{
    usleep(ms * 1000u);
    while (g_block_vdiv && !g_in_vdiv) usleep(1000);
}
static bool th_on_exec(void)               { return exec_up && pthread_equal(pthread_self(), exec_self); }
static void th_nop(void)                   {}
static void th_changed(uint16_t g) { (void)g; }

static const model_exec_port_t k_thread_port = {
    .send = th_send, .receive = th_receive, .wake = th_nop, .sleep_ms = th_sleep,
    .checkin = th_nop, .changed = th_changed, .service = th_nop,
    .on_executor = th_on_exec, .unwired = tp_unwired,
};

static void *exec_main(void *arg)
{
    (void)arg;
    exec_self = pthread_self();
    exec_up = true;
    while (!exec_stop) { (void)model_exec_drain(); usleep(1000); }
    return NULL;
}

static void test_threaded_in_progress(void)
{
    fresh_state();
    q_head = q_count = 0;
    model_exec_test_reset(1);
    model_exec_init(&k_thread_port);
    exec_stop = false;
    exec_up = false;
    CHECK(pthread_create(&exec_thread, NULL, exec_main, NULL) == 0);
    while (!exec_up) usleep(1000);       /* requests only once the executor is known */

    model_result_t r;
    CHECK(req1(PROP_ID_GEN_AMP, 15, 600, &r) == PS_OK && r.seq == 1);   /* the executor runs */

    g_block_vdiv = true;                 /* the owner call holds, like a 1 s fpga_acq_pause */
    CHECK(req1(PROP_ID_CH1_VDIV, 7, 40, &r) == PS_TIMEOUT);
    CHECK(r.in_progress && r.seq == 2);  /* it had started: "still applying" */
    CHECK(g_in_vdiv);
    g_block_vdiv = false;                /* it finishes late, into slot 2 */
    for (int i = 0; i < 200 && prop_get(P(CH1_VDIV)) != 7; i++) usleep(1000);
    CHECK(prop_get(P(CH1_VDIV)) == 7);

    /* The next request reads its own answer, not request 2's late one. */
    g_fail = true;
    CHECK(req1(PROP_ID_CH2_VDIV, 1, 600, &r) == PS_NOT_SET);
    CHECK(r.seq == 3 && r.failed == 0 && r.applied == 0);
    g_fail = false;
    CHECK(req1(PROP_ID_GEN_OUT, 1, 600, &r) == PS_OK && r.seq == 4);
    CHECK(model_foreign_sets == 0);

    exec_stop = true;
    pthread_join(exec_thread, NULL);
}

/* ═══ the shell ═════════════════════════════════════════════════════ */

static char out[64][192];
static unsigned n_out;
static void collect(const char *line)
{
    if (n_out < 64) { strncpy(out[n_out], line, sizeof out[0] - 1); out[n_out][sizeof out[0] - 1] = '\0'; }
    n_out++;
}
static void sh_reset(void) { n_out = 0; }
static bool starts(unsigned i, const char *s) { return i < n_out && i < 64 && strncmp(out[i], s, strlen(s)) == 0; }
static bool ends(unsigned i, const char *s)
{
    if (i >= n_out || i >= 64) return false;
    const size_t l = strlen(out[i]), k = strlen(s);
    return l >= k && strcmp(out[i] + l - k, s) == 0;
}

static void test_shell_set(void)
{
    fresh(1);
    sh_reset(); model_shell_set("ch1.vdiv 4", collect);
    CHECKF(n_out == 1 && starts(0, "OK ch1.vdiv=4  # "), "%s", out[0]);
    sh_reset(); model_shell_set("gen.amp 1.5 V", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK gen.amp=1.5 V") == 0, "%s", out[0]);
    sh_reset(); model_shell_set("gen.freq 99999", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "CLAMPED gen.freq=50000 Hz") == 0, "%s", out[0]);
    sh_reset(); model_shell_set("ch1.coupling=AC ch1.vdiv=+1", collect);
    CHECKF(n_out == 2 && strcmp(out[0], "OK ch1.coupling=AC") == 0 && starts(1, "OK ch1.vdiv=5"),
           "%s | %s", out[0], out[1]);
    g_fail = true;
    sh_reset(); model_shell_set("ch1.vdiv 6", collect);
    CHECKF(n_out == 1 && starts(0, "NOT_SET ch1.vdiv (relay apply failed); old value kept: 5"), "%s", out[0]);
    g_fail_at = 2; g_calls = 0; g_fail = false;
    sh_reset(); model_shell_set("ch1.vdiv=1 ch2.vdiv=1 tb.code=4", collect);
    CHECKF(n_out == 3 && starts(0, "OK ch1.vdiv=1") && starts(1, "NOT_SET ch2.vdiv (relay apply failed)") &&
           strcmp(out[2], "  not applied: tb.code") == 0, "%s | %s | %s", out[0], out[1], out[2]);
    g_fail_at = 0;
    sh_reset(); model_shell_set("nope 1", collect);
    CHECK(n_out == 1 && strcmp(out[0], "INVALID nope (unknown property); nothing applied") == 0);
    sh_reset(); model_shell_set("ui.focus 1", collect);
    CHECK(n_out == 1 && strcmp(out[0], "INVALID ui.focus (read only); nothing applied") == 0);
    sh_reset(); model_shell_set("ch1.coupling GND", collect);
    CHECKF(n_out == 1 && starts(0, "INVALID ch1.coupling=GND (bad value"), "%s", out[0]);
    sh_reset(); model_shell_set("ch1.coupling 2", collect);
    CHECKF(n_out == 1 && starts(0, "INVALID ch1.coupling=2 (read only/out of range); nothing applied"), "%s", out[0]);
    sh_reset(); model_shell_set("sys.autooff 15min", collect);
    CHECKF(n_out == 1 && starts(0, "REFUSED sys.autooff (idle timer: keys (B4)); old value kept: off"), "%s", out[0]);
    sh_reset(); model_shell_set("ch1.vdiv=4 sys.autooff=15min", collect);
    CHECKF(n_out == 1 && starts(0, "REFUSED sys.autooff (idle timer: keys (B4)); old value kept: off; nothing applied"),
           "%s", out[0]);
    CHECK(prop_get(P(CH1_VDIV)) == 1);   /* unchanged by the refused pair set */
    sh_reset(); model_shell_set("ch1.vdiv", collect);
    CHECKF(n_out == 1 && starts(0, "INVALID ch1.vdiv= (bad value"), "%s", out[0]);
    responsive = false;
    sh_reset(); model_shell_set("ch1.vdiv 3", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "TIMEOUT: input task busy (gallery/countdown/selfcal?); nothing applied") == 0,
           "%s", out[0]);
    CHECK(n_sleeps >= MODEL_EXEC_HW_TIMEOUT_MS / MODEL_EXEC_POLL_MS);   /* PF_HW: the 1.5 s budget */
    unsigned s0 = n_sleeps;
    sh_reset(); model_shell_set("ch1.probe 10x", collect);
    CHECK(n_sleeps - s0 == MODEL_EXEC_TIMEOUT_MS / MODEL_EXEC_POLL_MS);  /* no HW: 600 ms */
    responsive = true;
    sh_reset(); model_shell_set("ch1.bwlimit on", collect);
    CHECK(prop_get(P(CH1_VDIV)) == 1 && prop_get(P(CH1_PROBE)) == 0);   /* withdrawn, not applied */
}

static void test_shell_get_roundtrip(void)
{
    fresh(1);
    sh_reset(); model_shell_get("*", collect);
    CHECK(n_out == prop_count());
    for (unsigned i = 0; i < n_out && i < 64; i++) {
        const prop_desc_t *p = NULL;
        int32_t v = 0;
        const prop_status_t s = prop_line_parse(out[i], &p, &v);
        CHECKF(s == PS_OK && p == prop_at((uint16_t)i) && v == prop_get(p), "line '%s'", out[i]);
    }
    sh_reset(); model_shell_get("ch1.*", collect);
    CHECK(n_out == 7);
    sh_reset(); model_shell_get("gen.amp tb.code", collect);
    CHECKF(n_out == 2 && strcmp(out[0], "gen.amp=3.0 V") == 0 && starts(1, "tb.code=10  # "), "%s | %s", out[0], out[1]);
    sh_reset(); model_shell_get("bogus", collect);
    CHECK(n_out == 1 && starts(0, "ERR unknown property 'bogus'"));
    sh_reset(); model_shell_get("zz.*", collect);
    CHECK(n_out == 1 && starts(0, "ERR no property matches"));
    sh_reset(); model_shell_list("", collect);
    CHECK(n_out == (unsigned)prop_count() + 1u);
    sh_reset(); model_shell_list("sys.", collect);
    CHECK(n_out == 9);                       /* sys.lastscreen is the ninth */
    CHECK(strstr(out[1], "NOWIRE") == NULL && strstr(out[5], "NOWIRE") != NULL);   /* sys.mode, sys.autooff */
    sh_reset(); model_shell_describe("ch1.vdiv", collect);
    bool vals = false, owner = false;
    for (unsigned i = 0; i < n_out && i < 64; i++) {
        if (strstr(out[i], "values:")) vals = true;
        if (strstr(out[i], "owner:   fpga_apply_vdiv")) owner = true;
    }
    CHECK(vals && owner && starts(0, "ch1.vdiv: enum 0..9"));
    sh_reset(); model_shell_describe("sys.autooff", collect);
    CHECK(strstr(out[n_out - 1], "get only for now: idle timer") != NULL);
    sh_reset(); model_shell_describe("sys.instrument", collect);
    CHECK(strcmp(out[n_out - 1], "  shell:   set sys.instrument <value> (the input task applies it)") == 0);
    for (unsigned i = 0; i < n_out && i < 64; i++) CHECK(strlen(out[i]) < 128);
}

/* `set mask.tolv=.. mask.tolh=..` through the shell route and the executor:
 * ONE request to the acquisition task, whatever it is doing. */
static void test_mask_one_request(void)
{
    fresh(1);
    g_tolv = 8; g_tolh = 2; g_mbox_full = false; g_mask_posts = 0; g_mask_post_ok = true;
    g_log[0] = '\0';
    sh_reset(); model_shell_set("mask.tolv=12 mask.tolh=4", collect);
    CHECKF(n_out == 2 && strncmp(out[0], "OK mask.tolv=12", 15) == 0 && strncmp(out[1], "OK mask.tolh=4", 14) == 0,
           "%u [%s] [%s]", n_out, out[0], n_out > 1 ? out[1] : "");
    CHECKF(strcmp(g_log, "mask_tol(12,4);") == 0 && g_mask_posts == 1, "[%s]", g_log);
    CHECK(g_tolv == 8 && g_tolh == 2);                       /* the acquisition task has not polled yet */
    CHECK(prop_get(P(MASK_TOLV)) == 12 && prop_get(P(MASK_TOLH)) == 4 && prop_get(P(MASK_PENDING)) == 1);
    mask_poll();
    CHECK(g_tolv == 12 && g_tolh == 4 && prop_get(P(MASK_PENDING)) == 0);
    /* the other order, with a pair between them, still asleep */
    g_log[0] = '\0';
    sh_reset(); model_shell_set("mask.tolh=6 trig.x=100 mask.tolv=20", collect);
    CHECKF(n_out == 3 && strcmp(g_log, "mask_tol(20,6);") == 0, "%u [%s]", n_out, g_log);
    mask_poll();
    CHECK(g_tolv == 20 && g_tolh == 6);
    /* two lines while it sleeps: the second builds on the first's request */
    g_log[0] = '\0';
    sh_reset(); model_shell_set("mask.tolv 30", collect);
    sh_reset(); model_shell_set("mask.tolh 9", collect);
    CHECKF(strcmp(g_log, "mask_tol(30,6);mask_tol(30,9);") == 0, "[%s]", g_log);
    mask_poll();
    CHECK(g_tolv == 30 && g_tolh == 9);
    /* a pair after them fails: what was staged still goes out, once */
    g_log[0] = '\0'; g_fail = true;
    sh_reset(); model_shell_set("mask.tolv=10 mask.tolh=3 ch1.vdiv=5", collect);
    g_fail = false;
    CHECKF(strstr(g_log, "mask_tol(10,3);") != NULL && n_out >= 1 && strncmp(out[n_out - 1], "NOT_SET ch1.vdiv", 16) == 0,
           "[%s] [%s]", g_log, out[n_out - 1]);
    mask_poll();
    CHECK(g_tolv == 10 && g_tolh == 3);
    /* the post refused: the request fails on the last tolerance pair, nothing is left staged */
    g_log[0] = '\0'; g_mask_post_ok = false;
    sh_reset(); model_shell_set("mask.tolv=14 mask.tolh=5", collect);
    g_mask_post_ok = true;
    CHECKF(n_out >= 1 && strncmp(out[n_out - 1], "NOT_SET mask.tolh", 17) == 0, "[%s]", out[n_out - 1]);
    CHECK(prop_get(P(MASK_TOLV)) == 10 && prop_get(P(MASK_TOLH)) == 3);
    /* view.run is on the direct route now (it was refused: "RUN/STOP: OK key (B7)") */
    sh_reset(); model_shell_set("view.run off", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK view.run=off") == 0 && prop_get(P(VIEW_RUN)) == 0, "%s", out[0]);
    sh_reset(); model_shell_set("view.run on", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK view.run=on") == 0 && prop_get(P(VIEW_RUN)) == 1, "%s", out[0]);
}

/* The shell set queues ORIGIN_SHELL: that origin is what `persist off`
 * (shell_persist) silences, so a bench sweep never wears the W25Q. */
static void test_shell_origin(void)
{
    fresh(1);
    g_shell_persist = false;
    sh_reset(); model_shell_set("ch1.coupling 1", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK ch1.coupling=AC") == 0, "%s", out[0]);
    CHECK(last_origin == ORIGIN_SHELL && n_sent == 1);
    CHECK(prop_get(P(CH1_COUPLING)) == 1 && g_notes == 0);        /* changed, not noted */
    sh_reset(); model_shell_set("ch1.coupling=DC ch1.probe=10x", collect);
    CHECK(last_origin == ORIGIN_SHELL && g_notes == 0 && prop_get(P(CH1_COUPLING)) == 0);
    /* control: persist on, the same set is noted once */
    g_shell_persist = true;
    sh_reset(); model_shell_set("ch1.coupling 1", collect);
    CHECK(last_origin == ORIGIN_SHELL && g_notes == 1);
    /* and a key-origin request is noted even under persist off */
    g_shell_persist = false;
    model_result_t r;
    prop_pair_t p = pr(PROP_ID_CH1_COUPLING, 0);
    CHECK(prop_request(&p, 1, ORIGIN_KEY, 600, &r) == PS_OK && g_notes == 2);
}

/* More than 8 pairs never reaches the queue (set_req_t has 8 slots); more
 * than 4 hardware pairs is refused with its own note. */
static void test_shell_pair_limits(void)
{
    fresh(1);
    sh_reset();
    model_shell_set("ch1.probe=10x ch2.probe=10x ch1.bwlimit=on ch2.bwlimit=on trig.edge=1 "
                    "view.truescale=1 gen.wave=1 ch2.meas=0 ch1.meas=0", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "INVALID ch1.meas (more than 8 pairs); nothing applied") == 0, "%s", out[0]);
    CHECK(n_sent == 0 && q_count == 0 && n_wakes == 0);
    CHECK(prop_get(P(CH1_PROBE)) == 0 && prop_get(P(CH2_MEAS)) != 0);
    /* exactly 8: applied */
    sh_reset();
    model_shell_set("ch1.probe=10x ch2.probe=10x ch1.bwlimit=on ch2.bwlimit=on trig.edge=1 "
                    "view.truescale=1 gen.wave=1 ch2.meas=0", collect);
    CHECKF(n_out == 8 && starts(0, "OK ch1.probe=10X") && starts(7, "OK ch2.meas="), "%u %s", n_out, out[7]);
    CHECK(n_sent == 1);
    /* 5 PF_HW pairs: the HW note */
    sh_reset();
    model_shell_set("ch1.vdiv=1 ch2.vdiv=1 tb.code=4 ch1.coupling=1 ch2.coupling=1", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "INVALID (more than 4 HW pairs); nothing applied") == 0,
           "%s", out[0]);
    CHECK(n_sent == 1 && g_log[0] == '\0' && prop_get(P(CH1_VDIV)) == 3);
}

/* The owner's model (2026-11-13): sys.instrument is only the UI binding.
 * The raw route sets every instrument's properties in every binding; the
 * state always updates, and the answer says whether the hardware followed
 * at once or the value was stored for the posture's entry code. */
static const device_mode_t k_bindings[] = {
    MODE_OSCILLOSCOPE, MODE_MULTIMETER, MODE_SIGNAL_GEN, MODE_SETTINGS, MODE_HOME,
};

static void test_bindings_state(void)
{
    for (unsigned b = 0; b < sizeof k_bindings / sizeof k_bindings[0]; b++) {
        fresh(1);
        current_mode = k_bindings[b];
        const bool meter = (current_mode == MODE_MULTIMETER);
        char want[64];

        sh_reset(); model_shell_set("ch1.vdiv 6", collect);
        CHECKF(n_out == 1 && starts(0, "OK ch1.vdiv=6") &&
               (strstr(out[0], " ; stored: scope FE off") != NULL) == meter, "[%u] %s", b, out[0]);
        CHECK(prop_get(P(CH1_VDIV)) == 6);
        CHECKF(strcmp(g_log, meter ? "vdiv-stored(0,6);" : "vdiv(0,6);") == 0, "[%u] %s", b, g_log);
        CHECK(meter ? prop_last_deferred() != NULL : prop_last_deferred() == NULL);

        g_log[0] = '\0';
        sh_reset(); model_shell_set("meter.func acv", collect);
        snprintf(want, sizeof want, "OK meter.func=acv ; %s",
                 meter ? "posture posted" : "stored: meter FE off");
        CHECKF(n_out == 1 && strcmp(out[0], want) == 0, "[%u] %s", b, out[0]);
        CHECK(prop_get(P(METER_FUNC)) == 1);

        /* the generator (MCU DAC2) and the state-only properties: live everywhere */
        sh_reset(); model_shell_set("gen.freq 2000", collect);
        CHECKF(n_out == 1 && strcmp(out[0], "OK gen.freq=2000 Hz") == 0, "[%u] %s", b, out[0]);
        CHECK(prop_get(P(GEN_FREQ)) == 2000);
        sh_reset(); model_shell_set("view.mode fft", collect);
        CHECKF(n_out == 1 && strcmp(out[0], "OK view.mode=fft") == 0, "[%u] %s", b, out[0]);
        sh_reset(); model_shell_set("ch1.coupling AC", collect);
        CHECKF(n_out == 1 && strcmp(out[0], "OK ch1.coupling=AC") == 0, "[%u] %s", b, out[0]);
        sh_reset(); model_shell_set("trig.edge 1", collect);
        CHECKF(n_out == 1 && starts(0, "OK trig.edge="), "[%u] %s", b, out[0]);
        /* get reads every instrument whatever is bound */
        sh_reset(); model_shell_get("ch1.vdiv meter.func gen.freq", collect);
        CHECKF(n_out == 3 && starts(0, "ch1.vdiv=6") && strcmp(out[1], "meter.func=acv") == 0 &&
               strcmp(out[2], "gen.freq=2000 Hz") == 0, "[%u] %s | %s | %s", b, out[0], out[1], out[2]);
        CHECK(model_foreign_sets == 0);
    }
}

static void test_bindings_multi(void)
{
    /* one request across three instruments in the meter binding: all
     * applied, each stored pair's own line says so, the live ones do not */
    fresh(1);
    current_mode = MODE_MULTIMETER;
    sh_reset(); model_shell_set("ch1.vdiv=5 gen.freq=3000 ch2.vdiv=4 meter.func=ohm", collect);
    CHECKF(n_out == 4 && starts(0, "OK ch1.vdiv=5") && ends(0, " ; stored: scope FE off") &&
           strcmp(out[1], "OK gen.freq=3000 Hz") == 0 &&
           starts(2, "OK ch2.vdiv=4") && ends(2, " ; stored: scope FE off") &&
           strcmp(out[3], "OK meter.func=ohm ; posture posted") == 0,
           "%s | %s | %s | %s", out[0], out[1], out[2], out[3]);
    CHECK(prop_get(P(CH1_VDIV)) == 5 && prop_get(P(CH2_VDIV)) == 4 && prop_get(P(METER_FUNC)) == 6);
    CHECKF(strcmp(g_log, "vdiv-stored(0,5);gen_freq(3000);vdiv-stored(1,4);meter_func(6);") == 0, "%s", g_log);

    /* the same request in the scope binding: the meter function is the stored one */
    fresh(1);
    sh_reset(); model_shell_set("ch1.vdiv=5 gen.freq=3000 meter.func=ohm", collect);
    CHECKF(n_out == 3 && strstr(out[0], "stored") == NULL && strstr(out[1], "stored") == NULL &&
           strcmp(out[2], "OK meter.func=ohm ; stored: meter FE off") == 0, "%s", out[2]);
    /* a stored pair's reason never lands on a later live pair's line, and a
     * live pair's note stays on its own line */
    sh_reset(); model_shell_set("meter.func=dcv trig.mode=single gen.freq=1500", collect);
    CHECKF(n_out == 3 && strcmp(out[0], "OK meter.func=dcv ; stored: meter FE off") == 0 &&
           strcmp(out[1], "OK trig.mode=Single ; Await Trigger...") == 0 &&
           strcmp(out[2], "OK gen.freq=1500 Hz") == 0, "%s | %s | %s", out[0], out[1], out[2]);

    /* a single pair keeps the op's reason; a live multi-set has no note */
    sh_reset(); model_shell_set("ch1.vdiv=2 gen.freq=1000", collect);
    CHECKF(n_out == 2 && strcmp(out[1], "OK gen.freq=1000 Hz") == 0, "%s", out[1]);

    /* still all or nothing: a bad pair in a cross-instrument request
     * applies none, deferred or live */
    fresh(1);
    current_mode = MODE_MULTIMETER;
    sh_reset(); model_shell_set("ch1.vdiv=5 gen.freq=3000 ch1.coupling=2", collect);
    CHECKF(n_out == 1 && starts(0, "INVALID ch1.coupling=2") && strstr(out[0], "nothing applied"),
           "%s", out[0]);
    CHECK(prop_get(P(CH1_VDIV)) == 3 && prop_get(P(GEN_FREQ)) != 3000 && g_log[0] == '\0' && n_sent == 0);
    model_result_t r;
    prop_pair_t pp[2] = { pr(PROP_ID_CH1_VDIV, 5), pr(PROP_ID_SYS_AUTOOFF, 1) };
    CHECK(prop_request(pp, 2, ORIGIN_SHELL, 600, &r) == PS_REFUSED && r.failed == 1);
    CHECK(prop_get(P(CH1_VDIV)) == 3 && g_log[0] == '\0');

    /* stop at a failure: the stored pair before it stays stored (no roll
     * back, as for a live one) and its line still says so; the note is the
     * failing pair's, on the failing line */
    g_fail = true;
    sh_reset(); model_shell_set("ch1.vdiv=7 ch1.coupling=AC", collect);
    CHECKF(n_out == 2 && starts(0, "OK ch1.vdiv=7") && ends(0, " ; stored: scope FE off") &&
           starts(1, "NOT_SET ch1.coupling (relay readback failed)"), "%s | %s", out[0], out[1]);
    model_result_t rr;
    prop_pair_t pf[3] = { pr(PROP_ID_CH2_VDIV, 2), pr(PROP_ID_GEN_FREQ, 1200), pr(PROP_ID_CH1_COUPLING, 1) };
    CHECK(prop_request(pf, 3, ORIGIN_SHELL, 600, &rr) == PS_NOT_SET && rr.failed == 2 && rr.applied == 2 &&
          rr.deferred == 1u && rr.note_from == 2);
    CHECK(prop_get(P(CH1_VDIV)) == 7 && prop_get(P(CH1_COUPLING)) == 0);
    g_fail = false;

    /* back on the scope screen the next set is live again */
    current_mode = MODE_OSCILLOSCOPE;
    g_log[0] = '\0';
    sh_reset(); model_shell_set("ch1.vdiv 7", collect);
    CHECKF(n_out == 1 && strstr(out[0], "stored") == NULL && strcmp(g_log, "vdiv(0,7);") == 0,
           "%s %s", out[0], g_log);
}

/* B1's mode switch on the property: `set sys.instrument meter` and `set
 * sys.mode ...` run the op the long mode keys run (model_hw_fw.c op_mode ->
 * input_mode_switch), and answer when it is made. Self-cal holds it, as the
 * router's lock holds the long keys. */
static void test_mode_switch(void)
{
    fresh(1);
    sh_reset(); model_shell_set("sys.instrument meter", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK sys.instrument=meter ; posted") == 0, "%s", out[0]);
    CHECKF(strcmp(g_log, "mode(1);") == 0 && current_mode == MODE_MULTIMETER, "%s", g_log);
    g_log[0] = '\0';
    sh_reset(); model_shell_set("sys.mode home", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK sys.mode=home ; posted") == 0, "%s", out[0]);
    CHECK(strcmp(g_log, "mode(5);") == 0 && prop_get(P(SYS_INSTRUMENT)) == 4);
    g_log[0] = '\0';
    sh_reset(); model_shell_set("sys.instrument none", collect);
    CHECKF(n_out == 1 && starts(0, "REFUSED sys.instrument (not an instrument)"), "%s", out[0]);
    CHECK(g_log[0] == '\0' && current_mode == MODE_HOME);
    /* the long keys' origin goes the same way (ui_router.c's globals) */
    prop_note_t n;
    CHECK(prop_set_local(P(SYS_MODE), MODE_OSCILLOSCOPE, ORIGIN_KEY, &n) == PS_OK &&
          strcmp(g_log, "mode(0);") == 0 && current_mode == MODE_OSCILLOSCOPE);
    /* self-cal running: BUSY, nothing switched */
    g_log[0] = '\0';
    g_busy = true;
    sh_reset(); model_shell_set("sys.instrument gen", collect);
    CHECKF(n_out == 1 && starts(0, "BUSY sys.instrument (self-cal running)"), "%s", out[0]);
    CHECK(g_log[0] == '\0' && current_mode == MODE_OSCILLOSCOPE);
    g_busy = false;
    CHECK(model_foreign_sets == 0);
}

/* Timebase, roll and trigger behave like chN.vdiv: stored while the scope
 * front end is not live (the meter), said so on the line, and re-sent from
 * the state on scope entry (model_scope_reapply, what model_hw_fw.c runs
 * once the scope's posture is back): reg 0x01 as the roll code with roll on
 * or the timebase without (never both), then reg 0x06 and reg 0x08. */
static void test_scope_regs_stored(void)
{
    fresh(1);
    current_mode = MODE_MULTIMETER;
    sh_reset(); model_shell_set("tb.code=5 trig.level=30 trig.source=CH2", collect);
    CHECKF(n_out == 3 && starts(0, "OK tb.code=5") && ends(0, " ; stored: scope FE off") &&
           strcmp(out[1], "OK trig.level=30 px ; stored: scope FE off") == 0 &&
           strcmp(out[2], "OK trig.source=CH2 ; stored: scope FE off") == 0,
           "%s | %s | %s", out[0], out[1], out[2]);
    CHECKF(strcmp(g_log, "tb-stored(5);lvl-stored(30);src-stored(1);") == 0, "%s", g_log);
    const scope_state_t *ss = scope_state_get();
    CHECK(ss->timebase_idx == 5 && ss->trigger.level == 30 && ss->trigger.source == TRIG_SRC_CH2);

    /* scope entry: every stored register from the state, no roll write */
    current_mode = MODE_OSCILLOSCOPE;
    g_log[0] = '\0';
    CHECK(model_scope_reapply(NULL));
    CHECKF(strcmp(g_log, "tb(5);src(1);lvl(30);") == 0, "%s", g_log);

    /* roll on in the meter: stored; on entry the roll code, not the timebase */
    current_mode = MODE_MULTIMETER;
    g_log[0] = '\0';
    sh_reset(); model_shell_set("tb.roll on", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK tb.roll=on ; stored: scope FE off") == 0, "%s", out[0]);
    CHECK(ss->roll && strcmp(g_log, "roll-stored(1);") == 0);
    current_mode = MODE_OSCILLOSCOPE;
    g_log[0] = '\0';
    CHECK(model_scope_reapply(NULL));
    CHECKF(strcmp(g_log, "roll(1,0);src(1);lvl(30);") == 0, "%s", g_log);

    /* live on the scope screen: written at once, no "stored" */
    g_log[0] = '\0';
    sh_reset(); model_shell_set("trig.level -20", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK trig.level=-20 px") == 0 && strcmp(g_log, "lvl(-20);") == 0,
           "%s %s", out[0], g_log);

    /* a refused re-send says so and stops at the refusal: one park tried,
     * not three (the state stays what was set) */
    g_fail = true;
    g_log[0] = '\0';
    n_checkins = 0;
    CHECKF(!model_scope_reapply(tp_checkin) && ss->trigger.level == -20 && strcmp(g_log, "roll(1,0);") == 0 &&
           n_checkins == 0, "%s", g_log);
    g_fail = false;
    /* a check-in between the parks: one park per gap (plan 2.5) */
    g_log[0] = '\0';
    CHECK(model_scope_reapply(tp_checkin) && n_checkins == 2);
    CHECK(model_foreign_sets == 0);
}

/* Relative sets on the shell (model.h prop_parse, plan 2.8): "+=N"/"-=N"
 * step every type; a bare number is absolute on a property that can hold a
 * negative value ("-20" is -20, "+20" is 20), and "+N"/"-N" step only where
 * no value is negative (the plan's "+N/-N (step)"). describe says which. */
static void test_shell_steps(void)
{
    fresh(1);
    sh_reset(); model_shell_set("ch1.pos 50", collect);
    CHECK(prop_get(P(CH1_POS)) == 50);
    sh_reset(); model_shell_set("ch1.pos +20", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK ch1.pos=20") == 0, "%s", out[0]);
    sh_reset(); model_shell_set("ch1.pos -20", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK ch1.pos=-20") == 0, "%s", out[0]);
    sh_reset(); model_shell_set("ch1.pos +=30", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK ch1.pos=10") == 0, "%s", out[0]);
    sh_reset(); model_shell_set("ch1.pos -=15", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK ch1.pos=-5") == 0, "%s", out[0]);
    sh_reset(); model_shell_set("ch1.pos=+=5 trig.level=-=10", collect);
    CHECKF(n_out == 2 && strcmp(out[0], "OK ch1.pos=0") == 0 && strcmp(out[1], "OK trig.level=-10 px") == 0,
           "%s | %s", out[0], out[1]);
    /* unsigned: +N / -N step, as += / -= */
    sh_reset(); model_shell_set("gen.freq 1000", collect);
    sh_reset(); model_shell_set("gen.freq -100", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK gen.freq=900 Hz") == 0, "%s", out[0]);
    sh_reset(); model_shell_set("gen.freq +=50", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK gen.freq=950 Hz") == 0, "%s", out[0]);
    /* describe names the form */
    bool signed_line = false, unsigned_line = false;
    sh_reset(); model_shell_describe("ch1.pos", collect);
    for (unsigned i = 0; i < n_out && i < 64; i++)
        if (strcmp(out[i], "  steps:   +=N / -=N (a bare -N or +N is the value itself)") == 0) signed_line = true;
    sh_reset(); model_shell_describe("gen.freq", collect);
    for (unsigned i = 0; i < n_out && i < 64; i++)
        if (strcmp(out[i], "  steps:   +=N / -=N, or +N / -N") == 0) unsigned_line = true;
    CHECK(signed_line && unsigned_line);
    sh_reset(); model_shell_describe("ch1.meas", collect);
    for (unsigned i = 0; i < n_out && i < 64; i++) CHECK(strstr(out[i], "steps:") == NULL);
}

/* The redraw request carries the groups a request changed, so the port can
 * leave a screen alone that shows none of them (the screens' groups;
 * test_screen_router checks the screens' side). A stored set of another
 * instrument changes only that instrument's group. */
#define GB(g) ((uint16_t)(1u << (g)))
static void test_changed_groups(void)
{
    fresh(1);
    n_changed = 0;
    sh_reset(); model_shell_set("meter.func ohm", collect);        /* stored on the scope */
    CHECKF(n_changed == 1 && last_changed == GB(PG_METER), "%u 0x%x", n_changed, last_changed);
    sh_reset(); model_shell_set("meter.func=dcv ch1.vdiv=5", collect);
    CHECK(n_changed == 2 && last_changed == (GB(PG_METER) | GB(PG_CH1)));
    sh_reset(); model_shell_set("ch1.enabled off", collect);        /* moves ui.ach too: cross-group */
    CHECKF(n_changed == 3 && (last_changed & GB(PG_CH1)), "0x%x", last_changed);
    sh_reset(); model_shell_set("tb.roll on", collect);             /* tb and view (model_touch) */
    CHECK(n_changed == 4 && last_changed == (GB(PG_TB) | GB(PG_VIEW)));
    sh_reset(); model_shell_set("ch1.vdiv 5", collect);             /* no change: no request */
    CHECK(n_changed == 4);
    /* a key-origin set never asks (the key handler paints) */
    prop_note_t n;
    CHECK(prop_set_local(P(GEN_FREQ), 4321, ORIGIN_KEY, &n) == PS_OK);
    sh_reset(); model_shell_set("gen.amp 2.0", collect);           /* the key's group is not carried over */
    CHECK(n_changed == 5 && last_changed == GB(PG_GEN));
}

/* The requests that replace the retired state commands (docs/shell_profiles.md
 * has the table): the orders that make one register write, the values in
 * the property's unit, and the replies a script meets when the input task
 * cannot take the request. */
static void test_retired_replacements(void)
{
    scope_state_t *ss = scope_state_get();
    fresh(1);
    /* `fpga scope timebase <code>` left roll: the code first (stored while
     * rolling), then roll off: one write of reg 0x01 */
    ss->roll = true;
    sh_reset(); model_shell_set("tb.code=3 tb.roll=off", collect);
    CHECKF(n_out == 2 && starts(0, "OK tb.code=3") && strcmp(out[1], "OK tb.roll=off") == 0,
           "%s | %s", out[0], out[1]);
    CHECKF(strcmp(g_log, "roll(0,0);") == 0 && !ss->roll && ss->timebase_idx == 3, "%s", g_log);
    /* `fpga roll <step>`: the step first (stored while not rolling), then
     * roll on: one write */
    g_log[0] = '\0';
    sh_reset(); model_shell_set("tb.rollstep=3 tb.roll=on", collect);
    CHECKF(n_out == 2 && strcmp(g_log, "roll(1,3);") == 0 && ss->roll && ss->roll_step == 3, "%s", g_log);
    /* the step in force again re-enters roll (what `fpga roll code` asks for) */
    g_log[0] = '\0';
    sh_reset(); model_shell_set("tb.rollstep 3", collect);
    CHECKF(n_out == 1 && strcmp(g_log, "roll(1,3);") == 0, "%s", g_log);
    /* `fpga roll off` out of roll writes nothing */
    sh_reset(); model_shell_set("tb.roll off", collect);
    g_log[0] = '\0';
    sh_reset(); model_shell_set("tb.roll off", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK tb.roll=off") == 0 && g_log[0] == '\0', "%s %s", out[0], g_log);

    /* `mode meter <func> <layout>`: the function first (stored on another
     * screen), then the entry that applies it: one function change */
    g_log[0] = '\0';
    sh_reset(); model_shell_set("meter.func=3 meter.layout=2 sys.mode=meter", collect);
    CHECKF(n_out == 3 && starts(0, "OK meter.func=dca ; stored: meter FE off") &&
           starts(1, "OK meter.layout=") && strcmp(out[2], "OK sys.mode=meter ; posted") == 0,
           "%s | %s | %s", out[0], out[1], out[2]);
    CHECKF(strcmp(g_log, "meter-stored(3);mode(1);") == 0 && current_mode == MODE_MULTIMETER &&
           meter_submode == 3 && meter_layout == 2, "%s", g_log);
    sh_reset(); model_shell_set("sys.mode scope", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK sys.mode=scope ; posted") == 0, "%s", out[0]);

    /* `fpga scope softtrig toggle`, `graticule toggle`: a step on a bool */
    const int32_t soft = prop_get(P(TRIG_SOFT));
    sh_reset(); model_shell_set("trig.soft +=1", collect);
    CHECKF(n_out == 1 && prop_get(P(TRIG_SOFT)) == !soft, "%s", out[0]);
    sh_reset(); model_shell_set("trig.soft +=1", collect);
    CHECK(prop_get(P(TRIG_SOFT)) == soft);
    /* `fpga scope single`: single again re-arms */
    sh_reset(); model_shell_set("trig.mode single", collect);
    sh_reset(); model_shell_set("trig.mode single", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK trig.mode=Single ; Await Trigger...") == 0, "%s", out[0]);
    /* `siggen amp 15` was tenths of a volt: gen.amp is in volts, and 15 is
     * past its range (said, not applied as 1.5 V) */
    sh_reset(); model_shell_set("gen.amp 1.5", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "OK gen.amp=1.5 V") == 0, "%s", out[0]);
    sh_reset(); model_shell_set("gen.amp 15", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "CLAMPED gen.amp=3.0 V") == 0, "%s", out[0]);
    /* `fpga scope timebase` took hex: tb.code is a decimal number (or its label) */
    sh_reset(); model_shell_set("tb.code 0x0A", collect);
    CHECKF(n_out == 1 && starts(0, "INVALID tb.code=0x0A (bad value"), "%s", out[0]);
    sh_reset(); model_shell_set("tb.code 10", collect);
    CHECKF(n_out == 1 && starts(0, "OK tb.code=10") && ss->timebase_idx == 10, "%s", out[0]);

    /* what a script meets when the request cannot run: nothing applied */
    g_busy = true;
    sh_reset(); model_shell_set("ch1.vdiv 7", collect);
    CHECKF(n_out == 1 && starts(0, "BUSY ch1.vdiv (self-cal running)"), "%s", out[0]);
    g_busy = false;
    for (unsigned i = 0; i < MODEL_EXEC_QUEUE_LEN; i++) {
        model_req_t junk;
        memset(&junk, 0, sizeof junk);
        (void)tp_send(&junk);
    }
    responsive = false;
    sh_reset(); model_shell_set("ch1.vdiv 7", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "BUSY (request queue full)") == 0, "%s", out[0]);
    responsive = true;
    fresh(1);
    model_exec_test_reset(1);                              /* the boot logo: the executor is not up */
    sh_reset(); model_shell_set("sys.mode meter", collect);
    CHECKF(n_out == 1 && strcmp(out[0], "BUSY (executor not up yet)") == 0, "%s", out[0]);
    CHECK(prop_get(P(CH1_VDIV)) == 3 && current_mode == MODE_OSCILLOSCOPE);
}

/* Built-in defaults against the live values: `describe` answers for every
 * property, `list changed` / `get changed` show what differs, and the reset
 * report says what was kept. */
static bool any_line(const char *needle)
{
    for (unsigned i = 0; i < n_out && i < 64; i++)
        if (strstr(out[i], needle)) return true;
    return false;
}

static void test_shell_defaults(void)
{
    fresh(1);
    /* every property: a default line, and for a settable one what a reset does */
    for (uint16_t i = 0; i < prop_count(); i++) {
        const prop_desc_t *p = prop_at(i);
        char want[160], val[PROP_TEXT_MAX];
        sh_reset(); model_shell_describe(p->name, collect);
        unsigned defaults = 0, resets = 0;
        for (unsigned k = 0; k < n_out && k < 64; k++) {
            if (strncmp(out[k], "  default: ", 11) == 0 && ends(k, " (built in)")) defaults++;
            if (strncmp(out[k], "  reset:   ", 11) == 0) resets++;
        }
        CHECKF(defaults == 1, "%s: %u default lines", p->name, defaults);
        CHECKF(resets == (prop_is_settable(p) ? 1u : 0u), "%s: %u reset lines", p->name, resets);
        /* the default line carries the canonical text of the table's default */
        prop_format_value(p, prop_default(p), val, sizeof val);
        snprintf(want, sizeof want, "  default: %s", val);
        CHECKF(any_line(want), "%s: no '%s'", p->name, want);
        if (prop_is_settable(p))
            CHECKF(any_line(prop_reset_keeps(p) ? "  reset:   kept (" : "  reset:   back to the default"),
                   "%s", p->name);
    }
    sh_reset(); model_shell_describe("il.gain", collect);
    CHECK(any_line("  reset:   kept (user calibration)"));
    sh_reset(); model_shell_describe("sys.instrument", collect);
    CHECK(any_line("  reset:   kept (screen binding)"));

    /* fresh state: only the screen binding is off its default (the test sits on the scope) */
    sh_reset(); model_shell_list("changed", collect);
    CHECKF(n_out == 2 && starts(0, "sys.instrument ") && strstr(out[0], "(reset keeps it: screen binding)") &&
           starts(1, "1 differ from the built-in defaults; reset settings CONFIRM would put back 0"),
           "%u: %s | %s", n_out, out[0], out[1]);
    sh_reset(); model_shell_list("changed ch1.", collect);
    CHECK(n_out == 1 && starts(0, "nothing matching differs"));
    sh_reset(); model_shell_get("changed", collect);
    CHECK(n_out == 1 && strcmp(out[0], "sys.instrument=scope") == 0);

    /* change three */
    sh_reset(); model_shell_set("ch1.vdiv 4", collect);
    sh_reset(); model_shell_set("gen.amp 1.5", collect);
    sh_reset(); model_shell_set("sys.theme green", collect);
    sh_reset(); model_shell_list("changed", collect);
    CHECKF(n_out == 5 && starts(0, "ch1.vdiv ") && strstr(out[0], "default 3") &&
           starts(1, "gen.amp ") && strstr(out[1], "1.5 V") && strstr(out[1], "default 3.0 V") &&
           starts(2, "sys.instrument ") && starts(3, "sys.theme ") && strstr(out[3], "green") &&
           strstr(out[3], "default blue") &&
           starts(4, "4 differ from the built-in defaults; reset settings CONFIRM would put back 3"),
           "%u: %s | %s | %s", n_out, out[0], out[1], out[4]);
    sh_reset(); model_shell_list("changed gen.*", collect);
    CHECK(n_out == 2 && starts(0, "gen.amp "));
    /* `get changed` is a profile of the differences: every line parses back */
    sh_reset(); model_shell_get("changed", collect);
    CHECK(n_out == 4);
    for (unsigned i = 0; i < n_out && i < 64; i++) {
        const prop_desc_t *p = NULL;
        int32_t v = 0;
        CHECKF(prop_line_parse(out[i], &p, &v) == PS_OK && p && v == prop_get(p) && prop_is_changed(p),
               "line '%s'", out[i]);
    }
    /* the plain list and get are as they were (no marker in the lines scripts read) */
    sh_reset(); model_shell_get("ch1.vdiv", collect);
    CHECK(n_out == 1 && starts(0, "ch1.vdiv=4"));

    /* the reset on the executor, then its report */
    in_exec = true;
    model_reset_report_t rep;
    CHECK(model_reset_to_defaults(NULL, &rep) == PS_OK && rep.changed == 3 && rep.left == 0);
    in_exec = false;
    sh_reset(); model_shell_reset_report(rep.status, rep.changed, rep.left, "saved", collect);
    CHECKF(n_out >= 3 && strcmp(out[0], "OK reset settings: 3 changed, all at the built-in defaults; "
                                        "user settings saved") == 0, "%s", out[0]);
    CHECK(any_line("  kept:") && any_line("il.gain (user calibration)") && any_line("il.knots") &&
          any_line("sys.instrument (screen binding)") && !any_line("view.run"));
    CHECK(any_line("  not touched: calibration"));
    for (unsigned i = 0; i < n_out && i < 64; i++) CHECK(strlen(out[i]) < 128);
    sh_reset(); model_shell_list("changed", collect);
    CHECK(n_out == 2 && starts(0, "sys.instrument "));
    /* the longest answer fits usb_debug_printf's 256-byte buffer with room to spare */
    sh_reset(); model_shell_reset_report(PS_NOT_SET, 255, 255,
                                         "NOT saved (settings storage blocked after a failed write)", collect);
    for (unsigned i = 0; i < n_out && i < 64; i++) CHECKF(strlen(out[i]) < 180, "%u: %s", (unsigned)strlen(out[i]), out[i]);
    sh_reset(); model_shell_reset_report(PS_BUSY, 0, 0, "saved", collect);
    CHECK(n_out == 1 && starts(0, "BUSY reset settings (self-cal running); nothing changed"));
    /* a property an owner refused is named */
    g_fail = true;
    scope_state_get()->ch1.coupling = COUPLING_AC;
    in_exec = true;
    CHECKF(model_reset_to_defaults(NULL, &rep) == PS_NOT_SET && rep.left == 1 &&
           rep.first_left == PROP_ID_CH1_COUPLING, "left %u first 0x%04X", (unsigned)rep.left,
           (unsigned)rep.first_left);
    in_exec = false;
    g_fail = false;
    sh_reset(); model_shell_reset_report(rep.status, rep.changed, rep.left, "saved", collect);
    CHECK(starts(0, "NOT_SET reset settings: 0 changed, NOT all at the built-in defaults; user settings saved"));
    CHECK(strcmp(out[1], "  not at default: ch1.coupling") == 0);
}

/* --dump-shell FILE: the lines the real shell code prints, for the host tool
 * that parses them (scripts/model_config.py --self-test --c-shell FILE, make
 * test-model-config):
 *   GET <tab> value <tab> the `get <prop>` line      every property, after some sets
 *   SET <tab> STATUS <tab> the first line `set` answered   one per status */
static int dump_shell(const char *path)
{
    static const struct { const char *cmd, *status; int knob; } k_sets[] = {
        { "ch1.vdiv 4", "OK", 0 },          { "gen.amp 1.5 V", "OK", 0 },
        { "ch1.coupling AC", "OK", 0 },     { "sys.theme green", "OK", 0 },
        { "ch1.meas Freq,Vp-p", "OK", 0 },  { "trig.level -20", "OK", 0 },
        { "gen.freq 99999", "CLAMPED", 0 }, { "ch1.coupling 2", "INVALID", 0 },
        { "ui.focus 1", "INVALID", 0 },     { "no.such 1", "INVALID", 0 },
        { "sys.instrument none", "REFUSED", 0 },   { "ch2.vdiv 7", "NOT_SET", 1 },
        { "ch1.probe 10X", "BUSY", 2 },     { "ch1.bwlimit on", "TIMEOUT", 3 },
    };
    FILE *f = fopen(path, "w");
    if (!f) { printf("cannot write %s\n", path); return 2; }
    fresh(1);
    for (unsigned i = 0; i < sizeof k_sets / sizeof k_sets[0]; i++) {
        g_fail = (k_sets[i].knob == 1);
        g_busy = (k_sets[i].knob == 2);
        responsive = (k_sets[i].knob != 3);
        sh_reset(); model_shell_set(k_sets[i].cmd, collect);
        fprintf(f, "SET\t%s\t%s\n", k_sets[i].status, n_out ? out[0] : "");
    }
    g_fail = g_busy = false;
    responsive = true;
    for (uint16_t i = 0; i < prop_count(); i++) {
        const prop_desc_t *p = prop_at(i);
        sh_reset(); model_shell_get(p->name, collect);
        fprintf(f, "GET\t%ld\t%s\n", (long)prop_get(p), n_out ? out[0] : "");
    }
    fclose(f);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--dump-shell") == 0) return dump_shell(argv[2]);
    test_not_up();
    test_basic();
    test_order();
    test_all_or_nothing();
    test_stop_at_failure();
    test_unwired();
    test_timeout_withdrawn();
    test_queue_full();
    test_seq_wrap();
    test_context();
    test_threaded_in_progress();
    test_shell_set();
    test_shell_get_roundtrip();
    test_shell_origin();
    test_shell_pair_limits();
    test_bindings_state();
    test_bindings_multi();
    test_mode_switch();
    test_scope_regs_stored();
    test_shell_steps();
    test_changed_groups();
    test_retired_replacements();
    test_mask_one_request();
    test_shell_defaults();
    printf("test_model_exec: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
