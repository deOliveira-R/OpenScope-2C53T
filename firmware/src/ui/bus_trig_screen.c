/*
 * OpenScope 2C53T - the Bus page's trigger, picked directly (input task). See bus_trig_screen.h.
 */
#include "bus_trig_screen.h"
#include "bus_screen.h"
#include "model.h"
#include "fpga_bus.h"
#include "bus_setup.h"
#include "can_catalog.h"
#include <stdio.h>

/* the page's place: the display reads it (bus_ui.c), the input task writes it */
static volatile uint8_t t_row, t_edit, t_cur;

bus_trig_view_t bus_trig_view(void) { return (bus_trig_view_t){ t_row, t_edit != 0u, t_cur }; }

#define ID_STD_DIGITS   3u      /* 11 bits */
#define ID_EXT_DIGITS   8u      /* 29 bits */
#define ID_STD_TOP_MAX  0x7u    /* the top hex digit of a standard ID */
#define ID_EXT_TOP_MAX  0x1u    /* ... of an extended one */
#define NIBBLE          4u
#define NIBBLE_MAX      0xFu
#define BYTE_BITS       8u

/* the cursor's cells in a row being edited: the ID's digits then its IDE; the mask's 8 digits; a byte's 8 bits */
unsigned bus_trig_cells(uint8_t row)
{
    if (row == BUS_TRIG_ID)   return ((bus_setup.mid & CAN_KEY_IDE) ? ID_EXT_DIGITS : ID_STD_DIGITS) + 1u;
    if (row == BUS_TRIG_MASK) return ID_EXT_DIGITS;
    if (row >= BUS_TRIG_D0)   return BYTE_BITS;
    return 0u;
}

static void set(const prop_desc_t *p, int32_t v) { (void)prop_set_local(p, v, ORIGIN_KEY, NULL); }

/* the ID's digit at the cursor up / down (wrapping within what the top digit may hold); the IDE cell: standard <->
 * extended (an extended ID keeps its low 11 bits when it becomes standard) */
static void id_step(int dir)
{
    uint32_t key = bus_setup.mid;
    const bool ext = (key & CAN_KEY_IDE) != 0u;
    const unsigned digits = ext ? ID_EXT_DIGITS : ID_STD_DIGITS;
    if (t_cur >= digits) {
        key = ext ? (key & CAN_ID_STD_MAX) : (key | CAN_KEY_IDE);
        set(P(BUS_MID), (int32_t)key);
        return;
    }
    const unsigned sh = (digits - 1u - t_cur) * NIBBLE;
    const uint32_t top = t_cur == 0u ? (ext ? ID_EXT_TOP_MAX : ID_STD_TOP_MAX) : NIBBLE_MAX;
    uint32_t d = (key >> sh) & NIBBLE_MAX;
    d = dir > 0 ? (d >= top ? 0u : d + 1u) : (d == 0u ? top : d - 1u);
    key = (key & ~((uint32_t)NIBBLE_MAX << sh)) | (d << sh);
    set(P(BUS_MID), (int32_t)key);
}

/* the mask's digit at the cursor (8 hex digits of the 29-bit ID; IDE always compared) */
static void mask_step(int dir)
{
    uint32_t m = bus_setup.mmask & ~CAN_KEY_IDE;
    const unsigned sh = (ID_EXT_DIGITS - 1u - t_cur) * NIBBLE;
    const uint32_t top = t_cur == 0u ? ID_EXT_TOP_MAX : NIBBLE_MAX;
    uint32_t d = (m >> sh) & NIBBLE_MAX;
    d = dir > 0 ? (d >= top ? 0u : d + 1u) : (d == 0u ? top : d - 1u);
    m = (m & ~((uint32_t)NIBBLE_MAX << sh)) | (d << sh);
    set(P(BUS_MMASK), (int32_t)(m | CAN_KEY_IDE));
}

/* a data bit at the cursor: any -> 0 -> 1 -> any (DOWN the other way) */
static void bit_step(int dir)
{
    const unsigned i = t_row - BUS_TRIG_D0, b = BYTE_BITS - 1u - t_cur;
    uint16_t md = bus_setup.md[i];
    const bool cmp = (md >> (BUS_MD_MASK_SHIFT + b)) & 1u, one = (md >> b) & 1u;
    const unsigned state = !cmp ? 0u : (one ? 2u : 1u);                  /* any, 0, 1 */
    const unsigned next = (state + (dir > 0 ? 1u : 2u)) % 3u;
    md &= (uint16_t)~((1u << b) | (1u << (BUS_MD_MASK_SHIFT + b)));
    if (next) md |= (uint16_t)(1u << (BUS_MD_MASK_SHIFT + b));
    if (next == 2u) md |= (uint16_t)(1u << b);
    set(prop_by_id((uint16_t)(PROP_ID_BUS_D0 + i)), md);
}

