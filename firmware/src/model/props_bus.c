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

#define HW model_hw()

_Static_assert(BUS_LINE_COUNT == 9, "bus.ch1 / bus.ch2 0..8 (model_table.h)");
_Static_assert(BUS_RATE_MIN == 100u && BUS_RATE_MAX == 3000000u && BUS_RATE_DEFAULT == 500000u,
               "bus.rate range and default (model_table.h)");
_Static_assert(BUS_BITS_MIN == 7u && BUS_BITS_MAX == 8u, "bus.bits 7..8, default 8 (model_table.h)");
_Static_assert(BUS_SPI_MODES == 4u, "bus.spimode 0..3 (model_table.h)");
_Static_assert(BUS_PARITY_NONE == 0 && BUS_PARITY_EVEN == 2, "bus.parity none/odd/even (model_table.h)");
_Static_assert(FPGA_BUS_RST_TH_LO == 96u && FPGA_BUS_RST_TH_HI == 160u,
               "bus.loN / bus.hiN defaults = the bus core's reset thresholds (model_table.h)");

const char *const lbl_bus_line[BUS_LINE_COUNT] = { "off", "canl", "canh", "uart", "kline", "sck", "sdata", "scl", "sda" };
const char *const lbl_bus_parity[BUS_PARITY_EVEN + 1] = { "none", "odd", "even" };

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
void    bus_line_store(const prop_desc_t *p, int32_t v) { bus_setup.line[p->arg] = (uint8_t)v; }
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
void    bus_thlo_store(const prop_desc_t *p, int32_t v) { bus_setup.th_lo[p->arg] = (uint8_t)v; }
BUS_SETTER(bus_thlo)

int32_t bus_thhi_get(const prop_desc_t *p) { return bus_setup.th_hi[p->arg]; }
void    bus_thhi_store(const prop_desc_t *p, int32_t v) { bus_setup.th_hi[p->arg] = (uint8_t)v; }
BUS_SETTER(bus_thhi)

int32_t bus_run_get(const prop_desc_t *p) { (void)p; return bus_setup.run ? 1 : 0; }
void    bus_run_store(const prop_desc_t *p, int32_t v) { (void)p; bus_setup.run = v != 0; }
BUS_SETTER(bus_run)

bool model_bus_apply(void)
{
    return !HW->bus_apply || HW->bus_apply();
}
