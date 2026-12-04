/*
 * OpenScope 2C53T - the bench shell (FEATURE_BENCHSHELL)
 *
 * The bring-up and bench commands of the debug shell: SPI3 to the FPGA,
 * GPIO, words to the meter chip on USART2, memory and W25Q pokes, the FPGA design slot
 * and reload, the acquisition experiments (EXP-xx knobs). The commands that
 * exist only to find out how an unknown board works are the reverse-engineering
 * toolkit (src/re/, FEATURE_RETOOLS), which calls the bus helpers this file
 * exports through shell_bench.h. No user function depends on them; an image built without the feature (profile
 * `full`) does not compile this file, `help` does not list the commands and
 * they answer "Unknown command".
 *
 * The handlers were moved here unchanged from usb_debug.c (feature manifest
 * F3). They reach the shell core through shell_internal.h; the rows of the
 * command table are in shell_bench.h.
 */

#include "usb_debug.h"
#include "battery.h"
#include "at32f403a_407.h"
#include "usbd_core.h"
#include "usbd_int.h"
#include "cdc_class.h"
#include "cdc_desc.h"
/* USB_MSC (Makefile, default 1): enumerate as CDC + the read-only gallery
 * mass-storage LUN (usb_composite.c, usb_msc.c). 0 = the CDC-only device. */
#ifndef USB_MSC
#define USB_MSC 0
#endif
#if USB_MSC
#include "usb_composite.h"
#include "usb_msc.h"
#include "../util/usb_mode_sm.h"
#endif
#include "../util/raw_block.h"
#include "dfu_boot.h"
#include "flash_fs.h"
#include "flash_regions.h"        /* flash wtest writes around the region layer: its logs' memos go */
#include "fw_loader.h"
#include "cal_backup.h"
#include "can_scope.h"
#include "usercal.h"
#include "rtt.h"
#include "continuity_buzzer.h"

/* On the bench unit USB CDC never enumerates (error -71, unsolved), yet
 * usbd_connect_state_get() still reports CONFIGURED — so usb_send_bytes()
 * walks into the CDC TX path and the shell task stalls there instead of
 * returning to poll RTT. Measured 2026-08-11: the banner reached the RTT
 * buffer (rtt_write runs first) and the task never came back.
 *
 * RTT exists precisely to bypass that transport, so this flag cuts the CDC
 * half out entirely. Build with -DDEBUG_SHELL_RTT_ONLY=1.
 *
 * NOTE this is an isolation switch, not the real fix. The underlying defect is
 * that a half-alive USB stack can wedge the shell; the proper repair is to
 * count consecutive CDC TX timeouts and latch the transport dead. */
#ifndef DEBUG_SHELL_RTT_ONLY
#define DEBUG_SHELL_RTT_ONLY 0
#endif
#include "scope_trigger.h"
#include "signal_gen.h"
#include "dac_output.h"
#include "scope_vpos.h"
#include "scope_selfcal_run.h"
#include "../util/calpage.h"
#include "fpga.h"
#include "fpga_bus.h"            /* fpga reload <bus family>: Bus's loader; fpga cores: the bus core's source */
#include "lcd.h"
#include "meter_auto.h"
#include "meter_autoselect.h"
#include "meter_data.h"
#include "meter_stock.h"
#include "ui.h"
#include "model.h"              /* meter state: the link policy (meter.link) */
#include "meter_link_policy.h"
#include "../ui/scope_state.h"
#include "../util/settings_store.h"
#include "../ui/siggen_edit.h"
#include "../ui/scope_cal.h"
#include "../ui/scope_freq.h"
#include "../ui/scope_measure.h"
#include "../ui/meas_select.h"
#include "../ui/measure_strip.h"   /* measure_strip_shown */
#include "../ui/scope_timebase.h"
#include "../ui/scope_roll.h"
#include "../ui/scope_geom.h"
#include "../ui/scope_mask.h"
#include "../dsp/trig_policy.h"
#include "../ui/key_model.h"
#include "../tasks/input_handler.h"
#include "../util/shell_persist.h"
#include "../util/lcd_health.h"
#include "../ui/gallery_ui.h"
#include "shared_mem.h"
#include "../util/gallery_store.h"
#include "../ui/logo_ui.h"
#include "watchdog.h"
#include "../util/cal_backup_core.h"
#include "../util/fpga_cores.h"

#include "FreeRTOS.h"
#include "task.h"

#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdlib.h>
#include "model_shell.h"   /* get / set / list / describe (ARCH-1 M1 rows) */
#include "ui_shell.h"      /* ui press / long / seq / screen, btn, keys (ARCH-1 M2 rows) */
#include "../util/features.h"   /* version, features: what this build contains */
#include "stream.h"        /* binary stream over this channel (src/stream/): no-ops when off */
#define SHELL_FEATURE_FILE   /* shell_internal.h: the helper names these handlers were written with */
#include "shell_internal.h"
#include "shell_bench.h"

/* Parse GPIO port letter + pin number, e.g. "A7" "B11" "C6" */
static int parse_gpio(const char *s, gpio_type **port, uint16_t *pin)
{
    char c = s[0];
    if (c >= 'a' && c <= 'e') c -= 32;  /* to upper */

    switch (c) {
        case 'A': *port = GPIOA; break;
        case 'B': *port = GPIOB; break;
        case 'C': *port = GPIOC; break;
        case 'D': *port = GPIOD; break;
        case 'E': *port = GPIOE; break;
        default: return -1;
    }

    uint32_t n;
    if (parse_int(s + 1, &n) != 0 || n > 15) return -1;
    *pin = (uint16_t)(1 << n);
    return 0;
}

static void fpga_diag_clear(void)
{
    meter_link_diag_reset();
    fpga_acq_counters_reset();
    fpga_meter_probe_tail_override = -1;
}

/* Can a byte leave PA2 now? With the meter link off, USART2 is disabled
 * (UEN and TE clear) and a queued frame goes nowhere: say so and let the
 * command stop. */
bool usart_tx_wire_live(void)
{
    uint32_t ctrl1 = fpga_usart_ctrl1();
    unsigned uen = (unsigned)((ctrl1 >> 13) & 1u);
    unsigned ten = (unsigned)((ctrl1 >> 3) & 1u);

    if (uen && ten) return true;

    usb_debug_printf("REFUSED: USART2 is dark (CTRL1=%08lX UEN=%u TE=%u) — nothing can\r\n"
                     "         leave PA2. This is a USART-silent build. Run `fpga usart on`\r\n"
                     "         first, then re-issue this command.\r\n",
                     (unsigned long)ctrl1, uen, ten);
    return false;
}

/* Send one 2-byte command and report HOW it went out, not just that it did.
 * Returns false when nothing was transmitted. */
static bool usart_send_cmd_reporting(uint8_t cmd_hi, uint8_t cmd_lo)
{
    if (!usart_tx_wire_live()) return false;

    if (fpga_send_cmd(cmd_hi, cmd_lo) != pdTRUE) {
        usb_debug_printf("TX [%02X %02X]: QUEUE FULL — NOT SENT\r\n", cmd_hi, cmd_lo);
        return false;
    }
    usb_debug_printf("TX [%02X %02X]: queued (dvom_TX will drain)\r\n", cmd_hi, cmd_lo);
    return true;
}

void cmd_usart_tx(const char *args)
{
    /* Parse space-separated hex bytes, e.g. "00 09 00 00 00 00 00 00" */
    uint8_t bytes[8];
    int count = 0;

    const char *p = args;
    while (*p && count < 8) {
        while (*p == ' ') p++;
        if (!*p) break;
        uint32_t val;
        if (parse_hex32(p, &val) != 0 || val > 0xFF) {
            usb_debug_printf("ERR: bad hex byte at '%s'\r\n", p);
            return;
        }
        bytes[count++] = (uint8_t)val;
        while (*p && *p != ' ') p++;
    }

    if (count < 2) {
        usb_send_str("Usage: usart tx <cmd_hi> <cmd_lo>\r\n"
                      "  e.g.: usart tx 00 09\r\n");
        return;
    }
    /* Only bytes[0] and bytes[1] are ever transmitted. The loop above happily
     * parsed up to eight, so `usart tx 00 09 AA BB CC` sent two bytes and
     * reported "queued" with no hint that three were dropped — an operator
     * building a frame here got a two-byte command and a plausible receipt.
     * `usart raw` (the toolkit, app-re) is the command that takes a whole
     * frame; say so instead of quietly truncating. */
    while (*p == ' ') p++;
    if (count > 2 || *p != '\0') {
        usb_send_str("ERR: usart tx sends exactly two bytes (cmd_hi cmd_lo).\r\n"
                     "     For a full 10-byte frame use: usart raw <10 hex bytes> (app-re image)\r\n");
        return;
    }

    /* fpga_send_cmd() only queues the frame, so check first that USART2 is
     * enabled, and report a full queue. */
    if (!usart_send_cmd_reporting(bytes[0], bytes[1])) return;

    /* Wait briefly for echo/response, then show last RX frame */
    vTaskDelay(pdMS_TO_TICKS(200));
    if (mlink.rx_frame_valid) {
        usb_debug_printf("RX:");
        for (int i = 0; i < FPGA_RX_FRAME_SIZE; i++)
            usb_debug_printf(" %02X", mlink.rx_frame[i]);
        usb_send_str("\r\n");
    } else {
        usb_send_str("RX: (no frame)\r\n");
    }
}

/* ═══════════════════════════════════════════════════════════════════
 * GPIO mode inspection — the instrument check `gpio set` never had
 *
 * WHY THIS EXISTS. `gpio set` writes scr/clr unconditionally. On a pin left
 * as an INPUT those writes only pick a pull resistor; the pin is not driven,
 * the command still prints "PA6 -> HIGH", and the experiment records a false
 * negative. That has happened three separate times (PA6 and PD12 both boot as
 * floating inputs; a stale PC12 HIGH from an earlier command silently killed
 * the analog path so a later test measured a dead one).
 *
 * The cure is the same one the FPGA work already learned from the /2 reads
 * and the floating MISO: never let a command report success for something it
 * cannot actually have done. So `gpio set` now reads the pin's config nibble
 * and REFUSES when the pin is not a plain output, and `gpio mode` exists to
 * change it deliberately.
 *
 * Nibble layout (AT32 cfglr/cfghr, STM32F1-compatible — the docs and bench
 * scripts in this repo call these registers CRL/CRH, so the shell does too):
 *   bits[1:0] MODE  0 = input, 1 = out 10MHz, 2 = out 2MHz, 3 = out 50MHz
 *   bits[3:2] CNF   input:  0 analog, 1 floating, 2 pull (up/down per ODT)
 *                   output: 0 push-pull, 1 open-drain, 2 AF-PP, 3 AF-OD
 * So nibble 0/4/8 = input, 1/2/3 = output PP, 5/6/7 = output OD, 9/A/B =
 * AF push-pull, D/E/F = AF open-drain.
 * ═══════════════════════════════════════════════════════════════════ */

/* 'A'..'E' for a port pointer (GPIO blocks are 0x400 apart). */
static char gpio_port_letter(gpio_type *port)
{
    return (char)('A' + (((uint32_t)port - (uint32_t)GPIOA) / 0x400));
}

/* &cfglr for pins 0-7, &cfghr for pins 8-15. */
static volatile uint32_t *gpio_cfg_reg(gpio_type *port, uint8_t pin_no)
{
    return (pin_no < 8) ? &port->cfglr : &port->cfghr;
}

static const char *gpio_cfg_reg_name(uint8_t pin_no)
{
    return (pin_no < 8) ? "CRL" : "CRH";
}

uint8_t gpio_cfg_nibble(gpio_type *port, uint8_t pin_no)
{
    return (uint8_t)((*gpio_cfg_reg(port, pin_no) >> ((pin_no & 7) * 4)) & 0xF);
}

/* Read-modify-write of ONLY this pin's nibble — the pattern the bench scripts
 * have been doing by hand through `mem read`/`mem write`. */
void gpio_cfg_nibble_set(gpio_type *port, uint8_t pin_no, uint8_t nibble)
{
    volatile uint32_t *reg = gpio_cfg_reg(port, pin_no);
    uint32_t shift = (uint32_t)(pin_no & 7) * 4;
    *reg = (*reg & ~(0xFu << shift)) | (((uint32_t)nibble & 0xFu) << shift);
}

static bool gpio_mode_is_output(uint8_t nibble)  { return (nibble & 0x3) != 0; }
static bool gpio_mode_is_af(uint8_t nibble)      { return gpio_mode_is_output(nibble) && (nibble & 0x8) != 0; }

/* Human name for a nibble, rendered into a CALLER-OWNED buffer (>= 16 bytes)
 * so two nibbles can be named in one printf — a shared static would alias and
 * print the same mode twice. `odt_bit` only disambiguates pull-up vs pull-down
 * on an input, where ODT selects the resistor rather than a drive level. */
#define GPIO_MODE_NAME_LEN 16
static const char *gpio_mode_name(uint8_t nibble, uint8_t odt_bit, char *out)
{
    static const char *const SPEED[4] = { "?", "10MHz", "2MHz", "50MHz" };
    const char *cnf;

    if (!gpio_mode_is_output(nibble)) {
        switch ((nibble >> 2) & 0x3) {
            case 0:  cnf = "analog in";   break;
            case 1:  cnf = "floating in"; break;
            case 2:  cnf = odt_bit ? "pull-up in" : "pull-down in"; break;
            default: cnf = "reserved in"; break;
        }
        snprintf(out, GPIO_MODE_NAME_LEN, "%s", cnf);
        return out;
    }

    cnf = ((nibble >> 2) & 0x3) == 0 ? "out PP" :
          ((nibble >> 2) & 0x3) == 1 ? "out OD" :
          ((nibble >> 2) & 0x3) == 2 ? "AF PP"  : "AF OD";
    snprintf(out, GPIO_MODE_NAME_LEN, "%s %s", cnf, SPEED[nibble & 0x3]);
    return out;
}

/* ═══════════════════════════════════════════════════════════════════
 * Bench pin registry
 *
 * Every pin this firmware DRIVES on purpose. One list, used by three
 * consumers so they cannot drift apart: `fpga selftest` (is the instrument
 * sane before I trust a measurement?), `bench snapshot`/`bench restore`
 * (did a previous experiment leak state into this one?), and the "we treat
 * this as an output" claim that `fpga selftest` checks against reality.
 *
 * The ROLE strings are deliberately hedged where the project's own evidence
 * is hedged — PB11 in particular (see cmd_gpio_scan). A table that asserts
 * a pin's function more confidently than the evidence does is the same
 * defect as printing an unmeasured value.
 * ═══════════════════════════════════════════════════════════════════ */
typedef struct {
    gpio_type  *port;
    uint8_t     pin_no;
    const char *role;
} bench_pin_t;

static const bench_pin_t BENCH_PINS[] = {
    { GPIOC, 12, "scope input coupling (HIGH = DC passes)" },
    { GPIOE,  4, "CH1 attenuator ladder bit 0" },
    { GPIOE,  5, "CH1 attenuator ladder bit 1" },
    { GPIOE,  6, "CH1 attenuator ladder bit 2" },
    { GPIOA, 15, "CH2 input relay (bench 2026-08-15)" },
    { GPIOB, 11, "\"active mode\" — DISPUTED, likely CH2 attenuator" },
    { GPIOB, 10, "gain select (CH2 bank)" },
    { GPIOA, 10, "gain select (CH2 bank)" },
    { GPIOA,  6, "analog frontend control (boots as FLOATING INPUT)" },
    { GPIOC, 11, "meter MUX enable" },
    { GPIOC,  6, "FPGA SPI enable (must be HIGH)" },
    { GPIOB,  6, "FPGA SPI3 chip select (idle HIGH)" },
    { GPIOD, 12, "coupling (bench 2026-08-15; boots as FLOATING INPUT)" },
    { GPIOD, 13, "coupling (bench 2026-08-15)" },
};
#define BENCH_PIN_COUNT (sizeof(BENCH_PINS) / sizeof(BENCH_PINS[0]))

/* One line of the pin table: mode nibble decoded, plus the LEVEL. For an
 * output the meaningful level is what we drive (ODT); for an input it is what
 * the world puts there (IDT). Both are printed so neither can be mistaken for
 * the other — reading IDT on an output and calling it "what we set" is how a
 * shorted relay line reads back as success. */
static void bench_pin_print_row(const bench_pin_t *bp, bool flag_inputs)
{
    uint8_t nib = gpio_cfg_nibble(bp->port, bp->pin_no);
    uint8_t odt = (bp->port->odt & (1u << bp->pin_no)) ? 1 : 0;
    uint8_t idt = (bp->port->idt & (1u << bp->pin_no)) ? 1 : 0;
    char mode[GPIO_MODE_NAME_LEN];

    usb_debug_printf("  P%c%-2u  %s %X  %-13s  odt=%u idt=%u%s\r\n",
                     gpio_port_letter(bp->port), bp->pin_no,
                     gpio_cfg_reg_name(bp->pin_no), nib,
                     gpio_mode_name(nib, odt, mode), odt, idt,
                     (flag_inputs && !gpio_mode_is_output(nib))
                         ? "   <== INPUT, but we drive it: writes are INERT"
                         : (flag_inputs && gpio_mode_is_af(nib))
                               ? "   <== ALT-FUNCTION: a peripheral owns it"
                               : "");
    usb_debug_printf("        %s\r\n", bp->role);
}

