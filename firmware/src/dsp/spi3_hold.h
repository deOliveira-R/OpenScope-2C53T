/* Who may talk to the FPGA on SPI3 (drivers/fpga_acq.c: fpga_acq_pause, fpga_acq_resume).
 *
 * The acquisition task owns the bus: it reads the capture core, or serves the bus core
 * (fpga_bus_service), whichever design is in. Any other code that sends frames, or loads a design
 * (fpga_reload), first takes the hold: the task then parks at the top of its loop, between two passes,
 * and stays there until the hold is given back; its next pass starts from the top and decides by the
 * design in the FPGA then.
 *
 * One holder at a time, a task. The holder may take it again (a load puts the trigger level and
 * source back, which take it too); the task runs again only when the holder has given back every
 * level. Another task waits, or is refused. A task that does not hold it gives nothing back: before,
 * the park request was one flag that every resume, and every waiter that gave up, cleared, so another
 * user could let the task run in the middle of a load.
 *
 * Pure, host tested (tests/test_spi3_hold.c). */
#ifndef SPI3_HOLD_H
#define SPI3_HOLD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const void *owner;    /* the holding task; NULL: nobody, the acquisition task runs */
    uint8_t     depth;    /* how many times the owner took it and has not given it back */
} spi3_hold_t;

typedef enum {
    SPI3_HOLD_BUSY = 0,   /* another task holds it: nothing changed */
    SPI3_HOLD_PARK,       /* taken: the acquisition task must park now */
    SPI3_HOLD_AGAIN,      /* the owner took it again: the task is parked already */
} spi3_hold_take_t;

static inline spi3_hold_take_t spi3_hold_take(spi3_hold_t *h, const void *who)
{
    if (h->owner != NULL && h->owner != who) return SPI3_HOLD_BUSY;
    if (h->depth == UINT8_MAX) return SPI3_HOLD_BUSY;            /* nesting that deep is a bug: refused, not wrapped */
    h->owner = who;
    return (h->depth++ == 0u) ? SPI3_HOLD_PARK : SPI3_HOLD_AGAIN;
}

/* Give one level back. True when it was the owner's last: the acquisition task may run again. */
static inline bool spi3_hold_give(spi3_hold_t *h, const void *who)
{
    if (h->owner != who || h->depth == 0u) return false;
    if (--h->depth != 0u) return false;
    h->owner = NULL;
    return true;
}

#endif
