/*
 * OpenScope 2C53T - heap allocations that may be refused
 *
 * pvPortMalloc failing is fatal in this firmware (configUSE_MALLOC_FAILED_HOOK:
 * the unit records the crash and restarts). That is right for what the unit
 * cannot run without (tasks, queues, the record buffers: all taken at boot)
 * and wrong for a feature the user switches on later, which must be able to
 * say "no memory" and leave everything else running. Such a user asks here:
 * the heap is looked at and taken from with the scheduler suspended, and
 * pvPortMalloc is called only for a block the heap has.
 *
 * One block is kept for good: the decoder of a built-in FPGA design
 * (fpga_boot.c, 1.4 KB for the time of one upload). Changing the design is
 * how the unit goes into Bus and back to the scope, so no optional user may
 * take the room it needs: heap_take_optional leaves it, heap_take is for the
 * upload itself.
 *
 * The heap's ledger (unit #2, 2026-12-03, `tasks`): 21.0 KB taken at boot
 * for good. Optional, by what each asks: the CAN readout 5,644 B while it is
 * on; the X-Y view 2 x 1,024 B and the mask 1,636 B from their first use on;
 * the meter's Limits and Fuse views 80 B; the decoder 1,420 B for one upload;
 * each plus heap_4's 8 B. All at once: 10,876 B, which
 * configTOTAL_HEAP_SIZE holds with about 0.9 KB to spare.
 */
#ifndef HEAP_OPT_H
#define HEAP_OPT_H

#include <stddef.h>

/* What a block of n bytes takes from heap_4 (FreeRTOS heap_4.c): its header
 * (BlockLink_t, a pointer and a size, rounded to portBYTE_ALIGNMENT: its
 * xHeapStructSize) and n rounded up to portBYTE_ALIGNMENT. Needs FreeRTOS.h. */
#define HEAP_OPT_HEADER    ((sizeof(void *) + sizeof(size_t) + portBYTE_ALIGNMENT_MASK) & ~(size_t)portBYTE_ALIGNMENT_MASK)
#define HEAP_OPT_BLOCK(n)  (((n) + HEAP_OPT_HEADER + portBYTE_ALIGNMENT_MASK) & ~(size_t)portBYTE_ALIGNMENT_MASK)

/* n bytes, or NULL when the heap has no block for them. Never the fatal hook.
 * Works before the scheduler starts, as pvPortMalloc does. Free with vPortFree. */
void *heap_take(size_t n);

/* The same for an optional user: NULL also when taking them would leave less
 * than the design decoder's block free. */
void *heap_take_optional(size_t n);

#endif /* HEAP_OPT_H */