/* Saved GPIO posture, so an experiment can be made hermetic. */
typedef struct {
    uint8_t nibble;
    uint8_t odt;
} bench_pin_state_t;

static bench_pin_state_t bench_snap[BENCH_PIN_COUNT];
static bool              bench_snap_valid = false;

void cmd_bench_snapshot(void)
{
    usb_send_str("=== bench snapshot: frontend/FPGA pin posture saved ===\r\n");
    for (unsigned i = 0; i < BENCH_PIN_COUNT; i++) {
        bench_snap[i].nibble = gpio_cfg_nibble(BENCH_PINS[i].port, BENCH_PINS[i].pin_no);
        bench_snap[i].odt    = (BENCH_PINS[i].port->odt & (1u << BENCH_PINS[i].pin_no)) ? 1 : 0;
        bench_pin_print_row(&BENCH_PINS[i], false);
    }
    bench_snap_valid = true;
}

void cmd_bench_restore(void)
{
    unsigned changed = 0;

    if (!bench_snap_valid) {
        usb_send_str("ERR: nothing snapshotted this boot — run `bench snapshot` first\r\n");
        return;
    }

    usb_send_str("=== bench restore ===\r\n");
    for (unsigned i = 0; i < BENCH_PIN_COUNT; i++) {
        const bench_pin_t *bp = &BENCH_PINS[i];
        uint8_t nib_now = gpio_cfg_nibble(bp->port, bp->pin_no);
        uint8_t odt_now = (bp->port->odt & (1u << bp->pin_no)) ? 1 : 0;

        if (nib_now == bench_snap[i].nibble && odt_now == bench_snap[i].odt) continue;

        /* Level first, then mode: writing ODT while the pin is still an input
         * only moves the pull, so the pin cannot glitch to the wrong drive
         * level on the way back to being an output. */
        if (bench_snap[i].odt) bp->port->scr = (uint16_t)(1u << bp->pin_no);
        else                   bp->port->clr = (uint16_t)(1u << bp->pin_no);
        gpio_cfg_nibble_set(bp->port, bp->pin_no, bench_snap[i].nibble);

        usb_debug_printf("  P%c%-2u  %s %X odt=%u  ->  %s %X odt=%u\r\n",
                         gpio_port_letter(bp->port), bp->pin_no,
                         gpio_cfg_reg_name(bp->pin_no), nib_now, odt_now,
                         gpio_cfg_reg_name(bp->pin_no), bench_snap[i].nibble,
                         bench_snap[i].odt);
        changed++;
    }
    usb_debug_printf("%u pin(s) restored, %u already matched\r\n",
                     changed, (unsigned)BENCH_PIN_COUNT - changed);
}

/* `gpio mode <port><pin> out|in` — deliberate, single-pin read-modify-write of
 * the config nibble. `out` = push-pull 50MHz (nibble 3, what gpio_init gives
 * with GPIO_DRIVE_STRENGTH_STRONGER); `in` = floating input (nibble 4). */
void cmd_gpio_mode(const char *args)
{
    gpio_type *port;
    uint16_t pin;
    uint8_t pin_no, old_nib, new_nib, odt;
    char old_name[GPIO_MODE_NAME_LEN], new_name[GPIO_MODE_NAME_LEN];
    char pin_str[8];
    const char *space = strchr(args, ' ');
    int len;

    if (!space) {
        usb_send_str("Usage: gpio mode <port><pin> <out|in>\r\n"
                     "  e.g.: gpio mode A6 out   (push-pull 50MHz, nibble 3)\r\n"
                     "        gpio mode A6 in    (floating input, nibble 4)\r\n");
        return;
    }

    len = space - args;
    if (len >= (int)sizeof(pin_str)) { usb_send_str("ERR: bad pin\r\n"); return; }
    memcpy(pin_str, args, len);
    pin_str[len] = '\0';

    if (parse_gpio(pin_str, &port, &pin) != 0) {
        usb_send_str("ERR: bad pin (e.g. A7, B11, C6)\r\n");
        return;
    }
    pin_no = (uint8_t)__builtin_ctz(pin);

    while (*space == ' ') space++;
    if      (strcmp(space, "out") == 0) new_nib = 0x3;
    else if (strcmp(space, "in")  == 0) new_nib = 0x4;
    else {
        usb_send_str("ERR: mode must be 'out' (push-pull 50MHz) or 'in' (floating)\r\n");
        return;
    }

    old_nib = gpio_cfg_nibble(port, pin_no);
    odt = (port->odt & pin) ? 1 : 0;
    (void)gpio_mode_name(old_nib, odt, old_name);
    (void)gpio_mode_name(new_nib, odt, new_name);

    if (gpio_mode_is_af(old_nib)) {
        usb_debug_printf("WARN: P%c%u was alternate-function (%s %X = %s) — a peripheral\r\n"
                         "      owned this pin and will now be disconnected from it.\r\n",
                         gpio_port_letter(port), pin_no,
                         gpio_cfg_reg_name(pin_no), old_nib, old_name);
    }
    gpio_cfg_nibble_set(port, pin_no, new_nib);

    usb_debug_printf("P%c%u %s nibble %X (%s) -> %X (%s)\r\n",
                     gpio_port_letter(port), pin_no, gpio_cfg_reg_name(pin_no),
                     old_nib, old_name, new_nib, new_name);
}

void cmd_gpio_set(const char *args)
{
    /* Parse "<port><pin> <0|1>" e.g. "B11 1" */
    gpio_type *port;
    uint16_t pin;

    const char *space = strchr(args, ' ');
    if (!space) {
        usb_send_str("Usage: gpio set <port><pin> <0|1>\r\n");
        return;
    }

    /* Temporary null-terminate the pin spec */
    char pin_str[8];
    int len = space - args;
    if (len >= (int)sizeof(pin_str)) { usb_send_str("ERR: bad pin\r\n"); return; }
    memcpy(pin_str, args, len);
    pin_str[len] = '\0';

    if (parse_gpio(pin_str, &port, &pin) != 0) {
        usb_send_str("ERR: bad pin (e.g. A7, B11, C6)\r\n");
        return;
    }

    uint32_t val;
    if (parse_int(space + 1, &val) != 0 || val > 1) {
        usb_send_str("ERR: value must be 0 or 1\r\n");
        return;
    }

    /* REFUSE rather than pretend. On an input pin scr/clr only picks a pull
     * resistor — the pin is not driven — and three experiments have already
     * been invalidated by this command reporting HIGH/LOW anyway. On an AF
     * pin a peripheral owns the output and our write is equally inert. */
    {
        uint8_t pin_no = (uint8_t)__builtin_ctz(pin);
        uint8_t nib = gpio_cfg_nibble(port, pin_no);
        char mode[GPIO_MODE_NAME_LEN];

        if (!gpio_mode_is_output(nib)) {
            usb_debug_printf("REFUSED: P%c%u is a %s (%s nibble %X) — not driven.\r\n"
                             "         Use `gpio mode %c%u out` first.\r\n",
                             gpio_port_letter(port), pin_no,
                             gpio_mode_name(nib, (port->odt & pin) ? 1 : 0, mode),
                             gpio_cfg_reg_name(pin_no), nib,
                             gpio_port_letter(port), pin_no);
            return;
        }
        if (gpio_mode_is_af(nib)) {
            usb_debug_printf("REFUSED: P%c%u is %s (%s nibble %X) — a peripheral drives it,\r\n"
                             "         scr/clr writes are inert. Use `gpio mode %c%u out` to take it.\r\n",
                             gpio_port_letter(port), pin_no,
                             gpio_mode_name(nib, 0, mode),
                             gpio_cfg_reg_name(pin_no), nib,
                             gpio_port_letter(port), pin_no);
            return;
        }
    }

    if (val)
        port->scr = pin;    /* Set */
    else
        port->clr = pin;    /* Clear */

    /* Read back IDT: on a driven pin it is the pin itself, so a line clamped
     * by the outside world shows up here instead of being reported as set. */
    /* SCR/CLR take effect on the next APB cycle: an IDT read in the same
     * instruction stream can still show the old level ("idt reads 0" right
     * after driving high). Let the output settle, then read. */
    for (volatile int i = 0; i < 200; i++) { }
    usb_debug_printf("P%c%d -> %s  (odt %u, idt reads %u)\r\n",
                     gpio_port_letter(port),
                     __builtin_ctz(pin),
                     val ? "HIGH" : "LOW",
                     (port->odt & pin) ? 1u : 0u,
                     (port->idt & pin) ? 1u : 0u);
}

/* `fpga scope livecheck [frames]`: for the next frames of the scope view,
 * the pane drawers also work out every pixel with their per-pixel rule and
 * count the pixels where the painted column differs: Y-T's (scope_yt.c, a
 * frame of a record) and the spectrum's (scope_spectrum.c). In split both
 * halves are checked, each by its own view's rule, the focus mark included;
 * the divider row and the strip are not in a pane. X-Y and the waterfall
 * have no rule: their frames count, with no pixel compared. The frames are
 * whatever the screen shows: set up cursors, math, the mask, persistence or
 * a popup first to cover those layers. */
#define LIVECHECK_FRAMES_DEFAULT 20u     /* about 2 s of redraws */
#define LIVECHECK_FRAMES_MAX     500u
#define LIVECHECK_POLL_MS        50u     /* one display tick */
#define LIVECHECK_TIMEOUT_MS     20000u  /* the scope screen may not be up: do not wait for ever */
void cmd_ui_livecheck(const char *args)
{
    extern volatile uint32_t live_check_frames, live_check_pixels, live_check_diffs;
    extern volatile uint16_t live_check_first_x, live_check_first_y, live_check_first_want, live_check_first_got;
    uint32_t frames = LIVECHECK_FRAMES_DEFAULT;

    if (args && *args) {
        if (parse_int(args, &frames) != 0 || frames == 0u || frames > LIVECHECK_FRAMES_MAX) {
            usb_debug_printf("Usage: fpga scope livecheck [frames 1..%u]\r\n", (unsigned)LIVECHECK_FRAMES_MAX);
            return;
        }
    }
    live_check_pixels = 0; live_check_diffs = 0;
    live_check_frames = frames;
    for (uint32_t waited = 0; live_check_frames != 0u && waited < LIVECHECK_TIMEOUT_MS; waited += LIVECHECK_POLL_MS)
        vTaskDelay(pdMS_TO_TICKS(LIVECHECK_POLL_MS));
    const uint32_t left = live_check_frames;
    live_check_frames = 0;
    usb_debug_printf("livecheck: %lu of %lu frames, %lu pixels compared, %lu differ\r\n",
                     (unsigned long)(frames - left), (unsigned long)frames,
                     (unsigned long)live_check_pixels, (unsigned long)live_check_diffs);
    if (live_check_diffs)
        usb_debug_printf("livecheck: first at x=%u y=%u: rule %04X, painted %04X\r\n",
                         (unsigned)live_check_first_x, (unsigned)live_check_first_y,
                         (unsigned)live_check_first_want, (unsigned)live_check_first_got);
    if (left == frames)
        usb_send_str("livecheck: no live frame was drawn (is the scope screen up and running?)\r\n");
}

/* `lcd colcheck`: lcd_write_column() against lcd_set_window() +
 * lcd_write_pixels(). The same test column is written both ways at several
 * places (even and odd x, the screen's top and bottom rows, a column that is
 * off the panel's right edge is not drawn) and after each the screenshot shadow and the panel's
 * own memory (RAMRD) are read back. Runs on the display task; it paints over a few columns of
 * whatever screen is up, which the next repaint of that screen restores. */
#define COLCHECK_LEN 64u                       /* pixels in the test column */
#define COLCHECK_TIMEOUT_MS 2000u              /* the display task serves a call once per 50 ms frame */
typedef struct { uint32_t places, pixels, diffs, glass_diffs; uint16_t first_x, first_y, glass_x, glass_y; } colcheck_t;

/* One pixel of the panel's own memory (RAMRD), as the read-back hands it out. */
static void colcheck_glass_px(uint16_t x, uint16_t y, uint16_t rgb565, uint16_t raw, void *ctx)
{
    (void)x; (void)y; (void)raw;
    *(uint16_t *)ctx = rgb565;
}
static uint16_t colcheck_glass_at(uint16_t x, uint16_t y)
{
    uint16_t v = 0;
    lcd_readback_row(x, y, 1, LCD_RB_PACKED18, colcheck_glass_px, &v);
    return v;
}

static uint8_t colcheck_shadow_at(uint16_t x, uint16_t y)
{
    const uint8_t b = lcd_shadow_bits()[(uint32_t)(y - lcd_shadow_page_y()) * LCD_SHADOW_STRIDE + (x >> 1)];
    return (x & 1u) ? (uint8_t)(b & 0x0Fu) : (uint8_t)(b >> 4);
}

static void colcheck_run(void *arg)
{
    colcheck_t *r = (colcheck_t *)arg;
    static const uint16_t xs[] = { 0u, 1u, 158u, 159u, LCD_WIDTH - 2u, LCD_WIDTH - 1u };
    static const uint16_t ys[] = { 0u, 31u, LCD_HEIGHT - COLCHECK_LEN };
    static uint16_t px[COLCHECK_LEN];
    static uint8_t  want[COLCHECK_LEN];
    static uint16_t glass[COLCHECK_LEN];      /* what the panel held after the general stream */
    const uint16_t *pal = lcd_shadow_palette_get();

    for (uint16_t i = 0; i < COLCHECK_LEN; i++)                /* every palette colour, runs and singles */
        px[i] = pal[((i / 3u) + (i & 1u) * 7u) & 15u];
    for (unsigned a = 0; a < sizeof xs / sizeof xs[0]; a++) {
        for (unsigned b = 0; b < sizeof ys / sizeof ys[0]; b++) {
            const uint16_t x = xs[a], y = ys[b];
            lcd_set_window(x, y, 1, COLCHECK_LEN);
            lcd_write_pixels(px, COLCHECK_LEN);
            for (uint16_t i = 0; i < COLCHECK_LEN; i++) {
                want[i]  = colcheck_shadow_at(x, (uint16_t)(y + i));
                glass[i] = colcheck_glass_at(x, (uint16_t)(y + i));
            }
            lcd_fill_rect(x, y, 1, COLCHECK_LEN, 0x0000);      /* so that a column write that does nothing shows */
            lcd_write_column(x, y, px, COLCHECK_LEN);
            r->places++;
            for (uint16_t i = 0; i < COLCHECK_LEN; i++) {
                r->pixels++;
                if (colcheck_shadow_at(x, (uint16_t)(y + i)) != want[i] && r->diffs++ == 0) {
                    r->first_x = x; r->first_y = (uint16_t)(y + i);
                }
                if (colcheck_glass_at(x, (uint16_t)(y + i)) != glass[i] && r->glass_diffs++ == 0) {
                    r->glass_x = x; r->glass_y = (uint16_t)(y + i);
                }
            }
        }
    }
}

void cmd_lcd_colcheck(void)
{
    colcheck_t r = { 0 };
    if (!display_call_sync(colcheck_run, &r, COLCHECK_TIMEOUT_MS)) {
        usb_send_str("lcd colcheck: the display task did not answer\r\n");
        return;
    }
    usb_debug_printf("lcd colcheck: %lu columns, %lu pixels, %lu shadow entries differ, "
                     "%lu pixels differ in the panel's memory\r\n",
                     (unsigned long)r.places, (unsigned long)r.pixels, (unsigned long)r.diffs,
                     (unsigned long)r.glass_diffs);
    if (r.glass_diffs)
        usb_debug_printf("lcd colcheck: panel, first at x=%u y=%u\r\n", (unsigned)r.glass_x, (unsigned)r.glass_y);
    if (r.diffs)
        usb_debug_printf("lcd colcheck: first at x=%u y=%u\r\n", (unsigned)r.first_x, (unsigned)r.first_y);
}

void cmd_buzzer_test(const char *args)
{
    uint32_t duration = 750;
    bool started = false;
    bool active = false;
    uint32_t toggles = 0;
    uint32_t create_failures = 0;

    if (args && *args) {
        if (parse_int(args, &duration) != 0 || duration > 5000U) {
            usb_send_str("Usage: buzzer test [ms<=5000]\r\n");
            return;
        }
    }

    continuity_buzzer_force_ms(duration);
    continuity_buzzer_snapshot(&started, &active, &toggles, &create_failures);
    usb_debug_printf("buzzer forced_ms=%lu task=%u active=%u toggles=%lu create_fail=%lu\r\n",
                     duration,
                     started ? 1U : 0U,
                     active ? 1U : 0U,
                     toggles,
                     create_failures);
}

void cmd_gpio_read(const char *args)
{
    gpio_type *port;
    uint16_t pin;

    if (parse_gpio(args, &port, &pin) != 0) {
        usb_send_str("ERR: bad pin (e.g. A7, B11, C6)\r\n");
        return;
    }

    /* Print the MODE alongside the level. "PA6 = 0" on a floating input and on
     * a driven-low output are the same three characters and mean entirely
     * different things; the shell should not make the reader guess which. */
    uint8_t pin_no = (uint8_t)__builtin_ctz(pin);
    uint8_t nib = gpio_cfg_nibble(port, pin_no);
    uint8_t odt = (port->odt & pin) ? 1 : 0;
    char mode[GPIO_MODE_NAME_LEN];

    usb_debug_printf("P%c%u = %u  [%s %X = %s, odt=%u]\r\n",
                     gpio_port_letter(port), pin_no,
                     (port->idt & pin) ? 1u : 0u,
                     gpio_cfg_reg_name(pin_no), nib,
                     gpio_mode_name(nib, odt, mode), odt);
}

