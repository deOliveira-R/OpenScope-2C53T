/* OpenScope 2C53T - heap allocations that may be refused (heap_opt.h) */
#include "heap_opt.h"
#include "FreeRTOS.h"
#include "task.h"
#include "fpga_builtin_cores.h"   /* fpga_builtin_src_t: the block kept for a design upload */

_Static_assert(HEAP_OPT_BLOCK(sizeof(fpga_builtin_src_t)) < configTOTAL_HEAP_SIZE, "the design decoder fits the heap");

/* n bytes if the heap has a block for them and `keep` more bytes stay free
 * after it. The look and the allocation with the scheduler suspended, so no
 * other task takes the block in between. A heap nothing has used yet (heap_4
 * sets itself up on its first allocation) reads empty and is all free. */
static void *take(size_t n, size_t keep)
{
    void *p = NULL;
    const size_t block = HEAP_OPT_BLOCK(n);
    vTaskSuspendAll();
    {
        HeapStats_t hs;
        vPortGetHeapStats(&hs);
        if (hs.xNumberOfSuccessfulAllocations == 0u ||
            (hs.xSizeOfLargestFreeBlockInBytes >= block && hs.xAvailableHeapSpaceInBytes >= block + keep))
            p = pvPortMalloc(n);
    }
    (void)xTaskResumeAll();
    return p;
}

void *heap_take(size_t n)          { return take(n, 0u); }
void *heap_take_optional(size_t n) { return take(n, HEAP_OPT_BLOCK(sizeof(fpga_builtin_src_t))); }
