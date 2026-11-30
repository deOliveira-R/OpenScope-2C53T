/*
 * OpenScope 2C53T - the executor (model_exec.h): request queue, drain on the
 * input task, seq-tagged result slots, withdrawal on timeout.
 *
 * No FreeRTOS here: everything outside this file is model_exec_port_t.
 */
#include "model_exec.h"

#include <string.h>

static const model_exec_port_t *g_port;
static volatile bool g_ready;

/* Caller side. One waiting caller at a time (the shell task runs one command
 * at a time); posts use seq 0 and touch none of this. */
static uint32_t g_next_seq = 1u;
/* Every request with seq <= this (modular) was given up by its caller. */
static volatile uint32_t g_withdrawn_upto;
/* Executor side: the request being applied (written before it looks at the
 * withdrawal; model_exec.h WITHDRAWAL). */
static volatile uint32_t g_started_seq;

/* Results: slot seq % N, tagged with seq (written last). */
static volatile model_result_t g_slot[MODEL_EXEC_QUEUE_LEN];

/* The drain's working copies: static, so the input task's stack carries no
 * request (72 B) or note. Executor only. */
static model_req_t    g_cur;
static model_result_t g_res;
static prop_note_t    g_note;

static model_exec_stats_t g_stats;
volatile uint32_t model_foreign_sets;

/* ═══ helpers ════════════════════════════════════════════════════════ */

static void note_set(prop_note_t *n, const char *t)
{
    size_t i = 0;
    for (; t && t[i] && i + 1 < sizeof n->text; i++) n->text[i] = t[i];
    n->text[i] = '\0';
}

static bool withdrawn(uint32_t seq)
{
    return (int32_t)(seq - g_withdrawn_upto) <= 0;
}

static const char *unwired_id(uint16_t id)
{
    return (g_port && g_port->unwired) ? g_port->unwired(id) : NULL;
}

const char *prop_unwired_reason(const prop_desc_t *p)
{
    return p ? unwired_id(p->id) : NULL;
}

/* Validation both sides share: the model's all-or-nothing check, then the
 * not-wired list. PS_OK or the status, with *failed and the note set. */
static prop_status_t check_pairs(const prop_pair_t *pairs, uint8_t n, uint8_t *failed,
                                 prop_note_t *note)
{
    prop_status_t s = prop_validate_pairs(pairs, n, failed);
    if (s != PS_OK) {
        if (n > MODEL_MAX_PAIRS)             note_set(note, "more than 8 pairs");
        else if (*failed >= n)               note_set(note, "more than 4 HW pairs"); /* split the set */
        else                                 note_set(note, "read only/out of range");
        return s;
    }
    for (uint8_t i = 0; i < n; i++) {
        const char *why = unwired_id(pairs[i].id);
        if (why) { *failed = i; note_set(note, why); return PS_REFUSED; }
    }
    *failed = n;
    return PS_OK;
}

static void slot_publish(uint32_t seq, const model_result_t *r)
{
    volatile model_result_t *s = &g_slot[seq % MODEL_EXEC_QUEUE_LEN];
    s->seq = 0u;                              /* invalid while it is being written */
    s->status = r->status;
    s->failed = r->failed;
    s->applied = r->applied;
    s->in_progress = false;
    s->deferred = r->deferred;
    s->note_from = r->note_from;
    for (size_t i = 0; i < sizeof r->note.text; i++) s->note.text[i] = r->note.text[i];
    s->seq = seq;                             /* the tag last */
}

static bool slot_take(uint32_t seq, model_result_t *out)
{
    volatile model_result_t *s = &g_slot[seq % MODEL_EXEC_QUEUE_LEN];
    if (s->seq != seq) return false;
    out->status = s->status;
    out->failed = s->failed;
    out->applied = s->applied;
    out->in_progress = false;
    out->deferred = s->deferred;
    out->note_from = s->note_from;
    for (size_t i = 0; i < sizeof out->note.text; i++) out->note.text[i] = s->note.text[i];
    out->note.text[sizeof out->note.text - 1] = '\0';
    if (s->seq != seq) return false;          /* rewritten while copying */
    out->seq = seq;
    return true;
}

