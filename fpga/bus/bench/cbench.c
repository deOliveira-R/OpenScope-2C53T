/* Bus core bench, the firmware's leg: samples a stimulus file (gen.py) the way the core's sample tick does and runs
 * the firmware's C decoder on it (firmware/src/decode of this repository).
 *   cbench CASE.stim SAMPLE_HZ THRESHOLD uart CHAN BAUD DATA_BITS PARITY STOP
 *   cbench CASE.stim SAMPLE_HZ THRESHOLD can CHAN BIT_RATE POLARITY
 *   cbench CASE.stim SAMPLE_HZ THRESHOLD i2c SDA_CHAN SCL_CHAN
 *   cbench CASE.stim SAMPLE_HZ THRESHOLD kline CHAN
 *   cbench CASE.stim SAMPLE_HZ THRESHOLD spi MOSI_CHAN CLK_CHAN CPOL CPHA LSB CS_FILE (chip select low over each
 *          "start_ps end_ps" line: the scope has no third input, gen.py makes it from the frames)
 * Prints "f START_SAMPLE END_SAMPLE FLAGS ID LEN DATA..." per decoded frame, "n NUM_SAMPLES" first. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "decode_uart.h"
#include "decode_can.h"
#include "decode_i2c.h"
#include "decode_spi.h"
#include "decode_kline.h"

typedef struct { double t_ps; int a, b; } edge_t;

static int16_t *sample(const edge_t *e, int ne, double end_ps, double hz, int chan, uint32_t *n)
{
    double ts = 1e12 / hz;
    *n = (uint32_t)(end_ps / ts);
    int16_t *s = malloc(sizeof(int16_t) * (*n ? *n : 1));
    int k = 0, lvl = 0xC0;
    for (uint32_t i = 0; i < *n; i++) {
        double t = i * ts;
        while (k < ne && e[k].t_ps <= t) { lvl = chan ? e[k].b : e[k].a; k++; }
        s[i] = (int16_t)lvl;
    }
    return s;
}

static void print(const decode_result_t *r, uint32_t n)
{
    printf("n %u\n", n);
    for (int i = 0; i < r->num_frames; i++) {
        const decode_frame_t *f = &r->frames[i];
        printf("f %u %u %u %u %u", f->start_sample, f->end_sample, f->flags, f->id, f->data_len);
        for (int j = 0; j < f->data_len; j++) printf(" %u", f->data[j]);
        printf("\n");
    }
}

int main(int argc, char **argv)
{
    if (argc < 5) { fprintf(stderr, "usage: cbench CASE.stim SAMPLE_HZ THRESHOLD PROTO ...\n"); return 2; }
    FILE *f = fopen(argv[1], "r");
    if (!f) { perror(argv[1]); return 2; }
    double hz = atof(argv[2]); int thr = atoi(argv[3]); const char *proto = argv[4];
    int cap = 1024, ne = 0, k, y, z, started = 0; long long x; double t = 0;   /* waits in ps: 64 bits */
    edge_t *e = malloc(sizeof(edge_t) * cap);
    while (fscanf(f, "%d %lld %d %d", &k, &x, &y, &z) == 4) {
        if (k == 2) started = 1;
        if (!started) continue;
        if (k == 3 || k == 4) t += (double)x;
        if (k == 3) { if (ne == cap) e = realloc(e, sizeof(edge_t) * (cap *= 2)); e[ne++] = (edge_t){ t, y, z }; }
    }
    fclose(f);
    static decode_result_t r;
    uint32_t n;
    if (!strcmp(proto, "uart") && argc == 10) {
        int chan = argv[5][0] == 'B';
        int16_t *s = sample(e, ne, t, hz, chan, &n);
        uart_config_t c = { .baud_rate = (uint32_t)atoi(argv[6]), .data_bits = (uint8_t)atoi(argv[7]),
                            .parity = (uint8_t)atoi(argv[8]), .stop_bits = (uint8_t)atoi(argv[9]), .threshold = (int16_t)thr };
        decode_uart(s, n, (float)hz, &c, &r);
        print(&r, n);
        return 0;
    }
    if (!strcmp(proto, "can") && argc == 8) {
        int chan = argv[5][0] == 'B';
        int16_t *s = sample(e, ne, t, hz, chan, &n);
        can_config_t c = { .bit_rate = (uint32_t)atoi(argv[6]), .threshold = (int16_t)thr, .polarity = (uint8_t)atoi(argv[7]) };
        decode_can(s, n, (float)hz, &c, &r);
        print(&r, n);
        return 0;
    }
    if (!strcmp(proto, "i2c") && argc == 7) {
        uint32_t n2;
        int16_t *sda = sample(e, ne, t, hz, argv[5][0] == 'B', &n);
        int16_t *scl = sample(e, ne, t, hz, argv[6][0] == 'B', &n2);
        i2c_config_t c = { .sda_threshold = (int16_t)thr, .scl_threshold = (int16_t)thr };
        decode_i2c(sda, scl, n, (float)hz, &c, &r);
        print(&r, n);
        return 0;
    }
    if (!strcmp(proto, "spi") && argc == 11) {
        uint32_t n2;
        int16_t *mosi = sample(e, ne, t, hz, argv[5][0] == 'B', &n);
        int16_t *clk = sample(e, ne, t, hz, argv[6][0] == 'B', &n2);
        int16_t *cs = malloc(sizeof(int16_t) * n);
        for (uint32_t i = 0; i < n; i++) cs[i] = 0xC0;
        FILE *cf = fopen(argv[10], "r");
        double s0, s1;
        while (cf && fscanf(cf, "%lf %lf", &s0, &s1) == 2)
            for (uint32_t i = (uint32_t)(s0 * hz / 1e12); i < n && i <= (uint32_t)(s1 * hz / 1e12); i++) cs[i] = 0x40;
        if (cf) fclose(cf);
        spi_config_t c = { .mosi_threshold = (int16_t)thr, .clk_threshold = (int16_t)thr, .cs_threshold = (int16_t)thr,
                           .cpol = (uint8_t)atoi(argv[7]), .cpha = (uint8_t)atoi(argv[8]), .bit_order = (uint8_t)atoi(argv[9]) };
        decode_spi(mosi, clk, cs, n, (float)hz, &c, &r);
        print(&r, n);
        return 0;
    }
    if (!strcmp(proto, "kline") && argc == 6) {
        int16_t *s = sample(e, ne, t, hz, argv[5][0] == 'B', &n);
        kline_config_t c = { .threshold = (int16_t)thr, .protocol = 0, .address_mode = 0 };
        decode_kline(s, n, (float)hz, &c, &r);
        print(&r, n);
        return 0;
    }
    fprintf(stderr, "cbench: unknown protocol or arguments: %s\n", proto);
    return 2;
}