void cmd_gpio_scan(void)
{
    /* Live IDT reads throughout — every number below is measured, not cached.
     * The LABELS are the fallible part: PB11's is flagged because the project
     * no longer believes it (ripcord static sweep 2026-08-12 — stock writes
     * PB11 only from CH2 analog range/cal code, never in master_init or the
     * config window, so it is probably a CH2 attenuator relay). A diagnostic
     * that asserts a pin's function more confidently than the evidence does is
     * the same failure as printing an unmeasured value. */
    usb_send_str("=== FPGA Control Pins ===\r\n");
    usb_debug_printf("PC6  (SPI enable):  %d\r\n", (GPIOC->idt & (1 << 6))  ? 1 : 0);
    usb_debug_printf("PB11 (\"active mode\" — name DISPUTED, likely CH2 atten): %d\r\n",
                     (GPIOB->idt & (1 << 11)) ? 1 : 0);
    usb_debug_printf("PC0  (data ready):  %d\r\n", (GPIOC->idt & (1 << 0))  ? 1 : 0);
    usb_debug_printf("PC11 (meter MUX):   %d\r\n", (GPIOC->idt & (1 << 11)) ? 1 : 0);

    usb_send_str("\r\n=== SPI3 Pins ===\r\n");
    usb_debug_printf("PB3  (SCK):  %d\r\n",  (GPIOB->idt & (1 << 3)) ? 1 : 0);
    usb_debug_printf("PB4  (MISO): %d\r\n",  (GPIOB->idt & (1 << 4)) ? 1 : 0);
    usb_debug_printf("PB5  (MOSI): %d\r\n",  (GPIOB->idt & (1 << 5)) ? 1 : 0);
    usb_debug_printf("PB6  (CS):   %d\r\n",  (GPIOB->idt & (1 << 6)) ? 1 : 0);

    usb_send_str("\r\n=== Analog Frontend ===\r\n");
    usb_debug_printf("PC12 (input route): %d\r\n", (GPIOC->idt & (1 << 12)) ? 1 : 0);
    usb_debug_printf("PE4  (range):       %d\r\n", (GPIOE->idt & (1 << 4))  ? 1 : 0);
    usb_debug_printf("PE5  (atten):       %d\r\n", (GPIOE->idt & (1 << 5))  ? 1 : 0);
    usb_debug_printf("PE6  (atten):       %d\r\n", (GPIOE->idt & (1 << 6))  ? 1 : 0);

    usb_send_str("\r\n=== Gain Resistors ===\r\n");
    usb_debug_printf("PA15 (gain):  %d\r\n", (GPIOA->idt & (1 << 15)) ? 1 : 0);
    usb_debug_printf("PA10 (gain):  %d\r\n", (GPIOA->idt & (1 << 10)) ? 1 : 0);
    usb_debug_printf("PB10 (gain):  %d\r\n", (GPIOB->idt & (1 << 10)) ? 1 : 0);
    usb_debug_printf("PB9  (afe):   %d\r\n", (GPIOB->idt & (1 << 9))  ? 1 : 0);
    usb_debug_printf("PA6  (afe):   %d\r\n", (GPIOA->idt & (1 << 6))  ? 1 : 0);
}

void cmd_mem_read(const char *args)
{
    /* Parse "<addr> [count]" */
    uint32_t addr;
    const char *space = strchr(args, ' ');
    char addr_str[16];

    if (space) {
        int len = space - args;
        if (len >= (int)sizeof(addr_str)) { usb_send_str("ERR: addr too long\r\n"); return; }
        memcpy(addr_str, args, len);
        addr_str[len] = '\0';
    } else {
        strncpy(addr_str, args, sizeof(addr_str) - 1);
        addr_str[sizeof(addr_str) - 1] = '\0';
    }

    if (parse_hex32(addr_str, &addr) != 0) {
        usb_send_str("Usage: mem read <hex_addr> [count]\r\n");
        return;
    }

    uint32_t count = 1;
    /* Checked, not discarded: parse_int() writes *out from strtoul() even when
     * it fails, so `mem read 0x40021000 four` used to set count=0 and print
     * absolutely nothing — indistinguishable from a region that reads back
     * empty. */
    if (space && parse_int(space + 1, &count) != 0) {
        usb_send_str("Usage: mem read <hex_addr> [count]\r\n");
        return;
    }
    if (count > 64) count = 64;

    /* Align to 4 bytes */
    addr &= ~3u;

    for (uint32_t i = 0; i < count; i++) {
        volatile uint32_t *p = (volatile uint32_t *)(addr + i * 4);
        if (i % 4 == 0) usb_debug_printf("0x%08lX:", addr + i * 4);
        usb_debug_printf(" %08lX", *p);
        if (i % 4 == 3 || i == count - 1) usb_send_str("\r\n");
    }
}

void cmd_mem_write(const char *args)
{
    /* Parse "<addr> <value>" */
    uint32_t addr, value;
    const char *space = strchr(args, ' ');
    if (!space) {
        usb_send_str("Usage: mem write <hex_addr> <hex_value>\r\n");
        return;
    }

    char addr_str[16];
    int len = space - args;
    if (len >= (int)sizeof(addr_str)) { usb_send_str("ERR: addr too long\r\n"); return; }
    memcpy(addr_str, args, len);
    addr_str[len] = '\0';

    if (parse_hex32(addr_str, &addr) != 0 || parse_hex32(space + 1, &value) != 0) {
        usb_send_str("Usage: mem write <hex_addr> <hex_value>\r\n");
        return;
    }

    addr &= ~3u;
    *(volatile uint32_t *)addr = value;
    usb_debug_printf("0x%08lX <- 0x%08lX\r\n", addr, value);
}

/*
 * Self-protecting write-primitive bench test (V2 confirmation for the faithful
 * reimpl of the stock W25Q write driver — flash_fs_raw_program/sector_erase/
 * write_block). NON-DESTRUCTIVE by contract:
 *   - addr MUST be 4KB-sector-aligned;
 *   - the ENTIRE 4KB sector must already be erased (all 0xFF) — refuses otherwise,
 *     so it can only ever touch blank flash;
 *   - exercises both write paths (in-place page-program + erase/read-modify-write)
 *     then erases the sector back to 0xFF, restoring the pre-test state exactly.
 * Requires an explicit CONFIRM token: `flash wtest <addr> CONFIRM`.
 */
void cmd_flash_diag(void)
{
    uint8_t sr[4] = {0};
    if (flash_fs_raw_status_diag(sr) != FLASH_FS_OK) { usb_send_str("ERR: status diag\r\n"); return; }
    usb_debug_printf("SR1=0x%02X SR2=0x%02X SR3=0x%02X | SR1-after-WREN=0x%02X\r\n",
                     sr[0], sr[1], sr[2], sr[3]);
    usb_debug_printf("  BP/protect bits (SR1&0x7C)=0x%02X  WEL-after-WREN=%d  BUSY=%d\r\n",
                     sr[0] & 0x7C, (sr[3] >> 1) & 1, sr[0] & 1);
}

