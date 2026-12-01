/*
 * OpenScope 2C53T - the Bus instrument sets itself up from the lines: see bus_auto.h.
 */
#include "bus_auto.h"
#include <stdio.h>
#include "model.h"
#include "fpga_bus.h"
#include "bus_setup.h"
#include "ui.h"           /* scope_show_popup */
#include "watchdog.h"     /* health_checkin_self: each measurement waits on the acquisition task */

/* The pair as bus.loN / bus.hiN, in the order that never has lo >= hi on the way (each set re-applies the decoder). */
static bool set_thresholds(unsigned ch, uint8_t lo, uint8_t hi)
{
    const prop_desc_t *pl = ch ? P(BUS_LO2) : P(BUS_LO1), *ph = ch ? P(BUS_HI2) : P(BUS_HI1);
    if (lo >= bus_setup.th_hi[ch])
        return prop_set_local(ph, hi, ORIGIN_KEY, NULL) == PS_OK && prop_set_local(pl, lo, ORIGIN_KEY, NULL) == PS_OK;
    return prop_set_local(pl, lo, ORIGIN_KEY, NULL) == PS_OK && prop_set_local(ph, hi, ORIGIN_KEY, NULL) == PS_OK;
}

static bool thresholds_default(unsigned ch)
{
    return bus_setup.th_lo[ch] == FPGA_BUS_RST_TH_LO && bus_setup.th_hi[ch] == FPGA_BUS_RST_TH_HI;
}

static const char *wire_name(uint8_t w)
{
    return w == BUS_WIRE_CANH ? "CAN-H" : w == BUS_WIRE_CANL ? "CAN-L" : "no CAN wire found";
}

bool bus_auto(bool all, char *msg, size_t n)
{
    int k = 0;
    bool ok = true, found_changed = false, levels_new = false;
    msg[0] = '\0';
    const uint8_t unmeasured = bus_setup.unmeasured;
    bus_setup.unmeasured = 0u;                /* tried now, whatever comes of it: no retry on every pass */
#define SAY(...) do { if ((size_t)k < n) k += snprintf(msg + k, n - (size_t)k, __VA_ARGS__); } while (0)
    for (uint8_t ch = 0; ch < BUS_PROBES; ch++) {
        const uint8_t line = bus_setup.line[ch];
        if (line == BUS_LINE_OFF) continue;
        const bool changed = (unmeasured & (1u << ch)) != 0u;
        const bool set_th = all || changed || thresholds_default(ch);   /* else the user's own thresholds stay */
        const bool known = (bus_setup.levels_known & (1u << ch)) != 0u;
        if (set_th || !known) {
            bus_level_t lv;
            const char *why = "";
            const bool lv_ok = fpga_bus_level(ch, &lv, &why);
            health_checkin_self();
            if (lv_ok) {                           /* the levels first: the thresholds' apply builds on them (differential) */
                bus_setup.level_idle[ch] = lv.idle; bus_setup.level_other[ch] = lv.other;
                bus_setup.levels_known |= (uint8_t)(1u << ch);
                if (!set_th) levels_new = true;    /* no threshold set to apply them: applied below */
            }
            if (!lv_ok) { SAY(" CH%u levels NOT measured", ch + 1u); ok = false; continue; }
            if (set_th) {
                if (set_thresholds(ch, lv.th_lo, lv.th_hi)) SAY(" CH%u %u..%u", ch + 1u, lv.th_lo, lv.th_hi);
                else { SAY(" CH%u thresholds NOT set", ch + 1u); ok = false; continue; }
            }
        }
        if (!bus_setup_line_can(line) || (!all && bus_setup.found[ch] != BUS_WIRE_UNKNOWN)) continue;
        fpga_bus_probe_t pr;
        const char *why = "";
        const bool pr_ok = fpga_bus_can_probe(ch, bus_setup.rate, bus_setup.th_lo[ch], bus_setup.th_hi[ch], &pr, &why);
        health_checkin_self();
        if (!pr_ok) {
            SAY(" CH%u wire NOT tried", ch + 1u); ok = false; continue;
        }
        const uint8_t w = (uint8_t)bus_wire_from_decode(pr.clean[0], pr.clean[1]);
        if (w != bus_setup.found[ch]) { bus_setup.found[ch] = w; found_changed = true; }
        SAY(" CH%u %s", ch + 1u, wire_name(w));
        if (bus_setup_wire_conflict(&bus_setup, ch)) SAY(" (set %s: swapped?)", line == BUS_LINE_CANL ? "CAN-L" : "CAN-H");
    }
    if (bus_setup.found[0] != BUS_WIRE_UNKNOWN && bus_setup.found[0] == bus_setup.found[1] &&
        bus_setup_line_can(bus_setup.line[0]) && bus_setup_line_can(bus_setup.line[1]))
        SAY(" (both on %s?)", wire_name(bus_setup.found[0]));
    if (found_changed || levels_new) {         /* the decoder follows the wire found and the levels (bus_setup_cfg) */
        model_touch(PG_BUS);
        if (!model_bus_apply()) ok = false;
    }
#undef SAY
    return ok;
}

void bus_auto_service(void)
{
    if (bus_setup.unmeasured == 0u || !fpga_bus_attached()) return;
    (void)input_bus_core_switch();            /* a probe on another family's bus: its core first */
    char msg[96];
    (void)bus_auto(false, msg, sizeof msg);
    if (!msg[0]) return;
    char pop[104];
    snprintf(pop, sizeof pop, "Bus:%s", msg);
    scope_show_popup(pop);
}