/* ═══ setup ══════════════════════════════════════════════════════════ */

void model_exec_init(const model_exec_port_t *port)
{
    g_port = port;
    g_ready = (port && port->send && port->receive);
}

bool model_exec_ready(void) { return g_ready; }

void model_exec_stats(model_exec_stats_t *out)
{
    if (out) *out = g_stats;
}

void model_exec_check_context(void)
{
    if (g_port && g_port->on_executor && !g_port->on_executor()) model_foreign_sets++;
}

#ifdef MODEL_EXEC_TEST
void model_exec_test_reset(uint32_t first_seq)
{
    g_port = NULL;
    g_ready = false;
    if (first_seq == 0u) first_seq = 1u;
    g_next_seq = first_seq;
    g_withdrawn_upto = first_seq - 1u;
    g_started_seq = 0u;
    for (unsigned i = 0; i < MODEL_EXEC_QUEUE_LEN; i++) g_slot[i].seq = 0u;
    memset(&g_stats, 0, sizeof g_stats);
    model_foreign_sets = 0u;
}
#endif

/* ═══ caller side ════════════════════════════════════════════════════ */

uint32_t prop_request_timeout(const prop_pair_t *pairs, uint8_t n)
{
    uint32_t t = MODEL_EXEC_TIMEOUT_MS;
    for (uint8_t i = 0; pairs && i < n; i++) {
        if (pairs[i].id == PROP_ID_SYS_MODE || pairs[i].id == PROP_ID_SYS_INSTRUMENT) return MODEL_EXEC_POSTURE_TIMEOUT_MS;
        const prop_desc_t *p = prop_by_id(pairs[i].id);
        if (p && (p->flags & PF_HW)) t = MODEL_EXEC_HW_TIMEOUT_MS;
    }
    return t;
}

prop_status_t prop_request(const prop_pair_t *pairs, uint8_t n, uint8_t origin,
                           uint32_t timeout_ms, model_result_t *out)
{
    model_result_t dummy;
    if (!out) out = &dummy;
    memset(out, 0, sizeof *out);
    out->failed = n;

    if (!g_ready) {
        note_set(&out->note, "executor not up yet");
        return (prop_status_t)(out->status = PS_BUSY);
    }
    if (g_port->on_executor && g_port->on_executor()) {
        /* Waiting here would wait for ourselves. */
        note_set(&out->note, "called on the executor");
        return (prop_status_t)(out->status = PS_BUSY);
    }
    prop_status_t s = check_pairs(pairs, n, &out->failed, &out->note);
    if (s != PS_OK) return (prop_status_t)(out->status = (uint8_t)s);

    model_req_t req;
    memset(&req, 0, sizeof req);
    uint32_t seq = g_next_seq++;
    if (seq == 0u) seq = g_next_seq++;        /* 0 means "posted" */
    req.seq = seq;
    req.n = n;
    req.origin = origin;
    for (uint8_t i = 0; i < n; i++) req.pairs[i] = pairs[i];

    if (!g_port->send(&req)) {
        g_stats.full++;
        note_set(&out->note, "request queue full");
        return (prop_status_t)(out->status = PS_BUSY);
    }
    g_stats.requests++;
    if (g_port->wake) g_port->wake();

    for (uint32_t waited = 0;; waited += MODEL_EXEC_POLL_MS) {
        if (slot_take(seq, out)) return (prop_status_t)out->status;
        if (waited >= timeout_ms) break;
        if (g_port->sleep_ms) g_port->sleep_ms(MODEL_EXEC_POLL_MS);
    }

    /* Give it up: withdrawal first, then look at the start (model_exec.h). */
    g_withdrawn_upto = seq;
    if (slot_take(seq, out)) return (prop_status_t)out->status;   /* answered just now */
    g_stats.timeouts++;
    out->seq = seq;
    out->in_progress = (g_started_seq == seq);
    out->failed = n;
    out->applied = 0;
    note_set(&out->note, out->in_progress ? "in progress" : "withdrawn");
    return (prop_status_t)(out->status = PS_TIMEOUT);
}

