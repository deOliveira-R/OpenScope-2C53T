/*
 * OpenScope 2C53T - the Bus instrument's properties (bus.*)
 *
 * dsp/bus_setup.c is the owner: bus_setup holds what each probe is on, the rate, the UART frame, the SPI mode, the
 * thresholds and run, and says which decoder they make. Every setter stores and then hands the whole set to the
 * bus core when the Bus posture is in (the op bus_apply, model_hw_fw.c); otherwise the value waits for Bus entry,
 * which applies it (model_bus_apply). A boot load only stores: the bus core is never in at boot.
 *
 * Each value is checked on its own range here; whether the set makes a decoder (CAN on one probe and a UART on the
 * other does not) is the apply's question, so a profile or a snapshot loading in table order never has a value
 * refused for one that has not landed yet. A set that makes no decoder is stored, the decoder stops, and the note
 * says why.
 */
#define MODEL_INTERNAL
#include "model.h"
#include "bus_setup.h"
#include "can_catalog.h"

#define HW model_hw()

_Static_assert(BUS_LINE_COUNT == 11, "bus.ch1 / bus.ch2 0..10 (model_table.h)");
_Static_assert(BUS_RATE_MIN == 100u && BUS_RATE_MAX == 3000000u && BUS_RATE_DEFAULT == 500000u,
               "bus.rate range and default (model_table.h)");
_Static_assert(BUS_BITS_MIN == 7u && BUS_BITS_MAX == 8u, "bus.bits 7..8, default 8 (model_table.h)");
_Static_assert(BUS_SPI_MODES == 4u, "bus.spimode 0..3 (model_table.h)");
_Static_assert(BUS_PARITY_NONE == 0 && BUS_PARITY_EVEN == 2, "bus.parity none/odd/even (model_table.h)");
_Static_assert(FPGA_BUS_RST_TH_LO == 96u && FPGA_BUS_RST_TH_HI == 160u,
               "bus.loN / bus.hiN defaults = the bus core's reset thresholds (model_table.h)");

const char *const lbl_bus_line[BUS_LINE_COUNT] = { "off", "canl", "canh", "uart", "kline", "sck", "sdata", "scl", "sda", "can", "lin" };
const char *const lbl_bus_parity[BUS_PARITY_EVEN + 1] = { "none", "odd", "even" };
const char *const lbl_bus_merr[BUS_MERR_COUNT] = { "any", "clean", "error", "stuff", "crc", "form", "ack" };
const char *const lbl_bus_capture[BUS_CAPTURE_COUNT] = { "run", "single", "stop" };
const char *const lbl_bus_view[BUS_VIEW_COUNT] = { "trace", "ids", "edges", "signals" };

_Static_assert(BUS_VIEW_COUNT == 4, "bus.view 0..3 (model_table.h)");

const char *const lbl_bus_base[BUS_BASE_COUNT] = { "off", "learn", "compare" };
_Static_assert(BUS_BASE_COUNT == 3, "bus.base 0..2 (model_table.h)");

_Static_assert(BUS_CAPTURE_COUNT == 3, "bus.capture 0..2 (model_table.h)");

_Static_assert(BUS_MERR_COUNT == 7, "bus.merr 0..6 (model_table.h)");
_Static_assert(CAN_KEY_MAX == 1073741823u, "bus.mid 0..CAN_KEY_MAX (model_table.h)");

/* After a store: the whole set into the bus core when Bus is in. The core not taking it puts the old value back. */
static prop_status_t applied(const prop_desc_t *p, int32_t old, uint8_t origin, prop_note_t *note)
{
    if (origin != ORIGIN_BOOT && HW->bus_apply && !HW->bus_apply()) {
        p->store(p, old);
        model_note(note, "bus core: NOT set");
        return PS_NOT_SET;
    }
    bus_cfg_t c;
    const char *why = "";
    if (bus_setup.run && !bus_setup_cfg(&bus_setup, &c, &why)) model_note(note, why);   /* stored; no decoder */
    return PS_OK;
}

