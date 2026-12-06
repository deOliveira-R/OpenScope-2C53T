/*
 * OpenScope 2C53T - a held waveform's units: see bus_units.h.
 */
#include "bus_units.h"
#include "bus_cfg.h"       /* bus_proto_t */
#include "uart_bits.h"
#include "spi_bits.h"
#include "i2c_bits.h"

#define FLAG(r, f) (((r)->flags >> (f)) & 1u)

static bool is_uart(const bus_rec_t *r) { return r->type == FPGA_BUS_REC_UART_A || r->type == FPGA_BUS_REC_UART_B; }

void bus_wave_units(const bus_wave_t *w, bus_units_t *out)
{
    out->n = 0;
    bool open = false;                                        /* SPI, I2C: the last unit takes more records */
    for (uint8_t i = 0; i < w->nrec && out->n < BUS_WAVE_RECS; i++) {
        const bus_rec_t *r = &w->rec[i];
        if (r->type == FPGA_BUS_REC_LOST) {                    /* records the core dropped here: a row of its own */
            out->u[out->n++] = (bus_unit_t){ i, i };
            open = false;
            continue;
        }
        switch (w->proto) {
        case BUS_PROTO_CAN:                                   /* a frame: its record */
            if (r->type == FPGA_BUS_REC_CAN) out->u[out->n++] = (bus_unit_t){ i, i };
            break;
        case BUS_PROTO_UART: case BUS_PROTO_UART2: case BUS_PROTO_KLINE: case BUS_PROTO_LIN: {
            if (w->proto == BUS_PROTO_KLINE && r->type == FPGA_BUS_REC_KL_WAKE) {   /* a wake-up: a row of its own */
                out->u[out->n++] = (bus_unit_t){ i, i };
                break;
            }
            if (!is_uart(r)) break;
            /* the message of this UART's last unit goes on (two UARTs' bytes interleave: each its own, a loss ends
             * both): no break, its start within a frame of idle after the last byte's end (the record's time is its
             * stop bit's sample: the frame ends half a bit on); LIN: up to the next break (a frame's bytes may be
             * further apart: its response space, ISO 17987-3) */
            bus_unit_t *u = 0;
            for (int k = (int)out->n - 1; k >= 0 && !u; k--) {
                const uint8_t t = w->rec[out->u[k].first].type;
                if (t == FPGA_BUS_REC_LOST || t == FPGA_BUS_REC_KL_WAKE) break;   /* a loss, a wake-up: ends a message */
                if (t == r->type) u = &out->u[k];
            }
            const bus_rec_t *p = u ? &w->rec[u->last] : 0;
            const bool brk = (r->flags >> FPGA_BUS_F_UART_BRK) & 1u;
            if (p && p->type == r->type && !brk && (w->proto == BUS_PROTO_LIN ||
                uart_rec_start_t(w, r) - (uart_rec_start_t(w, p) + uart_frame_clks(w)) < uart_frame_clks(w)))
                u->last = i;
            else
                out->u[out->n++] = (bus_unit_t){ i, i };
            break;
        }
        case BUS_PROTO_SPI:
            /* a frame: its words up to its end (REC_SPI_END, or a partial word: the frame ended inside it), a word
             * marked first beginning a new one; an end with no word before it in the samples is not a unit */
            if (r->type == FPGA_BUS_REC_SPI_END) {
                if (open) { out->u[out->n - 1u].last = i; open = false; }
                break;
            }
            if (r->type != FPGA_BUS_REC_SPI_WORD) break;
            if (open && !FLAG(r, FPGA_BUS_F_SPI_FIRST)) out->u[out->n - 1u].last = i;
            else out->u[out->n++] = (bus_unit_t){ i, i };
            open = !FLAG(r, FPGA_BUS_F_SPI_PART);
            break;
        case BUS_PROTO_I2C:
            /* a transaction: from a byte after a START to the STOP (a repeated START stays in it); bytes whose START
             * is before the samples make one too; a STOP with no byte before it in the samples is not a unit */
            if (r->type == FPGA_BUS_REC_I2C_STOP) {
                if (open) { out->u[out->n - 1u].last = i; open = false; }
                break;
            }
            if (r->type != FPGA_BUS_REC_I2C_BYTE) break;
            if (open && !FLAG(r, FPGA_BUS_F_I2C_START)) out->u[out->n - 1u].last = i;
            else out->u[out->n++] = (bus_unit_t){ i, i };
            open = true;
            break;
        default: break;
        }
    }
}

int64_t bus_unit_start(const bus_wave_t *w, const bus_unit_t *u)
{
    const bus_rec_t *r = &w->rec[u->first];
    switch (r->type) {
    case FPGA_BUS_REC_UART_A: case FPGA_BUS_REC_UART_B: return uart_rec_start_t(w, r);
    case FPGA_BUS_REC_SPI_WORD: return spi_rec_start_t(w, r);              /* its first sampling edge */
    case FPGA_BUS_REC_I2C_BYTE: return i2c_rec_start_t(w, r);              /* its START, else its first SCL rise */
    default: return r->ts_ext;                                          /* CAN's record carries its SOF */
    }
}

bool bus_wave_passed_over(const bus_wave_t *w)
{
    if (w->proto != BUS_PROTO_KLINE || w->forced) return false;
    for (uint8_t i = 0; i < w->nrec; i++) {
        const bus_rec_t *r = &w->rec[i];
        const int32_t d = bus_wave_index(w, r->ts_ext) - (int32_t)w->pre;
        if (d < -BUS_WAVE_TRIG_SLACK || d > BUS_WAVE_TRIG_SLACK) continue;      /* not the trigger's record */
        if (is_uart(r) && FLAG(r, FPGA_BUS_F_UART_BRK)) return true;
    }
    return false;
}

int bus_wave_trigger_unit(const bus_wave_t *w, const bus_units_t *u)
{
    int trig = -1;
    for (int i = 0; i < (int)u->n; i++)
        if (bus_wave_index(w, bus_unit_start(w, &u->u[i])) <= (int32_t)w->pre) trig = i;
    return trig >= 0 ? trig : (u->n ? 0 : -1);
}