bool prop_post(uint16_t id, int32_t value, uint8_t origin)
{
    if (!g_ready) return false;
    model_req_t req;
    memset(&req, 0, sizeof req);
    req.seq = 0u;
    req.n = 1u;
    req.origin = origin;
    req.pairs[0].id = id;
    req.pairs[0].value = value;
    if (!g_port->send(&req)) { g_stats.full++; return false; }
    g_stats.posts++;
    if (g_port->wake) g_port->wake();
    return true;
}

/* ═══ executor side ══════════════════════════════════════════════════ */

static void run(const model_req_t *r, model_result_t *res)
{
    memset(res, 0, sizeof *res);
    res->failed = r->n;
    res->note_from = r->n;
    prop_status_t s = check_pairs(r->pairs, r->n, &res->failed, &res->note);
    if (s != PS_OK) { res->status = (uint8_t)s; return; }

    (void)model_touched_take();                           /* what this request changes, only */
    prop_status_t worst = PS_OK;
    uint8_t i, staged_at = r->n;
    /* The pairs of one request are one batch: a posted setter stages its
     * value and the batch's end posts once (mask.tolv + mask.tolh: one
     * request to the acquisition task). */
    model_batch_begin();
    for (i = 0; i < r->n; i++) {
        const prop_desc_t *p = prop_by_id(r->pairs[i].id);
        if (i && g_port->checkin) g_port->checkin();      /* one apply per check-in gap */
        s = prop_set_local(p, r->pairs[i].value, r->origin, &g_note);
        if (s != PS_OK && s != PS_CLAMPED) break;
        if (model_prop_batches(p)) staged_at = i;
        if (s == PS_CLAMPED) worst = PS_CLAMPED;
        /* Stored, not applied live: its own line says so (the shell), and
         * its reason never becomes the note of a later live pair's line. */
        if (prop_last_deferred()) { res->deferred |= (uint8_t)(1u << i); continue; }
        if (g_note.text[0]) { res->note = g_note; res->note_from = i; }
    }
    {
        /* What was staged goes out now (also when a later pair failed). A
         * refused post is the failure of the last pair that staged. */
        prop_note_t cn;
        const prop_status_t cs = model_batch_end(&cn);
        if (i == r->n && cs != PS_OK && staged_at < r->n) { s = cs; i = staged_at; g_note = cn; }
    }
    if (i < r->n) {
        res->status = (uint8_t)s;
        res->failed = i;
        res->applied = i;
        res->note = g_note;                               /* the failing pair's note only */
        res->note_from = i;
    } else {
        res->status = (uint8_t)worst;
        res->failed = r->n;
        res->applied = r->n;
    }
    /* One redraw per request, with the groups it changed: the port posts
     * it only if the screen shows one of them, so a stored set of another
     * instrument (meter.func on the scope) repaints nothing. */
    const uint16_t touched = model_touched_take();
    if (r->origin != ORIGIN_KEY && touched && g_port->changed) g_port->changed(touched);
}

unsigned model_exec_drain(void)
{
    if (!g_ready) return 0;
    if (g_port->on_executor && !g_port->on_executor()) model_foreign_sets++;
    if (g_port->service) g_port->service();
    unsigned taken = 0;
    /* Bounded: the queue holds MODEL_EXEC_QUEUE_LEN, and a caller waits for
     * each answer, so twice that is more than one pass can be owed. */
    while (taken < 2u * MODEL_EXEC_QUEUE_LEN && g_port->receive(&g_cur)) {
        taken++;
        if (g_cur.seq) {
            g_started_seq = g_cur.seq;                     /* start, then look */
            if (withdrawn(g_cur.seq)) { g_stats.withdrawn++; continue; }
        }
        run(&g_cur, &g_res);
        g_stats.applied++;
        if (g_cur.seq) slot_publish(g_cur.seq, &g_res);
        if (g_port->checkin) g_port->checkin();
    }
    return taken;
}
