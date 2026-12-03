/* dsp/spi3_hold.h: who may talk to the FPGA on SPI3. The rules under test: one holder at a time;
 * the holder nests; the acquisition task runs again only after the holder's last give; nobody else
 * can let it run (a waiter that gave up, a resume without a pause). The sequences are the firmware's:
 * a load from the input task with the shell asking meanwhile, a load that fails, the shell's raw
 * commands. */
#include <stdio.h>
#include "spi3_hold.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static const int input_task, shell_task;   /* two tasks: only their addresses are used */
#define INPUT ((const void *)&input_task)
#define SHELL ((const void *)&shell_task)

/* The acquisition task is parked exactly while somebody holds the bus. */
static int parked(const spi3_hold_t *h) { return h->owner != NULL && h->depth != 0u; }

int main(void)
{
    {   /* a load (fpga_reload): the hold from before the supply goes off until the core identified
         * itself, the trigger writes nested inside it; the shell asks meanwhile and gives up */
        spi3_hold_t h = { NULL, 0u };
        CHECK(spi3_hold_take(&h, INPUT) == SPI3_HOLD_PARK);    /* park before PC6 goes low */
        CHECK(spi3_hold_take(&h, SHELL) == SPI3_HOLD_BUSY);    /* `spi3 xfer` waits */
        CHECK(!spi3_hold_give(&h, SHELL));                     /* ...gives up: the load keeps the bus */
        CHECK(parked(&h) && h.owner == INPUT);
        CHECK(spi3_hold_take(&h, INPUT) == SPI3_HOLD_AGAIN);   /* fpga_apply_trigger_level */
        CHECK(!spi3_hold_give(&h, INPUT));                     /* ...its resume: still parked */
        CHECK(parked(&h));
        CHECK(spi3_hold_take(&h, INPUT) == SPI3_HOLD_AGAIN);   /* fpga_apply_trigger_source */
        CHECK(!spi3_hold_give(&h, INPUT));
        CHECK(parked(&h));
        CHECK(spi3_hold_give(&h, INPUT));                      /* the load's own resume: the task runs */
        CHECK(!parked(&h) && h.owner == NULL && h.depth == 0u);
        CHECK(spi3_hold_take(&h, SHELL) == SPI3_HOLD_PARK);    /* now the shell gets it */
        CHECK(spi3_hold_give(&h, SHELL));
    }
    {   /* a load that fails (the source, DONE): the hold is given back once, as on success */
        spi3_hold_t h = { NULL, 0u };
        CHECK(spi3_hold_take(&h, INPUT) == SPI3_HOLD_PARK);
        CHECK(spi3_hold_give(&h, INPUT));
        CHECK(!parked(&h));
    }
    {   /* a resume without a pause (a caller whose pause failed must not call it; if one did) */
        spi3_hold_t h = { NULL, 0u };
        CHECK(!spi3_hold_give(&h, SHELL));
        CHECK(h.owner == NULL && h.depth == 0u);
        CHECK(spi3_hold_take(&h, SHELL) == SPI3_HOLD_PARK);
        CHECK(!spi3_hold_give(&h, INPUT));                     /* not the owner's: nothing changes */
        CHECK(parked(&h) && h.depth == 1u);
        CHECK(spi3_hold_give(&h, SHELL));
        CHECK(!spi3_hold_give(&h, SHELL));                     /* one give too many: still nobody */
        CHECK(h.owner == NULL && h.depth == 0u);
    }
    {   /* nesting has a bound: refused, never wrapped to "not parked" */
        spi3_hold_t h = { NULL, 0u };
        for (unsigned i = 0; i < UINT8_MAX; i++) CHECK(spi3_hold_take(&h, INPUT) != SPI3_HOLD_BUSY);
        CHECK(spi3_hold_take(&h, INPUT) == SPI3_HOLD_BUSY);
        CHECK(h.depth == UINT8_MAX && parked(&h));
        for (unsigned i = 1; i < UINT8_MAX; i++) CHECK(!spi3_hold_give(&h, INPUT));
        CHECK(spi3_hold_give(&h, INPUT));
    }
    if (fails) { printf("test_spi3_hold: %d FAILED\n", fails); return 1; }
    printf("test_spi3_hold: all passed\n");
    return 0;
}