#define BUS_SETTER(x)                                                                         \
    prop_status_t x##_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note) \
    {                                                                                         \
        const int32_t old = x##_get(p);                                                       \
        x##_store(p, v);                                                                      \
        return applied(p, old, origin, note);                                                 \
    }

int32_t bus_line_get(const prop_desc_t *p) { return bus_setup.line[p->arg]; }
/* A probe on another line: what was measured of it no longer holds (bus_auto_service measures it again in Bus). */
void bus_line_store(const prop_desc_t *p, int32_t v)
{
    if (bus_setup.line[p->arg] == (uint8_t)v) return;
    bus_setup.line[p->arg] = (uint8_t)v;
    bus_setup.found[p->arg] = BUS_WIRE_UNKNOWN;
    bus_setup.levels_known &= (uint8_t)~(1u << p->arg);
    bus_setup.offscale &= (uint8_t)~(1u << p->arg);
    bus_setup.unmeasured |= (uint8_t)(1u << p->arg);
}
BUS_SETTER(bus_line)

int32_t bus_rate_get(const prop_desc_t *p) { (void)p; return (int32_t)bus_setup.rate; }
void    bus_rate_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.rate = (uint32_t)v; }
BUS_SETTER(bus_rate)

int32_t bus_parity_get(const prop_desc_t *p) { (void)p; return bus_setup.parity; }
void    bus_parity_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.parity = (uint8_t)v; }
BUS_SETTER(bus_parity)

int32_t bus_bits_get(const prop_desc_t *p) { (void)p; return bus_setup.bits; }
void    bus_bits_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.bits = (uint8_t)v; }
BUS_SETTER(bus_bits)

int32_t bus_spimode_get(const prop_desc_t *p) { (void)p; return bus_setup.spi_mode; }
void    bus_spimode_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.spi_mode = (uint8_t)v; }
BUS_SETTER(bus_spimode)

int32_t bus_spilsb_get(const prop_desc_t *p) { (void)p; return bus_setup.spi_lsb ? 1 : 0; }
void    bus_spilsb_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.spi_lsb = v != 0; }
BUS_SETTER(bus_spilsb)

int32_t bus_thlo_get(const prop_desc_t *p) { return bus_setup.th_lo[p->arg]; }
/* a threshold written (a measurement's or by hand) is a code on the front end Bus holds: taken there (bus_setup_taken) */
void    bus_thlo_store(const prop_desc_t *p, int32_t v) { bus_setup.th_lo[p->arg] = (uint8_t)v; bus_setup_taken(&bus_setup, (uint8_t)p->arg); }
BUS_SETTER(bus_thlo)

int32_t bus_thhi_get(const prop_desc_t *p) { return bus_setup.th_hi[p->arg]; }
void    bus_thhi_store(const prop_desc_t *p, int32_t v) { bus_setup.th_hi[p->arg] = (uint8_t)v; bus_setup_taken(&bus_setup, (uint8_t)p->arg); }
BUS_SETTER(bus_thhi)

int32_t bus_run_get(const prop_desc_t *p) { (void)p; return bus_setup.run ? 1 : 0; }
void    bus_run_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.run = v != 0; }
BUS_SETTER(bus_run)

/* The match alone into the bus core (the decoder runs on); the core not taking it puts the old value back. */
static prop_status_t match_applied(const prop_desc_t *p, int32_t old, uint8_t origin, prop_note_t *note)
{
    if (origin != ORIGIN_BOOT && HW->bus_match && !HW->bus_match()) {
        p->store(p, old);
        model_note(note, "bus core: NOT set");
        return PS_NOT_SET;
    }
    return PS_OK;
}

int32_t bus_match_get(const prop_desc_t *p) { (void)p; return bus_setup.match ? 1 : 0; }
void    bus_match_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.match = v != 0; }
prop_status_t bus_match_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    const int32_t old = bus_match_get(p);
    bus_match_store(p, v);
    return match_applied(p, old, origin, note);
}