void cmd_flash_wtest(const char *args)
{
    /* Lean stack footprint: the usb_dbg task has only 2KB of stack, so this uses a
     * single 64-byte work buffer (NOT 256-byte arrays — that overflowed the task). */
    char abuf[40];
    char *saveptr = NULL;
    uint32_t addr;
    uint8_t b[64];
    const uint32_t TLEN = sizeof(b);   /* 64-byte test window within the sector */

    if (strlen(args) >= sizeof(abuf)) { usb_send_str("Usage: flash wtest <addr> CONFIRM\r\n"); return; }
    strcpy(abuf, args);

    char *t_addr = strtok_r(abuf, " \t", &saveptr);
    char *t_conf = strtok_r(NULL, " \t", &saveptr);
    if (t_addr == NULL || parse_int(t_addr, &addr) != 0) {
        usb_send_str("Usage: flash wtest <addr> CONFIRM\r\n"); return;
    }
    if (t_conf == NULL || strcmp(t_conf, "CONFIRM") != 0) {
        usb_send_str("Refused: append CONFIRM. This writes external flash.\r\n"); return;
    }
    if (addr & 0xFFFu) {
        usb_send_str("Refused: addr must be 4KB-sector-aligned (mask 0xFFF).\r\n"); return;
    }

    /* Safety: the whole 4KB sector must be blank (0xFF) so the restoring erase is
     * guaranteed non-destructive. */
    for (uint32_t off = 0; off < 4096; off += sizeof(b)) {
        if (flash_fs_raw_read_bytes(addr + off, b, sizeof(b)) != FLASH_FS_OK) {
            usb_send_str("ERR: pre-read failed\r\n"); return;
        }
        for (uint32_t i = 0; i < sizeof(b); i++) {
            if (b[i] != 0xFF) {
                usb_debug_printf("Refused: sector not blank (byte 0x%lX = 0x%02X). Pick an erased sector.\r\n",
                                 (unsigned long)(addr + off + i), b[i]);
                return;
            }
        }
    }
    usb_debug_printf("wtest @0x%lX: sector blank, OK to proceed\r\n", (unsigned long)addr);

    flash_regions_logs_forget();         /* raw writes from here: nothing remembered of a log holds */

    /* Path 1: program-in-place (target erased) — ascending pattern. */
    for (uint32_t i = 0; i < TLEN; i++) b[i] = (uint8_t)i;
    if (flash_fs_raw_write_block(addr, b, TLEN) != FLASH_FS_OK) { usb_send_str("ERR: write_block#1\r\n"); goto restore; }
    if (flash_fs_raw_read_bytes(addr, b, TLEN) != FLASH_FS_OK) { usb_send_str("ERR: readback#1\r\n"); goto restore; }
    {
        int bad = -1;
        for (uint32_t i = 0; i < TLEN; i++) if (b[i] != (uint8_t)i) { bad = (int)i; break; }
        if (bad >= 0) {
            usb_debug_printf("FAIL: in-place mismatch @+%d; readback[0..7]=%02X %02X %02X %02X %02X %02X %02X %02X\r\n",
                             bad, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
            goto restore;
        }
    }
    usb_send_str("PASS: page-program (in-place)\r\n");

    /* Path 2: erase + read-modify-write (target now non-0xFF) — inverse pattern. */
    for (uint32_t i = 0; i < TLEN; i++) b[i] = (uint8_t)(0xFF - i);
    if (flash_fs_raw_write_block(addr, b, TLEN) != FLASH_FS_OK) { usb_send_str("ERR: write_block#2\r\n"); goto restore; }
    if (flash_fs_raw_read_bytes(addr, b, TLEN) != FLASH_FS_OK) { usb_send_str("ERR: readback#2\r\n"); goto restore; }
    for (uint32_t i = 0; i < TLEN; i++) if (b[i] != (uint8_t)(0xFF - i)) { usb_send_str("FAIL: erase+RMW mismatch\r\n"); goto restore; }
    usb_send_str("PASS: erase + read-modify-write\r\n");

restore:
    /* Restore: erase the sector back to all-0xFF (its pre-test state). */
    const flash_fs_error_t restored = flash_fs_raw_sector_erase(addr);
    flash_regions_logs_forget();
    if (restored != FLASH_FS_OK) { usb_send_str("ERR: restore erase\r\n"); return; }
    {
        bool blank = true;
        for (uint32_t off = 0; off < 4096 && blank; off += sizeof(b)) {
            if (flash_fs_raw_read_bytes(addr + off, b, sizeof(b)) != FLASH_FS_OK) { blank = false; break; }
            for (uint32_t i = 0; i < sizeof(b); i++) if (b[i] != 0xFF) { blank = false; break; }
        }
        usb_debug_printf("%s: sector restored to 0xFF\r\n", blank ? "PASS" : "FAIL");
    }
}

/*
 * Scope trigger-comparator DAC (faithful reimpl of stock FUN_080018a4 CH1 path).
 *   trig raw <0-4095>     direct 12-bit DAC1 write + software trigger
 *   trig <range> <level>  full cal-formula path; range 0-9, level -100..+100
 * Output appears on PA4 (DAC1). Scope PA4 to verify: V = code/4095 * Vref(~3.3V).
 */
void cmd_scope_trig(const char *args)
{
    char buf[48];
    if (strlen(args) >= sizeof(buf)) { usb_send_str("Usage: trig raw <code> | trig <range> <level>\r\n"); return; }
    strcpy(buf, args);

    char *saveptr = NULL;
    char *t1 = strtok_r(buf, " \t", &saveptr);
    char *t2 = strtok_r(NULL, " \t", &saveptr);

    scope_trigger_dac_init();

    if (t1 != NULL && strcmp(t1, "raw") == 0 && t2 != NULL) {
        uint32_t code = 0;
        if (parse_int(t2, &code) != 0) { usb_send_str("Usage: trig raw <0-4095>\r\n"); return; }
        if (code > 4095) code = 4095;
        scope_trigger_dac_raw((uint16_t)code);
    } else if (t1 != NULL && t2 != NULL) {
        uint32_t r = 0, lv = 0; int level;
        const char *ls = t2;
        int neg = 0;
        if (*ls == '-') { neg = 1; ls++; }
        if (parse_int(t1, &r) != 0 || parse_int(ls, &lv) != 0) {
            usb_send_str("Usage: trig <range 0-9> <level -100..100>\r\n"); return;
        }
        level = neg ? -(int)lv : (int)lv;
        scope_trigger_dac_set((int)r, level);
    } else {
        usb_send_str("Usage: trig raw <code> | trig <range> <level>\r\n");
        return;
    }

    uint16_t code = scope_trigger_dac_last();
    /* Vref assumed 3.3V; mV = code * 3300 / 4095. */
    uint32_t mv = ((uint32_t)code * 3300u) / 4095u;
    usb_debug_printf("DAC1(PA4) = code %u (0x%03X)  ~%lu.%03lu V expected\r\n",
                     code, code, (unsigned long)(mv / 1000), (unsigned long)(mv % 1000));
}

/*
 * CH2 vertical-offset reference: TMR13 CH1 PWM-DAC on PA6.
 *   trig2 raw <0-4095>     direct duty write to TMR13_C1DT
 *   trig2 <range> <level>  same cal formula as CH1 (ripcord contract 38)
 *
 * WHY THIS EXISTS (2026-08-17). CH1's DAC1 (PA4) turned out to be a vertical-
 * OFFSET injector, not a trigger threshold: `fpga scope center` centers CH1 by
 * binary-searching DAC1 until the capture mean lands on 128, and that was
 * bench-validated (648492a). The FPGA's actual trigger level is digital —
 * SPI3 reg 0x08, an ADC code. CH2 has no DAC channel; stock drives its offset
 * from a TMR13 CH1 PWM-DAC on PA6. Our firmware never programmed TMR13, which
 * is the leading explanation for EXP-06: every CH2 mux tap parked at a fixed DC
 * level and railed regardless of drive amplitude, so only one tap was usable.
 *
 * PA6's identity is DECODED, NOT CONFIRMED (HARDWARE_PINOUT.md marks it
 * "candidate, unconfirmed"). The point of this command is to settle that on the
 * bench, with the CH1 DAC1 sweep as the positive control in the same session:
 * if sweeping DAC1 moves CH1's mean but sweeping this does not move CH2's, the
 * pin is wrong and the failure is clean rather than ambiguous.
 *
 * fpga_init() arms TMR13 at boot; scope_trigger_ch2_raw() also initialises
 * it by itself.
 */
void cmd_scope_trig2(const char *args)
{
    char buf[48];
    if (strlen(args) >= sizeof(buf)) { usb_send_str("Usage: trig2 raw <code> | trig2 <range> <level>\r\n"); return; }
    strcpy(buf, args);

    char *saveptr = NULL;
    char *t1 = strtok_r(buf, " \t", &saveptr);
    char *t2 = strtok_r(NULL, " \t", &saveptr);

    scope_trigger_ch2_init();

    if (t1 != NULL && strcmp(t1, "raw") == 0 && t2 != NULL) {
        uint32_t code = 0;
        if (parse_int(t2, &code) != 0) { usb_send_str("Usage: trig2 raw <0-4095>\r\n"); return; }
        if (code > 4095) code = 4095;
        scope_trigger_ch2_raw((uint16_t)code);
    } else if (t1 != NULL && t2 != NULL) {
        uint32_t r = 0, lv = 0; int level;
        const char *ls = t2;
        int neg = 0;
        if (*ls == '-') { neg = 1; ls++; }
        if (parse_int(t1, &r) != 0 || parse_int(ls, &lv) != 0) {
            usb_send_str("Usage: trig2 <range 0-9> <level -100..100>\r\n"); return;
        }
        level = neg ? -(int)lv : (int)lv;
        scope_trigger_ch2_set((int)r, level);
    } else {
        usb_send_str("Usage: trig2 raw <code> | trig2 <range> <level>\r\n");
        return;
    }

    uint16_t code = scope_trigger_ch2_last();
    /* Duty ratio against the stock ARR (4094). The RC-filtered mean at the pin
     * is duty * 3.3V, so the arithmetic matches `trig`'s DAC1 line — but this
     * is a PWM average, not a DAC output, so it is only valid once filtered. */
    uint32_t mv = ((uint32_t)code * 3300u) / 4095u;
    usb_debug_printf("TMR13_C1DT(PA6) = code %u (0x%03X)  duty ~%lu.%03lu V after RC\r\n",
                     code, code, (unsigned long)(mv / 1000), (unsigned long)(mv % 1000));
}

/* `fpga usart [on|off]` — bring USART2 up AFTER config (stock's order) and
 * report the registers back. Coldtrace builds leave it dark; stock's channel
 * configuration command lives on this bus. Prints RX counters so "did anything
 * answer" is a number rather than an impression. */
void cmd_fpga_usart(const char *args)
{
    char buf[160];
    while (*args == ' ') args++;
    if      (strncmp(args, "on",  2) == 0) { meter_link_port_set(true);  vTaskDelay(pdMS_TO_TICKS(METER_PORT_SET_WAIT_MS)); }
    else if (strncmp(args, "off", 3) == 0) { meter_link_port_set(false); vTaskDelay(pdMS_TO_TICKS(METER_PORT_SET_WAIT_MS)); }
    else if (*args) { usb_send_str("usage: fpga usart [on|off]\r\n"); return; }

    uint32_t c1 = fpga_usart_ctrl1();
    snprintf(buf, sizeof(buf),
             "USART2 CTRL1=%08lX BAUDR=%08lX  UEN=%u TE=%u RE=%u RDBFIEN=%u\r\n"
             "  rx_bytes=%u echo_frames=%u\r\n",
             (unsigned long)c1, (unsigned long)fpga_usart_baudr(),
             (unsigned)((c1 >> 13) & 1), (unsigned)((c1 >> 3) & 1),
             (unsigned)((c1 >> 2) & 1),  (unsigned)((c1 >> 5) & 1),
             (unsigned)mlink.rx_byte_count, (unsigned)mlink.echo_count);
    usb_send_str(buf);
}

/* `fpga autowait [ms]` — AUTO-mode budget to wait for a PC0 edge before the
 * free-run fallback read (EXP-42). A read starts a capture; completion pulses
 * PC0; the compiled 25 ms is shorter than the capture at slow timebases. */
void cmd_fpga_autowait(const char *args)
{
    char buf[112];
    while (*args == ' ') args++;
    if (*args) {
        uint32_t ms = 0;
        if (parse_int(args, &ms) != 0 || ms > 60000u) {
            usb_send_str("usage: fpga autowait [ms 0..60000, 0 = derive from timebase]\r\n"); return;
        }
        fpga_acq_auto_wait_set((uint16_t)ms);
    }
    snprintf(buf, sizeof(buf), "acq AUTO waits %u ms for a trigger before an untriggered record (%s, rate idx 0x%02X)\r\n",
             (unsigned)fpga_acq_auto_wait_get(),
             fpga_acq_auto_wait_is_override() ? "override" : "derived from timebase",
             fpga_acq_rate_idx_get());
    usb_send_str(buf);
}

/* `fpga pollgap [ms]` — poll cadence after the poll start (EXP-54). */
void cmd_fpga_pollgap(const char *args)
{
    while (*args == ' ') args++;
    if (*args) {
        uint32_t ms = 0;
        if (parse_int(args, &ms) != 0 || ms < 1u || ms > 1000u) { usb_send_str("usage: fpga pollgap [ms 1..1000]\r\n"); return; }
        fpga_acq_poll_gap_set((uint16_t)ms);
    }
    usb_debug_printf("acq poll gap %u ms; poll starts %u ms after a handover (%s); last handover after %lu poll reads, %lu total\r\n",
                     (unsigned)fpga_acq_poll_gap_get(), (unsigned)fpga_acq_post_edge_get(),
                     "derived, dsp/acq_timing.h",
                     (unsigned long)acq.acq_polls_last, (unsigned long)acq.acq_poll_reads);
}

/* `fpga scope coupling` — READ-ONLY: each channel's coupling label beside the
 * relay pin it is supposed to describe (PD12 CH1 / PD13 CH2, HIGH = DC) and
 * the pin's GPIO mode. Change it with the property chN.coupling (or the keys):
 * that is the path under test, and a second writer here would be a second
 * place for the label and the relay to disagree. */
void cmd_fpga_scope_coupling(const char *args)
{
    (void)args;
    const scope_state_t *ss = scope_state_get();
    for (int ch = 0; ch < 2; ch++) {
        const channel_state_t *c = ch ? &ss->ch2 : &ss->ch1;
        unsigned pin = ch ? 13u : 12u;
        unsigned mode = (unsigned)((GPIOD->cfghr >> ((pin - 8u) * 4u)) & 0xFu);
        unsigned odt = (unsigned)((GPIOD->odt >> pin) & 1u);
        bool gpio_out = (mode >= 1u && mode <= 3u);
        const char *relay = !gpio_out ? "not-gpio" : odt ? "DC" : "AC";
        bool agree = gpio_out && ((c->coupling == COUPLING_DC) == (odt != 0u));
        usb_debug_printf("CH%d label %s  PD%u mode 0x%X odt %u -> relay %s  %s\r\n",
                         ch + 1, coupling_labels[c->coupling], pin, mode, odt, relay,
                         agree ? "AGREE" : "DISAGREE");
    }
}

/* `fpga acqbr [0-7|off]` — SPI3 clock divider the acq task sets before each pair (EXP-46). */
void cmd_fpga_acqbr(const char *args)
{
    while (*args == ' ') args++;
    if (*args) {
        if (strncmp(args, "off", 3) == 0) fpga_acq_read_br_set(0xFF);
        else {
            uint32_t br = 0;
            if (parse_int(args, &br) != 0 || br > 7u) { usb_send_str("usage: fpga acqbr [0-7|off]\r\n"); return; }
            fpga_acq_read_br_set((uint8_t)br);
        }
    }
    if (fpga_acq_read_br_get() == 0xFF) usb_send_str("acq read clock: not set by the task (whatever is in force)\r\n");
    else usb_debug_printf("acq read clock: br=%u (/%u) set before each pair\r\n", fpga_acq_read_br_get(), 2u << fpga_acq_read_br_get());
}

/* Raw SPI3 byte exchange on the shared FPGA bus (defined later in this file). */
uint8_t spi3_raw_xfer(uint8_t tx);

/* `fpga scope zero` — does each channel's record sit where its 0 V is
 * expected? Trace, ground tag and measurements all use one zero, the
 * page formula (scope_measure_zero_for: 100 + pos); the record sits there
 * only if the offset DAC was written for this channel's (bank, range). Prints
 * the expected code, the record's middle-500 mean and the difference in
 * codes, divisions and volts, and the DAC write in force, flagged when it
 * was for another bank or range (scope_vpos leaves the DAC alone where the
 * page has no clean pair). Take it with the input open. */
void cmd_fpga_scope_zero(const char *args)
{
    (void)args;
    const scope_state_t *ss = scope_state_get();
    const volatile uint8_t *bufs[2] = { fpga_get_ch1_buf(), fpga_get_ch2_buf() };
    const uint8_t bank_now = calpage_bank_select(fpga_acq_rate_idx_get(), scope_frontend_channel_mask());
    for (uint8_t ch = 1u; ch <= 2u; ch++) {
        const channel_state_t *cs = (ch == 1u) ? &ss->ch1 : &ss->ch2;
        const uint8_t z = scope_measure_zero_for(scope_vpos_active(), cs->position).v;
        const volatile uint8_t *b = bufs[ch - 1u];
        uint32_t sum = 0;
        for (unsigned i = 262u; i < 762u; i++) sum += b ? b[i] : 0u;
        const int mean_x10 = (int)((sum * 10u + 250u) / 500u);
        const int d_x10 = mean_x10 - 10 * (int)z;
        const float cpd = scope_cal_codes_per_div(ch, cs->vdiv_idx);
        const float vpc = scope_cal_volts_per_count(ch, cs->vdiv_idx);
        const int div_x100 = (cpd > 0.0f) ? (int)((float)d_x10 * 10.0f / cpd) : 0;
        const int mv = (int)((float)d_x10 * 0.1f * vpc * 1000.0f);
        usb_debug_printf("CH%u: en %u range %u pos %d zero %u, record mean %d.%d = %+d.%d cnt "
                         "(%+d.%02d div, %+d mV)\r\n",
                         (unsigned)ch, (unsigned)cs->enabled, (unsigned)cs->vdiv_idx,
                         (int)cs->position, (unsigned)z, mean_x10 / 10, mean_x10 % 10,
                         d_x10 / 10, abs(d_x10 % 10), div_x100 / 100, abs(div_x100 % 100), mv);
        uint8_t bk = 0, rg = 0;
        uint16_t dc = 0;
        if (!scope_vpos_last(ch, &bk, &rg, &dc))
            usb_debug_printf("     dac never written (page %s)\r\n",
                             scope_vpos_active() ? "in use" : "not in use");
        else
            usb_debug_printf("     dac bank %u range %u code %u%s (now bank %u range %u)\r\n",
                             (unsigned)bk, (unsigned)rg, (unsigned)dc,
                             (bk != bank_now || rg != cs->vdiv_idx) ? "  STALE" : "",
                             (unsigned)bank_now, (unsigned)cs->vdiv_idx);
    }
}

void cmd_fpga_scope_freq(const char *args)
{
    uint32_t reps = 10;
    /* Checked: a failed parse_int() still writes 0 into reps, so a bad
     * argument silently ran ONE rep and reported `answered 1/1` as though a
     * single rep had been requested. */
    if (args && *args && parse_int(args, &reps) != 0) {
        usb_send_str("Usage: fpga scope freq [reps 1-100]\r\n");
        return;
    }
    if (reps == 0u) reps = 1u;
    if (reps > 100u) reps = 100u;

    const scope_state_t *ss = scope_state_get();
    const float fs = scope_timebase_sample_rate(ss->timebase_idx);
    const uint8_t in_force = fpga_acq_rate_idx_get();

    usb_debug_printf("timebase 0x%02X -> %lu S/s  (reg 0x01 in force: 0x%02X)\r\n",
                     (unsigned)ss->timebase_idx, (unsigned long)(fs + 0.5f),
                     (unsigned)in_force);

    /* The whole point of printing both: on 2026-08-19 these were found to
     * disagree on a stock boot (display 0x0A, hardware 0x08), which would
     * have made every derived Hz wrong by the ratio of the two rates. A
     * frequency computed from the wrong rate is not worth printing. */
    if (in_force != ss->timebase_idx) {
        usb_send_str("MISMATCH: the display's timebase is not the one the "
                     "hardware is sampling at — refusing to derive a "
                     "frequency. Use `set tb.code <code>`.\r\n");
        return;
    }

    if (fs <= 0.0f) {
        usb_send_str("no trustworthy rate for this code — no frequency is "
                     "derivable (see scope_timebase.h)\r\n");
        return;
    }

    const volatile uint8_t *ch1 = fpga_get_ch1_buf();
    if (!ch1) { usb_send_str("FPGA not initialized\r\n"); return; }

    uint32_t answered = 0;
    for (uint32_t i = 0; i < reps; i++) {
        scope_freq_t r;
        const bool ok = scope_freq_estimate((const uint8_t *)ch1,
                                            FPGA_ADC_BUF_SIZE, fs, &r);
        const uint32_t mhz = (uint32_t)(r.hz * 1000.0f + 0.5f);
        usb_debug_printf("  %2lu  %-8s  %6lu.%03lu Hz  bin %4lu.%02lu  "
                         "sharp %lu.%02lu  win %u\r\n",
                         (unsigned long)i,
                         ok ? "ANSWER" : "refuse",
                         (unsigned long)(mhz / 1000u), (unsigned long)(mhz % 1000u),
                         (unsigned long)r.bin,
                         (unsigned long)((r.bin - (float)(uint32_t)r.bin) * 100.0f),
                         (unsigned long)r.sharpness,
                         (unsigned long)((r.sharpness -
                                          (float)(uint32_t)r.sharpness) * 100.0f),
                         r.window);
        if (ok) answered++;
        usb_delay_ms(60);
    }
    usb_debug_printf("answered %lu/%lu\r\n",
                     (unsigned long)answered, (unsigned long)reps);
}

/* `fpga scope cal` — print what the firmware believes about vertical scale.
 *
 * This exists so the number on the screen can be checked against the number
 * in the source without a rebuild, and so a bench session can see at a glance
 * which ranges are cross-validated and which are only provisional. It reads
 * the table; it cannot change it. Recalibration is a source edit plus a
 * rebuild, deliberately, because a runtime-adjustable gain that nobody
 * records is how an instrument ends up lying with confidence.
 */
void cmd_fpga_scope_cal(void)
{
    /* Per channel: this unit's stock page (nominal ladder / g, scope_cal.h)
     * when `cal page` found a valid amplitude mean, else the compiled table. */
    for (uint8_t ch = 1u; ch <= 2u; ch++) {
        const float g = scope_cal_stock_gain(ch);
        if (g > 0.0f)
            usb_debug_printf("CH%u: this unit's cal page, nominal / g, g=%lu.%04lu\r\n",
                             (unsigned)ch, (unsigned long)g,
                             (unsigned long)((g - (float)(unsigned long)g) * 10000.0f + 0.5f));
        else
            usb_debug_printf("CH%u: compiled table (bench unit #1, EXP-08 2026-08-17)\r\n",
                             (unsigned)ch);
    }
    usb_debug_printf("source scale %d.%03d  nominal counts/div %d (drawn: codes/div)\r\n",
                     (int)SCOPE_CAL_SOURCE_SCALE,
                     (int)((SCOPE_CAL_SOURCE_SCALE - (int)SCOPE_CAL_SOURCE_SCALE)
                           * 1000.0f + 0.5f),
                     (int)SCOPE_CAL_COUNTS_PER_DIV);
    usb_send_str("rng  CH1 uV/ct  CH1 V/div  c/div  CH2 uV/ct  CH2 V/div  c/div  tier\r\n");

    for (uint8_t r = 0; r < SCOPE_CAL_RANGE_COUNT; r++) {
        char l1[12], l2[12];
        scope_cal_range_label_bnc(1u, r, l1, sizeof(l1));   /* BNC: this is the */
        scope_cal_range_label_bnc(2u, r, l2, sizeof(l2));   /* cal table        */

        const scope_cal_tier_t t = scope_cal_get_tier(1u, r);
        const char *tn = (t == SCOPE_CAL_FACTORY)     ? "factory (CH1)"
                       : (t == SCOPE_CAL_MEASURED)    ? "measured"
                       : (t == SCOPE_CAL_PROVISIONAL) ? "provisional"
                                                      : "none (rails)";

        /* Microvolts per count keeps this integer-only — the shell printf is
         * not guaranteed to carry %f on every build. */
        const unsigned c1 = (unsigned)(scope_cal_codes_per_div(1u, r) * 10.0f + 0.5f);
        const unsigned c2 = (unsigned)(scope_cal_codes_per_div(2u, r) * 10.0f + 0.5f);
        usb_debug_printf("%2u  %9lu  %9s  %2u.%u  %9lu  %9s  %2u.%u  %s\r\n",
                         (unsigned)r,
                         (unsigned long)(scope_cal_mv_per_count(1u, r) * 1000.0f + 0.5f),
                         l1, c1 / 10u, c1 % 10u,
                         (unsigned long)(scope_cal_mv_per_count(2u, r) * 1000.0f + 0.5f),
                         l2, c2 / 10u, c2 % 10u,
                         tn);
    }

    usb_debug_printf("table is at the BNC; on-screen volts are at the probe tip: "
                     "probe CH1 x%u  CH2 x%u\r\n",
                     (unsigned)(scope_cal_probe_factor(1u) + 0.5f),
                     (unsigned)(scope_cal_probe_factor(2u) + 0.5f));
    usb_send_str("\r\ntimebase (reg 0x01) -> sample rate\r\n");
    usb_send_str("code    S/s    s/div   tier\r\n");
    for (uint8_t c = 0; c < SCOPE_TIMEBASE_CODE_COUNT; c++) {
        const float fs = scope_timebase_sample_rate(c);
        if (fs <= 0.0f)
            continue;                      /* skip the many unmeasured codes */
        char lbl[12];
        /* Display label (C5 zoom at 0x00-0x03), per-converter record: the
         * merged record reads the same label at these codes. */
        scope_timebase_view_label(c, false, lbl, sizeof(lbl));
        const scope_tb_tier_t t = scope_timebase_get_tier(c);
        usb_debug_printf("0x%02X  %7lu  %7s  %s\r\n",
                         (unsigned)c, (unsigned long)(fs + 0.5f), lbl,
                         (t == SCOPE_TB_MEASURED) ? "measured" : "provisional");
    }
    usb_send_str("codes not listed have no trustworthy rate, for three "
                 "DIFFERENT reasons:\r\n"
                 "  0x06-0x09  INCOHERENT — measured, and all four return the "
                 "same ~1.2-1.6 kS/s\r\n"
                 "             regardless of the code, with reads that do not "
                 "reproduce (EXP-15).\r\n"
                 "  0x0A-0x0C  need a faster source than ours — a statement "
                 "about our bench,\r\n"
                 "             not about the device.\r\n"
                 "  the rest   never measured.\r\n"
                 "See scope_timebase.h\r\n");
}

void cmd_fpga_diag_clear(void)
{
    fpga_diag_clear();
    usb_send_str("FPGA diagnostics cleared\r\n");
}

/*
 * FPGA core store (util/fpga_cores.h) and runtime reload (fpga_reload()).
 *   fpga cores                                every entry, whether its CRC holds, the claim, what the FPGA was sent
 *   fpga cores info <n>                       one entry
 *   fpga cores put <n|auto> <family> <len> <crc32hex> <name>   erase the entry, start an upload
 *   fpga cores data <off> <hex>               <= 48 bytes at the next expected offset
 *   fpga cores pos | end
 *   fpga cores boot <n> on|off                the entry loads at power-on (one entry at most)
 *   fpga cores clear <n>
 *   fpga reload [builtin | core <n> | <family> [auto|stored|builtin]]   PC6 power cycle of the FPGA, then upload
 *     (a bus family: Bus's own loader, fpga_bus_load: the store's newest, then the built-in one, or the one named)
 * (`fpga core`, without the s, is the running capture core's status: shell_scope.c.)
 * <family> is a name (bus, can, capture) or its number. scripts/fpga_put.py drives this;
 * every reply starts "fpga cores:" / "fpga reload:" and a failure says "err".
 */
static fcore_upload_t s_fcore_up;
static char s_fpga_loaded[FCORE_NAME_LEN + 88];   /* "" until a reload: then what the boot upload sent */

static void fcore_tick(void)
{
    health_checkin_self();
    vTaskDelay(1);
}

static int fcore_hexbyte(const char *p)
{
    int v = 0;
    for (int i = 0; i < 2; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= c - '0';
        else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
        else return -1;
    }
    return v;
}

/* Copy the next space-separated word of *p into out (at most cap-1 chars) and
 * step past it; false when there is none or it is longer. */
static bool fcore_word(const char **p, char *out, uint32_t cap)
{
    const char *s = *p;
    while (*s == ' ') s++;
    uint32_t k = 0;
    while (s[k] != '\0' && s[k] != ' ') { if (k + 1u >= cap) return false; out[k] = s[k]; k++; }
    out[k] = '\0';
    *p = s + k;
    return k != 0u;
}

/* An entry number, 0..FCORE_ENTRIES-1. */
static bool fcore_entry_arg(const char *w, uint8_t *entry)
{
    uint32_t v = 0;
    if (*w == '\0') return false;
    for (; *w != '\0'; w++) {
        if (*w < '0' || *w > '9') return false;
        v = v * 10u + (uint32_t)(*w - '0');
        if (v >= FCORE_ENTRIES) return false;
    }
    *entry = (uint8_t)v;
    return true;
}

static const char *fcore_family_label(uint8_t family, char *buf, uint32_t cap)
{
    const char *n = fcore_family_name(family);
    if (n != NULL) return n;
    snprintf(buf, cap, "family %u", (unsigned)family);
    return buf;
}

/* One entry, its payload checked: "<n> empty" / "<n> damaged" / "<n> <family> seq ...". */
static void fcore_print_entry(const char *prefix, uint8_t entry)
{
    fcore_info_t info;
    fcore_status_t st = fcore_info(entry, &info);
    if (st != FCORE_OK) { usb_debug_printf("%s err %s\r\n", prefix, fcore_status_str(st)); return; }
    if (info.state != FCORE_VALID) {
        usb_debug_printf("%s %u %s\r\n", prefix, (unsigned)entry,
                         info.state == FCORE_EMPTY ? "empty" : "damaged (no valid header)");
        return;
    }
    st = fcore_verify(entry, &info, fcore_tick);
    char fb[16];
    usb_debug_printf("%s %u %s seq %lu '%s' %lu B crc %08lX payload %s boot %s\r\n", prefix, (unsigned)entry,
                     fcore_family_label(info.family, fb, sizeof fb), (unsigned long)info.seq, info.name,
                     (unsigned long)info.len, (unsigned long)info.crc,
                     st == FCORE_OK ? "OK" : st == FCORE_ERR_CRC ? "MISMATCH" : fcore_status_str(st),
                     info.boot ? "on" : "off");
}

static void fcore_list(void)
{
    const flash_region_t *r = flash_region_get(FCORE_REGION);
    usb_debug_printf("fpga cores: %u entries of %lu KB @0x%06lX, %s\r\n", (unsigned)FCORE_ENTRIES,
                     (unsigned long)(FCORE_ENTRY_SPAN / 1024u), (unsigned long)(r ? r->start : 0),
                     flash_regions_claimed() ? "claimed (writable)"
                                             : "NOT claimed: read only (flash claim install CONFIRM)");
    for (uint8_t e = 0; e < FCORE_ENTRIES; e++) fcore_print_entry("fpga cores:", e);
    if (s_fpga_loaded[0] == '\0') {
        const char *b = fpga_boot_design();
        const uint8_t live = fpga_boot_live();
        if (live == 2) snprintf(s_fpga_loaded, sizeof s_fpga_loaded, "nothing (boot found a running design that PC6 did not remove; it stays)");
        else if (b)    snprintf(s_fpga_loaded, sizeof s_fpga_loaded, "core '%s' (boot%s)", b, live ? ", after removing a running design" : "");
        else           snprintf(s_fpga_loaded, sizeof s_fpga_loaded, "builtin (boot%s)", live ? ", after removing a running design" : "");
    }
    usb_debug_printf("fpga cores: FPGA was sent: %s\r\n", s_fpga_loaded);
    if (fpga_bus_active()) usb_debug_printf("fpga cores: bus core in: %s\r\n", fpga_bus_core_source());
}

void cmd_fpga_cores(const char *args)
{
    static const char usage[] =
        "Usage: fpga cores [info <n> | put <n|auto> <family> <len> <crc32hex> <name> | data <off> <hex> | pos | end"
        " | boot <n> on|off | clear <n>]\r\n";
    char w[FCORE_NAME_LEN + 2];
    const char *p = args;
    if (!fcore_word(&p, w, sizeof w)) { fcore_list(); return; }
    if (strcmp(w, "info") == 0 || strcmp(w, "clear") == 0) {
        const bool clear = (w[0] == 'c');
        uint8_t entry;
        if (!fcore_word(&p, w, sizeof w) || !fcore_entry_arg(w, &entry) || *p != '\0') { usb_send_str(usage); return; }
        if (!clear) { fcore_print_entry("fpga cores:", entry); return; }
        const fcore_status_t st = fcore_clear(entry);
        if (st == FCORE_OK) usb_debug_printf("fpga cores: ok cleared %u\r\n", (unsigned)entry);
        else usb_debug_printf("fpga cores: err %s\r\n", fcore_status_str(st));
        return;
    }
    if (strcmp(w, "boot") == 0) {
        uint8_t entry;
        if (!fcore_word(&p, w, sizeof w) || !fcore_entry_arg(w, &entry) || !fcore_word(&p, w, sizeof w) ||
            (strcmp(w, "on") != 0 && strcmp(w, "off") != 0) || *p != '\0') { usb_send_str(usage); return; }
        const bool on = (w[1] == 'n');
        const fcore_status_t st = fcore_set_boot(entry, on);
        if (st == FCORE_OK) usb_debug_printf("fpga cores: ok boot %u %s\r\n", (unsigned)entry,
                                             on ? "on (it loads at power-on)" : "off");
        else usb_debug_printf("fpga cores: err %s\r\n", fcore_status_str(st));
        return;
    }
    if (strcmp(w, "put") == 0) {
        uint8_t entry = FCORE_ENTRY_AUTO;
        fcore_family_t fam;
        uint32_t len, crc;
        char *e;
        if (!fcore_word(&p, w, sizeof w) || (strcmp(w, "auto") != 0 && !fcore_entry_arg(w, &entry))) { usb_send_str(usage); return; }
        if (!fcore_word(&p, w, sizeof w) || !fcore_family_parse(w, &fam)) { usb_send_str(usage); return; }
        if (!fcore_word(&p, w, sizeof w)) { usb_send_str(usage); return; }
        len = strtoul(w, &e, 10);
        if (*e != '\0') { usb_send_str(usage); return; }
        if (!fcore_word(&p, w, sizeof w) || strlen(w) > 8u || parse_hex32(w, &crc) != 0) { usb_send_str(usage); return; }
        char name[FCORE_NAME_LEN + 1];
        if (!fcore_word(&p, name, sizeof name) || *p != '\0') { usb_send_str(usage); return; }
        const fcore_status_t st = fcore_put_begin(&s_fcore_up, entry, fam, len, crc, name, fcore_tick);
        if (st == FCORE_OK) usb_debug_printf("fpga cores: ok put entry %u %lu\r\n", (unsigned)s_fcore_up.entry,
                                             (unsigned long)len);
        else usb_debug_printf("fpga cores: err %s\r\n", fcore_status_str(st));
        return;
    }
    if (strcmp(w, "data") == 0) {
        char *e;
        uint32_t off = strtoul(p, &e, 10);
        if (e == p || *e != ' ') { usb_send_str(usage); return; }
        p = e + 1;
        uint8_t buf[FCORE_CHUNK_MAX];
        uint32_t n = 0;
        while (p[0] != '\0' && p[1] != '\0') {
            int b = fcore_hexbyte(p);
            if (b < 0 || n >= sizeof buf) { usb_send_str("fpga cores: err bad hex\r\n"); return; }
            buf[n++] = (uint8_t)b;
            p += 2;
        }
        if (n == 0u || *p != '\0') { usb_send_str("fpga cores: err bad hex\r\n"); return; }
        const fcore_status_t st = fcore_put_data(&s_fcore_up, off, buf, n);
        if (st == FCORE_OK) usb_debug_printf("fpga cores: ok %lu\r\n", (unsigned long)s_fcore_up.received);
        else usb_debug_printf("fpga cores: err %s (expect %lu)\r\n", fcore_status_str(st),
                              (unsigned long)s_fcore_up.received);
        return;
    }
    if (strcmp(w, "pos") == 0 && *p == '\0') {
        usb_debug_printf("fpga cores: pos %lu %s\r\n", (unsigned long)s_fcore_up.received,
                         s_fcore_up.active ? "active" : "idle");
        return;
    }
    if (strcmp(w, "end") == 0 && *p == '\0') {
        fcore_info_t info;
        const fcore_status_t st = fcore_put_end(&s_fcore_up, &info, fcore_tick);
        if (st == FCORE_OK) usb_debug_printf("fpga cores: ok committed entry %u seq %lu\r\n", (unsigned)info.entry,
                                             (unsigned long)info.seq);
        else usb_debug_printf("fpga cores: err %s (nothing committed)\r\n", fcore_status_str(st));
        return;
    }
    usb_send_str(usage);
}

void cmd_fpga_reload(const char *args)
{
    static const char usage[] = "Usage: fpga reload [builtin | core <n> | <family> [auto|stored|builtin]]\r\n";
    char w[FCORE_NAME_LEN + 2];
    const char *p = args;
    bool stored = false;
    fcore_info_t info;
    memset(&info, 0, sizeof info);
    if (fcore_word(&p, w, sizeof w) && strcmp(w, "builtin") != 0) {
        /* Check the whole stored core BEFORE the FPGA loses its supply. */
        fcore_status_t st;
        uint8_t entry;
        fcore_family_t fam;
        if (strcmp(w, "core") == 0) {
            if (!fcore_word(&p, w, sizeof w) || !fcore_entry_arg(w, &entry) || *p != '\0') { usb_send_str(usage); return; }
            st = fcore_verify(entry, &info, fcore_tick);
        } else if (fcore_family_parse(w, &fam)) {
            fcore_pick_t pick = FCORE_PICK_AUTO;
            if (fcore_word(&p, w, sizeof w) && !fcore_pick_parse(w, &pick)) { usb_send_str(usage); return; }
            if (*p != '\0') { usb_send_str(usage); return; }
            if (fam != FCORE_FAMILY_CAPTURE) {       /* a bus family: Bus's own loader (the store, then built in) */
                const char *why = "";
                if (fpga_bus_load(fam, pick, &why)) {
                    snprintf(s_fpga_loaded, sizeof s_fpga_loaded, "%s", fpga_bus_core_source());
                    usb_debug_printf("fpga reload: ok %s\r\n", s_fpga_loaded);
                } else {
                    snprintf(s_fpga_loaded, sizeof s_fpga_loaded, "%s",
                             fpga_core_kind() == FPGA_CORE_CAPTURE ? "builtin (a bus core did not load)" : "unknown");
                    usb_debug_printf("fpga reload: err %s\r\n", why);
                }
                return;
            }
            if (pick == FCORE_PICK_BUILTIN) { usb_send_str(usage); return; }   /* the capture core built in: `builtin` */
            st = fcore_find(fam, &info, fcore_tick);
        } else {
            usb_send_str(usage);
            return;
        }
        if (st != FCORE_OK) {
            usb_debug_printf("fpga reload: err %s (FPGA not touched)\r\n", fcore_status_str(st));
            return;
        }
        stored = true;
    } else if (*p != '\0') {
        usb_send_str(usage);
        return;
    }
    fpga_reload_report_t rep;
    const fpga_reload_status_t rs = stored ? fpga_reload(fcore_payload, &info, info.len, &rep)
                                           : fpga_reload_builtin(FCORE_FAMILY_CAPTURE, &rep);
    switch (rs) {
    case FPGA_RELOAD_OK:
        if (stored) snprintf(s_fpga_loaded, sizeof s_fpga_loaded, "core %u '%s'", (unsigned)info.entry, info.name);
        else        snprintf(s_fpga_loaded, sizeof s_fpga_loaded, "builtin");
        usb_debug_printf("fpga reload: ok %s, %lu B sent, STATUS %08lX (DONE)\r\n", s_fpga_loaded,
                         (unsigned long)rep.sent, (unsigned long)rep.status);
        break;
    case FPGA_RELOAD_NOT_EMPTY:
        usb_debug_printf("fpga reload: err the FPGA did not power down (port answered %08lX, not 0120681B); "
                         "nothing sent, the old design still runs but is not used (unknown until a load identifies one). "
                         "A design with input clamps on (stock) needs a power cycle of the unit.\r\n", (unsigned long)rep.idcode_before);
        break;
    case FPGA_RELOAD_SRC_FAIL:
        snprintf(s_fpga_loaded, sizeof s_fpga_loaded, "nothing (empty)");
        usb_debug_printf("fpga reload: err the core's source failed after %lu B; the FPGA is EMPTY. "
                         "`fpga reload builtin` loads the built-in design.\r\n", (unsigned long)rep.sent);
        break;
    case FPGA_RELOAD_NOT_DONE:
        snprintf(s_fpga_loaded, sizeof s_fpga_loaded, "nothing (empty)");
        usb_debug_printf("fpga reload: err upload sent (%lu B) but DONE is not set, STATUS %08lX; the FPGA is "
                         "EMPTY. `fpga reload builtin` loads the built-in design.\r\n",
                         (unsigned long)rep.sent, (unsigned long)rep.status);
        break;
    case FPGA_RELOAD_NO_MEMORY:
        usb_debug_printf("fpga reload: err no memory to unpack the built-in core (%lu B of heap in one block); "
                         "nothing sent, the design in still runs\r\n", (unsigned long)sizeof(fpga_builtin_src_t));
        break;
    case FPGA_RELOAD_BUSY:
        usb_send_str("fpga reload: err SPI3 busy (another user holds it, or the acquisition task did not park); "
                     "nothing touched, the design in still runs\r\n");
        break;
    default:
        usb_send_str("fpga reload: err not supported by this build's upload variant\r\n");
        break;
    }
}

/* fpga configbb — run the GPIO bit-bang SSPI config on demand (H7 step 1).
 * Fires the SAME bit-bang loader coldtrace uses at boot, but from the shell on
 * guest-bringup-bb, so bit-bang (succeeds) and hardware-SPI (`fpga reinit`, fails)
 * run from ONE build with identical off-SPI pin state. If bit-bang hits DONE_FINAL
 * here, the wall is in the SPI3 clocking character (LA-diffable), not off-bus.
 * Needs a cold/open port (power-cycle first); a successful config CLOSES the port,
 * so re-run only after another power cycle. */
void cmd_fpga_configbb(void)
{
    /* the upload replaces the design under the acquisition task: it is parked for it (fpga_bitbang_config_sequence) */
    if (!fpga_acq_pause()) {
        usb_send_str("ERR: SPI3 busy (the acquisition task would not park); nothing sent\r\n");
        return;
    }
    usb_send_str("bit-bang SSPI config (05-less V0.4 framing) — firing...\r\n");
    (void)fpga_bitbang_upload_capture();
    fpga_acq_resume();
    uint32_t sr = fpga_cfg_status();
    usb_debug_printf("post-upload STATUS(0x41): %02X %02X %02X %02X (raw=%08lX)\r\n",
                     fboot.cfg_status_reg[0], fboot.cfg_status_reg[1],
                     fboot.cfg_status_reg[2], fboot.cfg_status_reg[3], sr);
    usb_debug_printf("  DONE_FINAL(bit13)=%s  flags:%s%s%s%s\r\n",
                     (sr & (1u << GOWIN_STATUS_DONE_BIT)) ? "YES -- CONFIG TOOK" : "no -- the wall",
                     (sr & (1u << 0))  ? " CRC_ERR" : "",
                     (sr & (1u << 2))  ? " ID_FAIL" : "",
                     (sr & (1u << 12)) ? " GWVLD"   : "",
                     (sr & (1u << 15)) ? " READY"   : "");
    usb_debug_printf("  close IDCODE(0x11)=%s (silent=port CLOSED=configured)\r\n",
                     fboot.probe_id_bit_close == 0 ? "0x0120681B ANSWERS (still open)"
                                                  : "silent/unanchored");
}

void cmd_fpga_meter_reinit(const char *args)
{
    extern volatile uint8_t meter_submode;
    uint32_t submode = meter_submode;

    if (args && *args) {
        if (parse_int(args, &submode) != 0 || submode >= METER_SUBMODE_COUNT) {
            usb_debug_printf("Usage: fpga meter reinit [0-%u]\r\n",
                             (unsigned)(METER_SUBMODE_COUNT - 1));
            return;
        }
    }

    /* The function is a property (meter.func): set through the input task.
     * With the meter link up that set has the meter task switch the function
     * in the background, so wait for it to finish before the transport is
     * re-initialised from here: one actor on the meter link at a time. */
    if (submode != meter_submode) {
        if (!model_shell_request(PROP_ID_METER_FUNC, (int32_t)submode)) return;
        int left = 300;                             /* 6 s: a transition takes up to ~4.5 s */
        while (left-- > 0 && (fpga_meter_mode_request_pending() || fpga_meter_transition_busy()))
            vTaskDelay(pdMS_TO_TICKS(20));
        if (fpga_meter_mode_request_pending() || fpga_meter_transition_busy()) {
            usb_send_str("Meter still switching function after 6 s: not re-initialised\r\n");
            return;
        }
    }
    fpga_meter_reinit((uint8_t)submode);
    usb_debug_printf("Meter reinit complete: submode %lu (%s)\r\n",
                     submode, meter_submode_name((uint8_t)submode));
}

void cmd_spi3_read(const char *args)
{
    uint32_t len = 64;
    /* Checked: `spi3 read all` used to set len = 0 and print
     * "CH1 buffer (0 bytes):" with nothing under it — an empty dump that is
     * indistinguishable from a genuinely empty capture, from the one command
     * whose header comment is about exactly that confusion. */
    if (args && *args && parse_int(args, &len) != 0) {
        usb_send_str("Usage: spi3 read [len]\r\n");
        return;
    }
    if (len > FPGA_ADC_BUF_SIZE) len = FPGA_ADC_BUF_SIZE;

    const volatile uint8_t *ch1 = fpga_get_ch1_buf();
    if (!ch1) {
        usb_send_str("FPGA not initialized\r\n");
        return;
    }

    /*
     * SNAPSHOT FIRST. This used to hex-print `ch1[i]` straight out of the live
     * acquisition buffer, one byte at a time, interleaved with USB output — so
     * a full 1024-byte dump walked the buffer for ~270 ms while the acq task
     * refilled it every ~29 ms, rewriting it about nine times underneath.
     *
     * The records that came out were spliced, and it was not subtle: 11 of 12
     * consecutive dumps of one unchanged 500 Hz tone were spectrally torn
     * (mean sharpness 0.520), against 7 of 12 for `spi3 opread`, which already
     * snapshots. The tearing rate tracks READ DURATION, which is the signature
     * of the reader, not the device.
     *
     * That artifact reached a published conclusion — EXP-16 originally reported
     * "a fifth to a half of capture records are torn" as a property of
     * acquisition. It was a property of this loop. Corrected 2026-08-19.
     *
     * Copy under one pass, then print at leisure. The shared shell scratch
     * (file scope) rather than the stack: this runs on the shell task and 1 KB
     * is more than it should borrow.
     */
    uint8_t *snap = shell_bus_scratch;
    for (uint32_t i = 0; i < len; i++)
        snap[i] = ch1[i];

    usb_debug_printf("CH1 buffer (%lu bytes):\r\n", len);
    for (uint32_t i = 0; i < len; i++) {
        if (i % 16 == 0) usb_debug_printf("%04lX:", i);
        usb_debug_printf(" %02X", snap[i]);
        if (i % 16 == 15 || i == len - 1) usb_send_str("\r\n");
    }
}

static void spi3_frame_dump(const char *name, const uint8_t *buf)
{
    usb_debug_printf("%s (%u bytes):\r\n", name, (unsigned)FPGA_ADC_BUF_SIZE);
    for (uint32_t i = 0; i < FPGA_ADC_BUF_SIZE; i++) {
        if (i % 16 == 0) usb_debug_printf("%04lX:", i);
        usb_debug_printf(" %02X", buf[i]);
        if (i % 16 == 15) usb_send_str("\r\n");
    }
}

/* spi3 frame — one COHERENT two-channel snapshot of the acquisition buffers,
 * plus the render-path facts a host needs to reproduce what the screen shows:
 * the frame generation (proves successive grabs are distinct captures) and
 * the soft-trigger offset computed by the RENDERER'S OWN code
 * (scope_ui_soft_trigger_offset), not a host-side replica.
 *
 * Coherence: the acq task commits CH1+CH2 atomically under acq_frame_gen
 * (odd = commit in progress), so a copy bracketed by an unchanged EVEN
 * generation is one capture on both channels — which is what makes the
 * CH1-vs-CH2 relative-phase measurement valid.
 * Touches RAM only (no SPI3), so acq stays live, same as `spi3 read`. */
void cmd_spi3_frame(void)
{
    const volatile uint8_t *c1 = fpga_get_ch1_buf();
    const volatile uint8_t *c2 = fpga_get_ch2_buf();
    if (!c1 || !c2) {
        usb_send_str("FPGA not initialized\r\n");
        return;
    }

    uint8_t *s1 = shell_bus_scratch;
    uint8_t *s2 = shell_bus_scratch + FPGA_ADC_BUF_SIZE;
    uint32_t g0 = 0, g1 = 1;
    rec_geom_t geom = *fpga_acq_record_geom();
    for (uint8_t tries = 0; tries < 8; tries++) {
        g0 = fpga_acq_frame_generation();
        if (g0 & 1u) {                      /* mid-commit: wait it out */
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        for (uint32_t i = 0; i < FPGA_ADC_BUF_SIZE; i++) s1[i] = c1[i];
        for (uint32_t i = 0; i < FPGA_ADC_BUF_SIZE; i++) s2[i] = c2[i];
        geom = *fpga_acq_record_geom();     /* the snapshot's own length and trigger index */
        g1 = fpga_acq_frame_generation();
        if (g1 == g0) break;
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    const scope_state_t *ss = scope_state_get();
    uint8_t src_ch = (ss && ss->trigger.source == TRIG_SRC_CH2) ? 2u : 1u;
    int16_t tx = -1; uint8_t anchor = 0; bool exact = false;
    uint16_t off = scope_ui_soft_trigger_offset((src_ch == 2u) ? s2 : s1, &tx, &anchor, &exact);

    /* L: columns per sample of the window (fast-code zoom, parity C5); the
     * window shows record positions off + x / L, x = 0..300. R: record
     * samples per column x 1000 (1000 / L). L=0: a held record re-sampled at
     * R about column tx (zoom while paused, C14); off is then the
     * one-sample-per-column window the pivot sample (off + tx) comes from.
     * n, trig: the record's geometry (dsp/rec_geom.h): its length and the
     * index of its trigger crossing, n - P (-1: none, e.g. a forced record).
     * acq: what the record holds, from its own header. A peak record's n and
     * trig count words, off and R points (one per column): points=n/2, and
     * tpoint the crossing point (its min word is trig); the dumps below are
     * its words, min then max of each point. */
    usb_debug_printf("FRAME gen=%lu coherent=%u src=CH%u off=%u soft=%u tx=%d anchor=%u ord=%u L=%u R=%lu exact=%u n=%u trig=%d acq=%s points=%u tpoint=%d\r\n",
                     (unsigned long)g1,
                     (unsigned)(g1 == g0 && !(g0 & 1u)),
                     (unsigned)src_ch, (unsigned)off,
                     (unsigned)(ss ? (ss->soft_trigger ? 1 : 0) : 0),
                     (int)tx, (unsigned)anchor,
                     (unsigned)fpga_acq_record_time_ordered(),
                     (unsigned)scope_ui_view_factor(),
                     (unsigned long)scope_ui_view_ratio(),
                     (unsigned)exact, (unsigned)geom.n, rec_geom_has_trig(&geom) ? (int)geom.trig : -1,
                     rec_geom_is_peak(&geom) ? "peak" : "normal", (unsigned)rec_geom_points(&geom),
                     rec_geom_has_trig(&geom) ? (int)rec_geom_trig_point(&geom) : -1);
    spi3_frame_dump("CH1", s1);
    spi3_frame_dump("CH2", s2);
}

/* lcd [selftest]: panel health (util/lcd_health.h). selftest sends the
 * ST7789 a software reset (0x01), the state seen once on unit #2, so the
 * display task's check has to find it and recover within ~2 s. */
void cmd_lcd(const char *args)
{
    while (*args == ' ') args++;
    if (strncmp(args, "selftest", 8) == 0) {
        taskENTER_CRITICAL();
        lcd_write_cmd(0x01);
        taskEXIT_CRITICAL();
        usb_debug_printf("lcd: software reset sent; the health check should repaint within ~2 s\r\n");
        return;
    }
    taskENTER_CRITICAL();
    const uint8_t pm = lcd_read_power_mode();
    taskEXIT_CRITICAL();
    const lcd_health_t h = g_lcd_health;
    usb_debug_printf("lcd: power mode now 0x%02X (%s) | checks %lu bad %lu re-inits %lu",
                     pm, lcd_health_pm_ok(pm) ? "ok" : "NOT ok",
                     (unsigned long)h.checks, (unsigned long)h.bad_reads, (unsigned long)h.events);
    if (h.events)
        usb_debug_printf(" | last at %lu ms, pm 0x%02X, mode %u, %lu ms after key 0x%X, buzzer %u, backlight %u",
                         (unsigned long)h.last_event_ms, h.event_pm, h.event_mode,
                         (unsigned long)h.event_since_key_ms, (unsigned)h.event_key,
                         (unsigned)h.event_buzzer, (unsigned)h.event_backlight);
    usb_debug_printf("\r\n");
}

/* `lcd scroll TFA VSA BFA SSA` | `lcd scroll off` — an EXPERIMENT, in no
 * automatic path. The ST7789V's vertical scroll (VSCRDEF 0x33: top fixed
 * area, scroll area, bottom fixed area, in gate lines, summing to the
 * panel's LCD_SCROLL_LINES; VSCSAD 0x37: the line shown first in the scroll
 * area). It moves the panel's scan over its frame memory, not the memory, so
 * neither the screenshot shadow nor `lcd readback` sees it: only the glass
 * does. To see on the glass which way the panel scrolls in our landscape
 * mapping (MADCTL MV=1) and whether it tears. `off` sets the start back
 * to 0 and NORON (0x13) leaves the scroll mode. Display task, between two
 * of its frames (display_call_sync). */
#define LCD_SCROLL_LINES  320u      /* the ST7789V's gate lines (the panel's long side) */
#define ST7789_VSCRDEF    0x33u
#define ST7789_VSCSAD     0x37u
typedef struct { uint32_t tfa, vsa, bfa, ssa; bool off; uint32_t step, period_ms, turns; } lcd_scroll_ctx_t;

static void lcd_data16(uint32_t v)
{
    lcd_write_data8((uint8_t)(v >> 8));
    lcd_write_data8((uint8_t)v);
}

static void lcd_scroll_run(void *vc)
{
    const lcd_scroll_ctx_t *c = (const lcd_scroll_ctx_t *)vc;
    if (!c->off) {
        lcd_write_cmd(ST7789_VSCRDEF);
        lcd_data16(c->tfa); lcd_data16(c->vsa); lcd_data16(c->bfa);
    }
    lcd_write_cmd(ST7789_VSCSAD);
    lcd_data16(c->ssa);
    if (c->off) lcd_write_cmd(ST7789_NORON);
}

/* `lcd scroll sweep STEP MS TURNS`: the whole glass scrolled by STEP lines
 * every MS ms for TURNS turns, then back to normal, all on the display task
 * (the picture holds still meanwhile): the scroll at the pace a display
 * would use it, to watch for tearing. */
static void lcd_scroll_sweep_run(void *vc)
{
    const lcd_scroll_ctx_t *c = (const lcd_scroll_ctx_t *)vc;
    lcd_write_cmd(ST7789_VSCRDEF);
    lcd_data16(0u); lcd_data16(LCD_SCROLL_LINES); lcd_data16(0u);
    for (uint32_t s = 0; s < c->turns * LCD_SCROLL_LINES; s += c->step) {
        lcd_write_cmd(ST7789_VSCSAD);
        lcd_data16(s % LCD_SCROLL_LINES);
        health_checkin_self();
        vTaskDelay(pdMS_TO_TICKS(c->period_ms));
    }
    lcd_write_cmd(ST7789_VSCSAD);
    lcd_data16(0u);
    lcd_write_cmd(ST7789_NORON);
}

void cmd_lcd_scroll(const char *args)
{
    static const char usage[] = "usage: lcd scroll TFA VSA BFA SSA (TFA+VSA+BFA = 320) | lcd scroll sweep STEP MS TURNS | lcd scroll off\r\n";
    lcd_scroll_ctx_t c = { 0, LCD_SCROLL_LINES, 0, 0, false, 0, 0, 0 };
    while (*args == ' ') args++;
    if (strncmp(args, "sweep", 5) == 0) {
        static lcd_scroll_ctx_t sw;         /* outlives a wait that times out */
        unsigned long st, ms, tu;
        if (sscanf(args + 5, "%lu %lu %lu", &st, &ms, &tu) != 3 || st == 0u || st >= LCD_SCROLL_LINES ||
            ms == 0u || tu == 0u) {
            usb_send_str("usage: lcd scroll sweep STEP MS TURNS\r\n");
            return;
        }
        sw.step = st; sw.period_ms = ms; sw.turns = tu;
        const uint32_t steps = (uint32_t)((tu * LCD_SCROLL_LINES + st - 1u) / st);
        if (!display_call_sync(lcd_scroll_sweep_run, &sw, steps * (uint32_t)ms + 1000u)) {
            usb_send_str("lcd scroll sweep: the display task did not finish in time\r\n");
            return;
        }
        usb_debug_printf("lcd scroll sweep: %lu steps of %lu lines every %lu ms, done\r\n",
                         (unsigned long)steps, st, ms);
        return;
    }
    if (strncmp(args, "off", 3) == 0) {
        c.off = true;
    } else {
        uint32_t v[4];
        char buf[48], *save = NULL, *tok;
        unsigned k = 0;
        if (strlen(args) >= sizeof buf) { usb_send_str(usage); return; }
        strcpy(buf, args);
        for (tok = strtok_r(buf, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save)) {
            if (k >= 4u || parse_int(tok, &v[k]) != 0) { usb_send_str(usage); return; }
            k++;
        }
        if (k != 4u || v[0] + v[1] + v[2] != LCD_SCROLL_LINES || v[3] < v[0] || v[3] >= v[0] + v[1]) {
            usb_send_str(usage);
            return;
        }
        c.tfa = v[0]; c.vsa = v[1]; c.bfa = v[2]; c.ssa = v[3];
    }
    if (!display_call_sync(lcd_scroll_run, &c, 500u)) {
        usb_send_str("lcd scroll: the display task did not take it in 500 ms; nothing sent\r\n");
        return;
    }
    if (c.off) usb_send_str("lcd scroll: off\r\n");
    else usb_debug_printf("lcd scroll: TFA %lu VSA %lu BFA %lu, start %lu\r\n", (unsigned long)c.tfa,
                          (unsigned long)c.vsa, (unsigned long)c.bfa, (unsigned long)c.ssa);
}

/* `lcd te scan MS` — an EXPERIMENT, in no automatic path: is the ST7789V's
 * tearing-effect output (TE, a pulse in each frame's blanking) wired to a
 * pin of the MCU? Counts the level changes of every pin of ports A..E over
 * MS ms with TE off (TEOFF 0x34), then with TE on, blanking only (TEON 0x35
 * mode 0), then turns it off again. A pin that changes about twice per
 * panel frame with TE on and not with it off is TE. Reads only (the ports'
 * input registers); display task, so nothing draws meanwhile. */
#define ST7789_TEOFF      0x34u
#define ST7789_TEON       0x35u
#define TE_SCAN_PORTS     5u                                  /* GPIOA..GPIOE */
#define TE_SCAN_PORT0     0x40010800u                         /* GPIOA (GD32F30x / STM32F1 map) */
#define TE_SCAN_PORT_STEP 0x400u
#define TE_SCAN_IDR       0x08u                               /* input data register */
#define TE_SCAN_PINS      16u
typedef struct { uint32_t ms; uint16_t n[2][TE_SCAN_PORTS][TE_SCAN_PINS]; uint32_t samples[2]; } te_scan_ctx_t;

static void te_count(te_scan_ctx_t *c, unsigned pass)
{
    uint16_t prev[TE_SCAN_PORTS];
    for (unsigned p = 0; p < TE_SCAN_PORTS; p++)
        prev[p] = (uint16_t)*(volatile uint32_t *)(TE_SCAN_PORT0 + p * TE_SCAN_PORT_STEP + TE_SCAN_IDR);
    const TickType_t t0 = xTaskGetTickCount();
    while ((xTaskGetTickCount() - t0) < pdMS_TO_TICKS(c->ms)) {
        for (unsigned p = 0; p < TE_SCAN_PORTS; p++) {
            const uint16_t v = (uint16_t)*(volatile uint32_t *)(TE_SCAN_PORT0 + p * TE_SCAN_PORT_STEP + TE_SCAN_IDR);
            uint16_t d = (uint16_t)(v ^ prev[p]);
            prev[p] = v;
            for (unsigned b = 0; d; b++, d >>= 1)
                if (d & 1u) c->n[pass][p][b]++;
        }
        c->samples[pass]++;
    }
}

static void te_scan_run(void *vc)
{
    te_scan_ctx_t *c = (te_scan_ctx_t *)vc;
    lcd_write_cmd(ST7789_TEOFF);
    te_count(c, 0u);
    health_checkin_self();
    lcd_write_cmd(ST7789_TEON);
    lcd_write_data8(0u);                    /* mode 0: V-blanking only */
    te_count(c, 1u);
    lcd_write_cmd(ST7789_TEOFF);
}

void cmd_lcd_te_scan(const char *args)
{
    static te_scan_ctx_t c;                 /* outlives a wait that times out */
    unsigned long ms = 0;
    if (sscanf(args, "%lu", &ms) != 1 || ms == 0u || ms > 2000u) {
        usb_send_str("usage: lcd te scan MS (1..2000)\r\n");
        return;
    }
    memset(&c, 0, sizeof c);
    c.ms = ms;
    if (!display_call_sync(te_scan_run, &c, 2u * ms + 1000u)) {
        usb_send_str("lcd te scan: the display task did not finish in time\r\n");
        return;
    }
    usb_debug_printf("lcd te scan: %lu ms each, %lu / %lu samples (TE off / on); pins that changed:\r\n",
                     ms, (unsigned long)c.samples[0], (unsigned long)c.samples[1]);
    for (unsigned p = 0; p < TE_SCAN_PORTS; p++)
        for (unsigned b = 0; b < TE_SCAN_PINS; b++)
            if (c.n[0][p][b] || c.n[1][p][b])
                usb_debug_printf("  P%c%u: off %u, on %u\r\n", (char)('A' + p), b,
                                 (unsigned)c.n[0][p][b], (unsigned)c.n[1][p][b]);
    usb_send_str("lcd te scan: done\r\n");
}

/* `lcd scanline` — an EXPERIMENT, in no automatic path: the ST7789V's
 * Read Scan Line (RDSCL 0x45: a dummy read, then bits 9:8 and 7:0 of the
 * gate line being scanned), read SCANLINE_READS times in a row, timed by
 * the cycle counter: the range of lines, how long a frame takes (between
 * two wraps of the line), and how long one read takes. With no TE pin wired
 * (`lcd te scan`), this is how a scroll could be timed to the panel's scan.
 * Display task. */
#define ST7789_RDSCL      0x45u
#define SCANLINE_READS    4000u
typedef struct { uint32_t lo, hi, wraps, first_wrap, last_wrap, t_end; uint16_t s[8]; } scanline_ctx_t;

static uint16_t lcd_scanline(void)
{
    lcd_write_cmd(ST7789_RDSCL);
    (void)*LCD_DATA_ADDR;
    const uint16_t h = (uint16_t)(*LCD_DATA_ADDR & 0xFFu);
    const uint16_t l = (uint16_t)(*LCD_DATA_ADDR & 0xFFu);
    return (uint16_t)((h << 8) | l);
}

static void scanline_run(void *vc)
{
    scanline_ctx_t *c = (scanline_ctx_t *)vc;
    c->lo = UINT32_MAX;
    uint16_t prev = 0;
    const uint32_t t0 = DWT->CYCCNT;
    for (uint32_t i = 0; i < SCANLINE_READS; i++) {
        const uint16_t v = lcd_scanline();
        const uint32_t t = DWT->CYCCNT - t0;
        if (i < 8u) c->s[i] = v;
        if (v < c->lo) c->lo = v;
        if (v > c->hi) c->hi = v;
        if (i > 0u && v + 64u < prev) {             /* the line went back to the top: a new frame */
            if (c->wraps == 0u) c->first_wrap = t;
            c->last_wrap = t;
            c->wraps++;
        }
        prev = v;
    }
    c->t_end = DWT->CYCCNT - t0;
}

void cmd_lcd_scanline(const char *args)
{
    (void)args;
    static scanline_ctx_t c;                /* outlives a wait that times out */
    memset(&c, 0, sizeof c);
    if (!display_call_sync(scanline_run, &c, 1000u)) {
        usb_send_str("lcd scanline: the display task did not finish in time\r\n");
        return;
    }
    const uint32_t mhz = system_core_clock / 1000000u;
    usb_debug_printf("lcd scanline: %u reads in %lu us (%lu ns a read); lines %lu..%lu; first: %u %u %u %u %u %u %u %u\r\n",
                     (unsigned)SCANLINE_READS, (unsigned long)(c.t_end / mhz),
                     (unsigned long)(c.t_end * 1000u / mhz / SCANLINE_READS), (unsigned long)c.lo,
                     (unsigned long)c.hi, c.s[0], c.s[1], c.s[2], c.s[3], c.s[4], c.s[5], c.s[6], c.s[7]);
    if (c.wraps >= 2u)
        usb_debug_printf("lcd scanline: %lu wraps, a frame every %lu us\r\n", (unsigned long)c.wraps,
                         (unsigned long)((c.last_wrap - c.first_wrap) / mhz / (c.wraps - 1u)));
    else
        usb_debug_printf("lcd scanline: %lu wraps (too few to time a frame)\r\n", (unsigned long)c.wraps);
}

/* `lcd readback [x y w h] [w565]` — an EXPERIMENT, in no automatic path.
 * Reads the window back from the panel's frame memory (lcd_readback_row:
 * RAMRD, 18-bit packed by default, `w565` for one word per pixel), CRC32s
 * it as RGB565 (little-endian, row by row) next to the same window of the
 * screenshot shadow expanded through its palette as the screenshot does,
 * and counts the pixels that differ. Nothing is stored. To decide whether
 * the 38,400 B shadow could go and screenshots read the glass instead.
 *
 * Exclusion: the read runs on the display task, the only task that touches
 * the LCD, between two of its frames (display_call_sync, as a screenshot is
 * taken); this handler only waits and prints. Each row is still read with
 * the scheduler suspended (one row, ~0.3-0.5 ms), and the display task checks
 * in with the health monitor every 32 rows. Interrupts stay on. */
typedef struct {
    uint32_t crc_g, crc_s, diff, n;
    uint16_t g[4], s[4], raw[4];
    const uint8_t  *bits;
    const uint16_t *pal;
    uint16_t page;
    uint16_t x, y, w, h;        /* the window */
    uint8_t  fmt;
    uint32_t ms;                /* how long the read took */
} lcd_rb_ctx_t;

static void lcd_rb_px(uint16_t x, uint16_t y, uint16_t g, uint16_t raw, void *vc)
{
    lcd_rb_ctx_t *c = (lcd_rb_ctx_t *)vc;
    uint8_t idx = 0;
    if (y >= c->page && y < (uint32_t)c->page + LCD_SHADOW_HEIGHT) {
        const uint8_t byte = c->bits[(uint32_t)(y - c->page) * LCD_SHADOW_STRIDE + (x >> 1)];
        idx = (x & 1u) ? (byte & 0x0Fu) : (byte >> 4);
    }
    const uint16_t s = c->pal[idx & 0x0Fu];
    const uint8_t gb[2] = { (uint8_t)g, (uint8_t)(g >> 8) }, sb[2] = { (uint8_t)s, (uint8_t)(s >> 8) };
    c->crc_g = crc32_update(c->crc_g, gb, 2);
    c->crc_s = crc32_update(c->crc_s, sb, 2);
    if (g != s) c->diff++;
    if (c->n < 4u) { c->g[c->n] = g; c->s[c->n] = s; c->raw[c->n] = raw; }
    c->n++;
}

/* The read itself: display task (display_call_sync). */
static void lcd_rb_run(void *vc)
{
    lcd_rb_ctx_t *c = (lcd_rb_ctx_t *)vc;
    const TickType_t t0 = xTaskGetTickCount();
    for (uint32_t r = 0; r < c->h; r++) {
        vTaskSuspendAll();
        lcd_readback_row(c->x, (uint16_t)(c->y + r), c->w, c->fmt, lcd_rb_px, c);
        (void)xTaskResumeAll();
        if ((r & 31u) == 31u) health_checkin_self();
    }
    c->ms = (uint32_t)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS);
}

void cmd_lcd_readback(const char *args)
{
    static const char usage[] = "usage: lcd readback [x y w h] [w565]\r\n";
    uint32_t v[4] = { 0, 0, LCD_WIDTH, LCD_HEIGHT };
    uint8_t fmt = LCD_RB_PACKED18;
    char buf[48], *save = NULL, *tok;
    unsigned k = 0;
    if (strlen(args) >= sizeof buf) { usb_send_str(usage); return; }
    strcpy(buf, args);
    for (tok = strtok_r(buf, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save)) {
        if (strcmp(tok, "w565") == 0) { fmt = LCD_RB_WORD565; continue; }
        if (k >= 4u || parse_int(tok, &v[k]) != 0) { usb_send_str(usage); return; }
        k++;
    }
    if ((k != 0u && k != 4u) || v[2] == 0u || v[3] == 0u || v[0] + v[2] > LCD_WIDTH ||
        v[1] + v[3] > LCD_HEIGHT) {
        usb_send_str(usage);
        return;
    }
    lcd_rb_ctx_t c;
    memset(&c, 0, sizeof c);
    c.bits = lcd_shadow_bits();
    c.pal = lcd_shadow_palette_get();
    c.page = lcd_shadow_page_y();
    c.x = (uint16_t)v[0]; c.y = (uint16_t)v[1]; c.w = (uint16_t)v[2]; c.h = (uint16_t)v[3];
    c.fmt = fmt;

    if (!display_call_sync(lcd_rb_run, &c, 500u)) {
        usb_send_str("lcd readback: the display task did not take the read in 500 ms; nothing read\r\n");
        return;
    }
    const uint32_t ms = c.ms;

    usb_debug_printf("lcd readback x=%lu y=%lu w=%lu h=%lu fmt=%s: %lu px in %lu ms\r\n",
                     (unsigned long)v[0], (unsigned long)v[1], (unsigned long)v[2], (unsigned long)v[3],
                     fmt == LCD_RB_WORD565 ? "w565" : "packed18", (unsigned long)c.n, (unsigned long)ms);
    usb_debug_printf("  glass  crc32 %08lX\r\n  shadow crc32 %08lX  %s, %lu px differ\r\n",
                     (unsigned long)c.crc_g, (unsigned long)c.crc_s,
                     c.crc_g == c.crc_s ? "MATCH" : "differ", (unsigned long)c.diff);
    usb_send_str("  first px (glass rgb565 / raw word / shadow rgb565):");
    for (unsigned i = 0; i < 4u && i < c.n; i++)
        usb_debug_printf(" %04X/%04X/%04X", (unsigned)c.g[i], (unsigned)c.raw[i], (unsigned)c.s[i]);
    usb_send_str("\r\n");
}

/* Inline SPI3 exchange using raw registers (usb_debug.c can't see static spi3_xfer) */
uint8_t spi3_raw_xfer(uint8_t tx)
{
    volatile uint32_t *sts = (volatile uint32_t *)0x40003C08;  /* SPI3_STS */
    volatile uint32_t *dt  = (volatile uint32_t *)0x40003C0C;  /* SPI3_DT */
    uint32_t timeout;

    timeout = 100000;
    while (!(*sts & 0x02) && --timeout);  /* Wait TXE */
    if (timeout == 0) return 0xEE;  /* Distinguish timeout from FPGA 0xFF */
    *dt = tx;

    timeout = 100000;
    while (!(*sts & 0x01) && --timeout);  /* Wait RXNE */
    if (timeout == 0) return 0xEE;
    return (uint8_t)*dt;
}

/* spi3 xfer <hex...> — send an arbitrary MOSI byte sequence over SPI3 with
 * software CS and dump the MISO bytes clocked back. This is the generic
 * primitive needed to replay ripcord's literal command frames — e.g.
 * "spi3 xfer 04" to test whether a command-FIRST byte (which our acquisition
 * path never sends) wakes the FPGA, or "spi3 xfer 05" for the ID query.
 * CS (PB6) is asserted LOW only after every byte parses, and is ALWAYS
 * deasserted on exit so the FPGA slave is never left gated off. */
#define SPI3_XFER_MAX 64
void cmd_spi3_xfer(const char *args)
{
    uint8_t tx[SPI3_XFER_MAX];
    uint8_t rx[SPI3_XFER_MAX];
    char buf[200];
    char *saveptr = NULL;
    char *tok;
    uint32_t n = 0;

    if (strlen(args) >= sizeof(buf)) { usb_send_str("ERR: line too long\r\n"); return; }
    strcpy(buf, args);

    for (tok = strtok_r(buf, " \t", &saveptr); tok; tok = strtok_r(NULL, " \t", &saveptr)) {
        char *end;
        unsigned long v = strtoul(tok, &end, 16);   /* bare hex; "0x" optional */
        if (n >= SPI3_XFER_MAX) { usb_debug_printf("ERR: max %d bytes\r\n", SPI3_XFER_MAX); return; }
        if (*end != '\0' || v > 0xFF) { usb_debug_printf("ERR: bad hex byte '%s'\r\n", tok); return; }
        tx[n++] = (uint8_t)v;
    }
    if (n == 0) { usb_send_str("Usage: spi3 xfer <b0> <b1> ...\r\n"); return; }

    uint32_t pc0_before = (GPIOC->idt & 1) ? 1 : 0;
    GPIOB->clr = (1 << 6);          /* CS assert (LOW) */
    for (uint32_t i = 0; i < n; i++)
        rx[i] = spi3_raw_xfer(tx[i]);
    GPIOB->scr = (1 << 6);          /* CS deassert (HIGH) — always */
    uint32_t pc0_after = (GPIOC->idt & 1) ? 1 : 0;

    usb_send_str("MOSI:");
    for (uint32_t i = 0; i < n; i++) usb_debug_printf(" %02X", tx[i]);
    usb_send_str("\r\nMISO:");
    uint32_t nonff = 0;
    uint32_t timeouts = 0;
    for (uint32_t i = 0; i < n; i++) {
        usb_debug_printf(" %02X", rx[i]);
        if (rx[i] != 0xFF) nonff++;
        /* spi3_raw_xfer() returns 0xEE on a TXE/RXNE timeout. It is NOT a
         * reply, and it was being counted as one: on a hung bus this printed
         * "non-FF: 1/1", i.e. the exact positive signal this command exists to
         * detect. Every other counter in this file already excludes 0xEE. The
         * nonff figure is left alone (bench notes quote it); the timeouts are
         * reported alongside it so the number can be read honestly. */
        if (rx[i] == 0xEE) timeouts++;
    }
    usb_debug_printf("\r\nnon-FF: %lu/%lu  timeouts(0xEE): %lu  PC0 %lu->%lu\r\n",
                     (unsigned long)nonff, (unsigned long)n,
                     (unsigned long)timeouts, pc0_before, pc0_after);
    if (timeouts)
        usb_send_str("WARN: 0xEE is the SPI3 timeout sentinel, not FPGA data — "
                     "treat the non-FF count as unproven\r\n");
}

/* spi3 acqread — read one acquisition frame per channel using the REAL
 * stock protocol decoded from the issue-#18 capture: per-channel 1026-byte
 * reads, opcode 0x04 (CH1) / 0x05 (CH2), in a single CS-LOW window each.
 * MISO layout per frame: [resp0][resp1][resp2] then ~1023 unsigned samples.
 * Reports PC0 before/after, the 3 status bytes, the first 16 samples, and
 * min/max/mean of the sample region — enough to tell a real waveform from a
 * flat line (feed the siggen into CH1 for a known signal). Read-only at the
 * FPGA, but it DRIVES THE SHARED SPI3 BUS — the old claim here that it "does
 * not touch the acquisition task" was false (audit 2026-08-20, P0.1): the
 * acq task preempts this task mid-CS-window unless parked. All callers now
 * run under the dispatch-level spi3_shell_claim(). */
void cmd_spi3_acqread_one(uint8_t opcode)
{
    uint8_t first16[16];
    uint16_t smin = 255, smax = 0;
    uint32_t ssum = 0, scount = 0;

    uint32_t pc0_before = (GPIOC->idt & 1) ? 1 : 0;
    GPIOB->clr = (1 << 6);                 /* CS assert (LOW) */
    uint8_t r0 = spi3_raw_xfer(opcode);    /* MISO during opcode */
    uint8_t r1 = spi3_raw_xfer(0xFF);
    uint8_t r2 = spi3_raw_xfer(0xFF);
    for (uint32_t i = 0; i < 1023; i++) {  /* 3 status + 1023 = 1026-byte frame */
        uint8_t s = spi3_raw_xfer(0xFF);
        if (i < 16) first16[i] = s;
        if (s < smin) smin = s;
        if (s > smax) smax = s;
        ssum += s;
        scount++;
    }
    GPIOB->scr = (1 << 6);                 /* CS deassert (HIGH) */
    uint32_t pc0_after = (GPIOC->idt & 1) ? 1 : 0;

    usb_debug_printf("CH (0x%02X): status %02X %02X %02X  PC0 %lu->%lu\r\n",
                     opcode, r0, r1, r2, pc0_before, pc0_after);
    usb_send_str("  first16:");
    for (int i = 0; i < 16; i++) usb_debug_printf(" %02X", first16[i]);
    usb_debug_printf("\r\n  samples: min=%u max=%u mean=%lu span=%u\r\n",
                     smin, smax, scount ? ssum / scount : 0,
                     (unsigned)(smax - smin));
}

void cmd_spi3_acqread(void)
{
    usb_send_str("=== acqread (real 0x04/0x05 protocol) ===\r\n");
    cmd_spi3_acqread_one(0x04);
    cmd_spi3_acqread_one(0x05);
    usb_send_str("(span>0 = live signal; span=0 = flat. Feed siggen->CH1 to verify.)\r\n");
}

/* ── Step 0b (bench plan 2026-08-14): the BSRAM_1/2 read-opcode hunt ──────
 *
 * The netlist work (gw1n2-apicula progress log M9–M11) identified BSRAM_1/2
 * as a separately-clocked, accumulate-in-place buffer pair — the shape of a
 * decimated/roll buffer, i.e. plausibly the slow timebase — and showed all
 * four BSRAMs feed the SAME readout mux (→ SPI SO + DRDY). So the MCU can
 * read it, under some opcode other than 0x04/0x05. These commands sweep the
 * opcode space for it on the live coldtrace rig.
 *
 * Framing is byte-identical to the proven 0x04/0x05 path: ONE CS-LOW window,
 * opcode + 2 filler bytes + payload. The continuous acquisition task is
 * parked first via fpga_acq_pause() — a shell CS assert interleaved with its
 * frames is the same desync class as the 30 ms cadence finding (fpga.c),
 * which needed a true FPGA power cycle to clear.
 *
 * Known opcode map on the CONFIGURED user design (not the Gowin config
 * port, which is closed — Exp L): 0x01/0x02/0x06/0x07/0x08 = arm-sequence
 * WRITES (opsweep skips them: the 0xFF payload filler would smash live
 * registers — 0x01 is the run register); 0x03 = status read; 0x04/0x05 =
 * channel reads (kept in the sweep as positive controls). */
/* SPI3_OPREAD_MAX_LEN: shell_bench.h (the toolkit's `spi3 opsweep` uses this
 * window too). */
bool spi3_opread_window(uint8_t opcode, uint32_t len, bool dump)
{
    uint8_t first16[16];
    uint8_t r0, r1, r2;
    uint16_t smin = 255, smax = 0;
    uint32_t ssum = 0, nonff = 0;

    GPIOB->clr = (1 << 6);                 /* CS assert (LOW) */
    r0 = spi3_raw_xfer(opcode);
    r1 = spi3_raw_xfer(0xFF);
    r2 = spi3_raw_xfer(0xFF);
    for (uint32_t i = 0; i < len; i++) {
        uint8_t s = spi3_raw_xfer(0xFF);
        if (i < 16) first16[i] = s;
        if (s < smin) smin = s;
        if (s > smax) smax = s;
        if (s != 0xFF) nonff++;
        ssum += s;
        if (dump) {
            if (i % 16 == 0) usb_debug_printf("%04lX:", (unsigned long)i);
            usb_debug_printf(" %02X", s);
            if (i % 16 == 15 || i == len - 1) usb_send_str("\r\n");
        }
    }
    GPIOB->scr = (1 << 6);                 /* CS deassert (HIGH) */

    usb_debug_printf("op %02X: s=%02X %02X %02X nff=%lu/%lu "
                     "min=%u max=%u mean=%lu span=%u first16:",
                     opcode, r0, r1, r2,
                     (unsigned long)nonff, (unsigned long)len,
                     smin, smax, (unsigned long)(len ? ssum / len : 0),
                     (unsigned)(smax - smin));
    for (int i = 0; i < 16 && (uint32_t)i < len; i++)
        usb_debug_printf(" %02X", first16[i]);
    usb_send_str("\r\n");
    return smax > smin;                    /* payload varies */
}

/* spi3 opread <op-hex> [len [dump]] — one read window of `len` payload bytes
 * (default 1026, matching the channel-read shape; max 4096) under an
 * arbitrary opcode, with stats and optional full hex dump. */
void cmd_spi3_opread(const char *args)
{
    char buf[64];
    char *saveptr = NULL;
    char *tok, *end;
    uint32_t len = 1026;
    bool dump = false;
    unsigned long op;

    if (strlen(args) >= sizeof(buf)) { usb_send_str("ERR: line too long\r\n"); return; }
    strcpy(buf, args);

    tok = strtok_r(buf, " \t", &saveptr);
    if (!tok) { usb_send_str("Usage: spi3 opread <op-hex> [len [dump]]\r\n"); return; }
    op = strtoul(tok, &end, 16);
    if (*end != '\0' || op > 0xFF) { usb_send_str("ERR: bad opcode\r\n"); return; }

    tok = strtok_r(NULL, " \t", &saveptr);
    if (tok) {
        len = strtoul(tok, &end, 0);
        if (*end != '\0' || len == 0 || len > SPI3_OPREAD_MAX_LEN) {
            usb_debug_printf("ERR: len 1..%u\r\n", SPI3_OPREAD_MAX_LEN);
            return;
        }
        tok = strtok_r(NULL, " \t", &saveptr);
        /* An unrecognised third token used to be swallowed: the window ran
         * with dump=false and the operator read "stats only" as an empty
         * dump rather than a rejected argument. */
        if (tok) {
            if (strcmp(tok, "dump") != 0) {
                usb_debug_printf("ERR: expected 'dump', got '%s'\r\n", tok);
                return;
            }
            dump = true;
            if (strtok_r(NULL, " \t", &saveptr) != NULL) {
                usb_send_str("ERR: too many arguments. Usage: spi3 opread <op> [len [dump]]\r\n");
                return;
            }
        }
    }

    if (!fpga_acq_pause()) {
        usb_send_str("ERR: acq task did not park — bus not safe, aborting\r\n");
        return;
    }
    spi3_opread_window((uint8_t)op, len, dump);
    fpga_acq_resume();
}

/* One Gowin SSPI register read (IDCODE / USERCODE / STATUS) using
 * rosenrot00's PROVEN-WORKING 2C23T framing. `fpga selftest` reads the IDCODE
 * with it; the toolkit's `spi3 gowin` and `re pinsweep` (src/re/) read and
 * decode the status bits.
 *
 * Framing (per fpga_hw4_read_register32 in the 2C23T loader): one flush byte
 * clocked with CS HIGH, then CS LOW, then opcode + 3 zero bytes, then 4 read
 * bytes, then CS HIGH. The opcode sits in the MSB of a 32-bit "address word"
 * (0x11<<24 etc), exactly as their read_register32(0x11000000) does. */
uint32_t spi3_gowin_read_reg(uint8_t opcode)
{
    /* flush byte with CS HIGH (CS is idle-high here) */
    (void)spi3_raw_xfer(0x00);
    GPIOB->clr = (1 << 6);                 /* CS assert (PB6 LOW) */
    (void)spi3_raw_xfer(opcode);           /* opcode in MSB position */
    (void)spi3_raw_xfer(0x00);
    (void)spi3_raw_xfer(0x00);
    (void)spi3_raw_xfer(0x00);
    uint8_t b0 = spi3_raw_xfer(0x00);
    uint8_t b1 = spi3_raw_xfer(0x00);
    uint8_t b2 = spi3_raw_xfer(0x00);
    uint8_t b3 = spi3_raw_xfer(0x00);
    GPIOB->scr = (1 << 6);                 /* CS deassert (PB6 HIGH) */
    return ((uint32_t)b0 << 24) | ((uint32_t)b1 << 16) |
           ((uint32_t)b2 << 8) | (uint32_t)b3;
}

/* Set SPI3 baud divider on the fly (CTRL1 bits[5:3]); needs SPE off/on.
 * br: 0=/2(60MHz) .. 7=/256(~470kHz). Returns the previous CTRL1. */
uint32_t spi3_set_baud(uint32_t br)
{
    volatile uint32_t *ctrl1 = (volatile uint32_t *)0x40003C00;
    uint32_t prev = *ctrl1;
    *ctrl1 &= ~(1u << 6);                                   /* SPE = 0 */
    *ctrl1 = (*ctrl1 & ~(7u << 3)) | ((br & 7u) << 3);      /* set MDIV */
    *ctrl1 |= (1u << 6);                                    /* SPE = 1 */
    return prev;
}

/* ─── fpga selftest ────────────────────────────────────────────────────────
 *
 * ONE precondition table, printed before an experiment, so the instrument is
 * verified rather than assumed. Every entry here is something that has, at
 * least once, silently invalidated a measurement in this project:
 *
 *   SPI3 baud     reads at /2 are garbage (fpga.c:1564) — six weeks of this
 *                 project ran on a status word sampled one bit early.
 *   IDCODE anchor the only value on this bus with an independently known
 *                 correct answer (0x0120681B, Gowin .fs preamble at file
 *                 offset 0x4AD19). CLAUDE.md makes it mandatory: a stable
 *                 wrong number is indistinguishable from a right one.
 *   USART2        UEN clear on coldtrace builds, and the dvom_TX drain task
 *                 absent, so "queued" frames never reach the wire.
 *   pin modes     PA6 and PD12 boot as floating INPUTS; `gpio set` on them
 *                 used to report success while driving nothing.
 *
 * STATUS (0x41) is deliberately NOT read here. On a configured part a config-
 * port read desynchronises acquisition (Exp L, 2026-07-28), and this command
 * is meant to be safe to run in the middle of a capture session. IDCODE is
 * the safe anchor; its DISAPPEARANCE is itself the "configured" signature.
 */
void cmd_fpga_selftest(void)
{
    volatile uint32_t *spi3_ctrl1 = (volatile uint32_t *)0x40003C00;
    uint32_t ctrl1, usart_c1;
    uint32_t br, id;
    unsigned inert_pins = 0;
    bool acq_parked;

    usb_send_str("=== fpga selftest — instrument preconditions ===\r\n");

    /* ---- SPI3 --------------------------------------------------------- */
    ctrl1 = *spi3_ctrl1;
    br = (ctrl1 >> 3) & 7u;
    usb_debug_printf("[SPI3 ] CTRL1=%08lX  BR=%lu -> /%lu (%lu kHz)  SPE=%u MSTEN=%u CPOL=%u CPHA=%u\r\n",
                     (unsigned long)ctrl1, (unsigned long)br,
                     (unsigned long)(2u << br),
                     (unsigned long)((system_core_clock / 2u) / (2u << br) / 1000u),
                     (unsigned)((ctrl1 >> 6) & 1u), (unsigned)((ctrl1 >> 2) & 1u),
                     (unsigned)((ctrl1 >> 1) & 1u), (unsigned)(ctrl1 & 1u));
    if (br != 7u)
        usb_send_str("        NOTE: SSPI *config-port* reads are only clean at /256 (BR=7);\r\n"
                     "        at /2 MISO is latched one edge early (fpga.c:1564). The anchor\r\n"
                     "        read below switches to /256 and restores CTRL1 afterwards.\r\n");

    /* ---- IDCODE anchor ------------------------------------------------ */
    acq_parked = fpga_acq_pause();
    if (!acq_parked) {
        usb_send_str("[anchr] SKIPPED — acq task would not park, so a read here would\r\n"
                     "        interleave with its capture frames. Bus state UNVERIFIED.\r\n");
    } else {
        uint32_t saved = spi3_set_baud(7u);       /* /256 — the only valid read clock */
        id = spi3_gowin_read_reg(0x11);           /* READ_IDCODE */
        *spi3_ctrl1 &= ~(1u << 6);                /* SPE off before restoring CTRL1 */
        *spi3_ctrl1 = saved;
        fpga_acq_resume();

        usb_debug_printf("[anchr] IDCODE(0x11) @/256 = 0x%08lX  %s\r\n",
                         (unsigned long)id,
                         id == 0x0120681BUL
                             ? "== GW1N-2, read path ANCHORED (part UNCONFIGURED)"
                             : (id == 0UL
                                    ? "config port CLOSED — expected on a CONFIGURED part (Exp L)"
                                    : "!= 0x0120681B and != 0 -> READ PATH NOT TRUSTWORTHY"));
        if (id != 0x0120681BUL && id != 0UL)
            usb_send_str("        Do not quote any SSPI value taken through this bus until the\r\n"
                         "        anchor reads correctly.\r\n");
    }
    usb_send_str("        (STATUS 0x41 not read — it desyncs a running configured part.)\r\n");

    /* ---- USART2 ------------------------------------------------------- */
    usart_c1 = fpga_usart_ctrl1();
    usb_debug_printf("[USART] CTRL1=%08lX BAUDR=%08lX  UEN=%u TE=%u RE=%u RDBFIEN=%u\r\n",
                     (unsigned long)usart_c1, (unsigned long)fpga_usart_baudr(),
                     (unsigned)((usart_c1 >> 13) & 1u), (unsigned)((usart_c1 >> 3) & 1u),
                     (unsigned)((usart_c1 >> 2) & 1u), (unsigned)((usart_c1 >> 5) & 1u));
    if (((usart_c1 >> 13) & 1u) == 0)
        usb_send_str("        UEN CLEAR: the wire is dark. No USART command can reach the\r\n"
                     "        FPGA, so silence is NOT a measurement. `fpga usart on` first.\r\n");

    /* ---- driven pins -------------------------------------------------- */
    usb_send_str("[pins ] pins this firmware drives (mode nibble / level):\r\n");
    for (unsigned i = 0; i < BENCH_PIN_COUNT; i++) {
        uint8_t nib = gpio_cfg_nibble(BENCH_PINS[i].port, BENCH_PINS[i].pin_no);
        if (!gpio_mode_is_output(nib) || gpio_mode_is_af(nib)) inert_pins++;
        bench_pin_print_row(&BENCH_PINS[i], true);
    }

    usb_debug_printf("\r\nverdict: %u of %u driven pins are NOT plain outputs — `gpio set` on\r\n"
                     "         those is inert. %s\r\n",
                     inert_pins, (unsigned)BENCH_PIN_COUNT,
                     inert_pins ? "Fix with `gpio mode <pin> out` before measuring."
                                : "Frontend posture is drivable.");
    usb_send_str("         Snapshot before an experiment with `bench snapshot`, and put the\r\n"
                 "         posture back with `bench restore` so it cannot leak into the next.\r\n");
}

/* spi3 seq <bytes> | <bytes> [| ...] — like "spi3 xfer" but pulse CS (PB6
 * HIGH then LOW, ~tens of us inside this one handler) at each "|" separator.
 * Reproduces ripcord's cmd-09 pattern "09 FF FF | 0A FF FF", where a
 * mid-sequence CS pulse splits the command byte from the embedded 0x0A
 * sub-opcode. CS is always deasserted on exit. */
void cmd_spi3_seq(const char *args)
{
    uint8_t tx[SPI3_XFER_MAX];
    uint8_t rx[SPI3_XFER_MAX];
    uint8_t pulse_after[SPI3_XFER_MAX];   /* 1 = pulse CS after this byte */
    char buf[200];
    char *saveptr = NULL;
    char *tok;
    uint32_t n = 0;

    if (strlen(args) >= sizeof(buf)) { usb_send_str("ERR: line too long\r\n"); return; }
    strcpy(buf, args);

    for (tok = strtok_r(buf, " \t", &saveptr); tok; tok = strtok_r(NULL, " \t", &saveptr)) {
        if (strcmp(tok, "|") == 0) {
            if (n == 0) { usb_send_str("ERR: '|' before any byte\r\n"); return; }
            pulse_after[n - 1] = 1;       /* pulse CS after the previous byte */
            continue;
        }
        char *end;
        unsigned long v = strtoul(tok, &end, 16);   /* bare hex; "0x" optional */
        if (n >= SPI3_XFER_MAX) { usb_debug_printf("ERR: max %d bytes\r\n", SPI3_XFER_MAX); return; }
        if (*end != '\0' || v > 0xFF) { usb_debug_printf("ERR: bad hex byte '%s'\r\n", tok); return; }
        pulse_after[n] = 0;
        tx[n++] = (uint8_t)v;
    }
    if (n == 0) { usb_send_str("Usage: spi3 seq <b..> | <b..>\r\n"); return; }

    GPIOB->clr = (1 << 6);          /* CS assert */
    for (uint32_t i = 0; i < n; i++) {
        rx[i] = spi3_raw_xfer(tx[i]);
        if (pulse_after[i]) {
            GPIOB->scr = (1 << 6);              /* CS HIGH */
            for (volatile int d = 0; d < 4000; d++);
            GPIOB->clr = (1 << 6);              /* CS LOW */
            for (volatile int d = 0; d < 4000; d++);
        }
    }
    GPIOB->scr = (1 << 6);          /* CS deassert — always */

    usb_send_str("MISO:");
    for (uint32_t i = 0; i < n; i++) {
        usb_debug_printf(" %02X", rx[i]);
        if (pulse_after[i]) usb_send_str(" |");
    }
    usb_send_str("\r\n");
}