/* LEFT / RIGHT on a row not being edited */
static void row_step(int dir)
{
    switch (t_row) {
    case BUS_TRIG_MATCH: set(P(BUS_MATCH), !bus_setup.match); break;
    case BUS_TRIG_ID: {                                  /* the catalog's IDs, in the order they came */
        can_step_t to;
        if (fpga_bus_catalog_step(true, bus_setup.mid, dir, &to) && to.on) set(P(BUS_MID), (int32_t)to.key);
        break;
    }
    case BUS_TRIG_MASK:                                  /* every bit, or the low digit free (16 IDs) */
        set(P(BUS_MMASK), (int32_t)(bus_setup.mmask == CAN_KEY_MAX ? (CAN_KEY_MAX & ~NIBBLE_MAX) : CAN_KEY_MAX));
        break;
    case BUS_TRIG_ERR: (void)prop_step_local(P(BUS_MERR), dir, ORIGIN_KEY, NULL); break;
    default: {                                           /* a byte: any, or the selected ID's newest value exactly */
        const unsigned i = t_row - BUS_TRIG_D0;
        uint16_t md = 0u;
        if (bus_setup.md[i] == 0u) {
            const int ix = fpga_bus_catalog_find(bus_setup.mid);
            can_cat_entry_t e;
            if (ix >= 0 && fpga_bus_catalog_entry((uint32_t)ix, &e) && i < e.ndata)
                md = (uint16_t)(e.data[i] | (BUS_MD_VALUE_MASK << BUS_MD_MASK_SHIFT));
        }
        set(prop_by_id((uint16_t)(PROP_ID_BUS_D0 + i)), md);
        break;
    }
    }
}

static void edit_toggle(void)
{
    if (bus_trig_cells(t_row) == 0u) { row_step(+1); return; }   /* a row with nothing to edit: its next value */
    t_edit = !t_edit;
    t_cur = 0u;
}

static scr_res_t t_key(scr_key_t k)
{
    if (k.is_long) return SCR_HANDLED;
    const int8_t slot = softkey_slot_for_button(k.btn);
    if (slot >= 0) {
        if (k.btn == BTN_PRM || k.btn == BTN_TRIGGER) { t_edit = 0u; return SCR_CLOSE; }   /* Back, or TRIGGER again */
        (void)softkey_bar_press(bus_screen_bar(), slot);
        return SCR_DRAW;
    }
    const unsigned cells = bus_trig_cells(t_row);
    switch (k.btn) {
    case BTN_MENU: t_edit = 0u; return SCR_CLOSE;
    case BTN_OK:   edit_toggle(); return SCR_DRAW;
    case BTN_UP: case BTN_DOWN: {
        const int dir = k.btn == BTN_UP ? +1 : -1;
        if (t_edit && cells) {
            if (t_row == BUS_TRIG_ID) id_step(dir);
            else if (t_row == BUS_TRIG_MASK) mask_step(dir);
            else bit_step(dir);
        } else {
            t_edit = 0u;
            t_row = (uint8_t)((t_row + BUS_TRIG_ROWS + (k.btn == BTN_UP ? -1 : +1)) % BUS_TRIG_ROWS);   /* UP: the row above */
        }
        return SCR_DRAW;
    }
    case BTN_LEFT: case BTN_RIGHT: {
        const int dir = k.btn == BTN_RIGHT ? +1 : -1;
        if (t_edit && cells) t_cur = (uint8_t)((t_cur + cells + (unsigned)(dir > 0 ? 1 : cells - 1u)) % cells);
        else row_step(dir);
        return SCR_DRAW;
    }
    default: return SCR_HANDLED;
    }
}

/* softkeys while the page is open (the spec: a sub-page's bar, Back on the right) */
static void v_match(char *b, uint8_t n) { prop_format(P(BUS_MATCH), bus_setup.match, b, n); }
static void p_match(void)               { set(P(BUS_MATCH), !bus_setup.match); }
static void v_edit(char *b, uint8_t n)  { snprintf(b, n, "%s", t_edit ? "done" : "OK"); }
static void p_edit(void)                { edit_toggle(); }
static void p_back(void)                { }                    /* closes the page: t_key returns SCR_CLOSE for it */
static const softkey_bar_t trig_bar = { {
    { "Match", v_match, p_match, NULL },
    { "Edit",  v_edit,  p_edit,  NULL },
    { NULL, NULL, NULL, NULL },
    { "Back",  NULL,    p_back,  NULL },
} };
const softkey_bar_t *bus_trig_bar(void) { return &trig_bar; }

static uint32_t t_epoch(void)
{
    uint32_t h = REDRAW_EPOCH_SEED;
    h = redraw_epoch_mix(h, prop_group_epoch(PG_BUS));
    h = redraw_epoch_mix(h, (uint32_t)t_row | ((uint32_t)t_edit << 8) | ((uint32_t)t_cur << 16));
    h = redraw_epoch_mix(h, fpga_bus_catalog_seq());
    return h;
}

static void t_draw(scr_paint_t how, uint32_t frame) { (void)frame; bus_trig_ui_draw(how != SCR_PAINT_UPDATE); }
static void t_open(screen_id_t from) { (void)from; t_edit = 0u; }

const screen_t bus_trig_screen = {
    .name = "bus_trig", .id = SCR_BUS_TRIG, .mode = MODE_COUNT, .instrument = SCR_INSTRUMENT_NONE,
    .flags = SCR_F_CHILD | SCR_F_OPAQUE,
    .open = t_open, .close = NULL, .key = t_key,
    .draw = t_draw, .tick = NULL, .epoch = t_epoch,
    .describe = NULL, .groups = (uint16_t)(1u << PG_BUS),
};