int32_t bus_mid_get(const prop_desc_t *p) { (void)p; return (int32_t)bus_setup.mid; }
void    bus_mid_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.mid = (uint32_t)v; }
/* A standard ID has 11 bits: 0x800 and up need IDE (bit 29), else no frame could carry the key. */
prop_status_t bus_mid_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    if (!can_key_valid((uint32_t)v)) {
        model_note(note, "a standard ID is 0..2047; an extended one adds 536870912 (bit 29)");
        return PS_REFUSED;
    }
    const int32_t old = bus_mid_get(p);
    bus_mid_store(p, v);
    return match_applied(p, old, origin, note);
}

int32_t bus_merr_get(const prop_desc_t *p) { (void)p; return bus_setup.merr; }
void    bus_merr_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.merr = (uint8_t)v; }
prop_status_t bus_merr_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    const int32_t old = bus_merr_get(p);
    bus_merr_store(p, v);
    return match_applied(p, old, origin, note);
}

/* The waveform's run / single / stop into the bus core; set again (single again) it starts again. The core not
 * taking it puts the old value back. */
int32_t bus_capture_get(const prop_desc_t *p) { (void)p; return bus_setup.capture; }
void    bus_capture_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.capture = (uint8_t)v; }
prop_status_t bus_capture_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    const int32_t old = bus_capture_get(p);
    bus_capture_store(p, v);
    if (origin != ORIGIN_BOOT && HW->bus_capture && !HW->bus_capture()) {
        p->store(p, old);
        model_note(note, "bus core: NOT set");
        return PS_NOT_SET;
    }
    return PS_OK;
}

int32_t bus_mmask_get(const prop_desc_t *p) { (void)p; return (int32_t)bus_setup.mmask; }
void    bus_mmask_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.mmask = (uint32_t)v; }
prop_status_t bus_mmask_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    const int32_t old = bus_mmask_get(p);
    bus_mmask_store(p, v);
    return match_applied(p, old, origin, note);
}

_Static_assert(FPGA_BUS_CAN_DATA_MAX == 8u && BUS_MD_MASK_SHIFT == 8u, "bus.d0..d7: value + 256 * mask (model_table.h)");
int32_t bus_md_get(const prop_desc_t *p) { return bus_setup.md[p->arg]; }
void    bus_md_store(const prop_desc_t *p, int32_t v) { bus_setup.md[p->arg] = (uint16_t)v; }
prop_status_t bus_md_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    const int32_t old = bus_md_get(p);
    bus_md_store(p, v);
    return match_applied(p, old, origin, note);
}

/* What the page shows: the screen's alone, nothing to send. */
int32_t bus_view_get(const prop_desc_t *p) { (void)p; return bus_setup.view; }
void    bus_view_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.view = (uint8_t)v; }
prop_status_t bus_view_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    (void)origin; (void)note;
    bus_view_store(p, v);
    return PS_OK;
}

/* The baseline's step: the op does it (the catalog starts again, a baseline is kept, saved or loaded); not taken, the
 * old mode back. A load only stores (bus.base is not kept: a boot sees its default). */
int32_t bus_base_get(const prop_desc_t *p) { (void)p; return bus_setup.base; }
void    bus_base_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.base = (uint8_t)v; }
prop_status_t bus_base_set(const prop_desc_t *p, int32_t v, uint8_t origin, prop_note_t *note)
{
    const int32_t old = bus_base_get(p);
    if (v == old) return PS_OK;
    bus_base_store(p, v);
    const char *why = "";
    if (origin != ORIGIN_BOOT && HW->bus_base && !HW->bus_base((uint8_t)old, &why)) {
        p->store(p, old);
        model_note(note, why);
        return PS_NOT_SET;
    }
    if (why[0]) model_note(note, why);
    return PS_OK;
}

/* The match first: the core just loaded has its decoders off, so the match is taken at once and the decoder starts
 * with it (a fresh load's registers take every frame; a reload's would hold the last filter). */
bool model_bus_apply(void)
{
    return (!HW->bus_match || HW->bus_match()) && (!HW->bus_apply || HW->bus_apply()) &&
           (!HW->bus_capture || HW->bus_capture());
}
