/* SPDX-License-Identifier: MPL-2.0 */
#include <interrupt/mmio.h>
#include "dma_mapping.h"

#include <exec/execbase.h>
#include <interfaces/exec.h>

static BOOL physicalRange(struct ExecIFace* exec, struct MMUIFace* mmu, ULONG page_size, ULONG start, ULONG size,
    ULONG* physical)
{
    ULONG mask = page_size - 1;
    ULONG first = start & ~mask;
    ULONG last = (start + size - 1) & ~mask;
    ULONG base = 0;

    // Check each page, including partial pages at either end. Checking the
    // endpoints alone would miss a hole in the middle of a DMA transfer.
    for (ULONG page = first; ; page += page_size) {
        ULONG attributes = mmu->GetMemoryAttrs((APTR)page, 0);

        if ((attributes & (MEMATTRF_NOT_MAPPED | MEMATTRF_RW_MASK)) != MEMATTRF_READ_WRITE) {
            return FALSE;
        }

        ULONG address = (ULONG)physicalPageAddress(exec, mmu, (APTR)page);

        if (page == first) {
            if (!address || (address & mask) || last - first > UINT32_MAX - address) {
                return FALSE;
            }

            base = address;
        } else if (address != base + (page - first)) {
            return FALSE;
        }

        if (page == last) {
            *physical = base + (start & mask);
            return TRUE;
        }
    }
}

APTR claimDmaPages(struct ExecBase* sys, const struct PciDmaMemory* memory, ULONG size, ULONG* physical)
{
    struct ExecIFace* exec = (struct ExecIFace*)sys->MainInterface;
    ULONG page_size = 0;
    const struct TagItem cpu_tags[] = {
        { GCIT_CPUPageSize, (ULONG)&page_size },
        { TAG_DONE, 0 }
    };

    exec->GetCPUInfo(cpu_tags);
    if (!page_size || (page_size & (page_size - 1))) {
        return NULL;
    }

    struct MMUIFace* mmu = (struct MMUIFace*)exec->GetInterface(&sys->LibNode, "MMU", 1, NULL);
    if (!mmu) {
        return NULL;
    }

    const struct TagItem tags[] = {
        { AVT_Type, MEMF_SHARED },
        { AVT_Lock, TRUE },
        { AVT_Contiguous, TRUE },
        { AVT_Alignment, memory->alignment },
        { AVT_PhysicalAlignment, memory->alignment },
        { AVT_ClearWithValue, 0 },
        { TAG_DONE, 0 }
    };
    APTR block = exec->AllocVecTagList(size, tags);

    if (block) {
        ULONG start = (ULONG)block;
        ULONG mask = memory->alignment - 1;
        uint64_t bus;

        if ((start & mask) || size - 1 > UINT32_MAX - start ||
            !physicalRange(exec, mmu, page_size, start, size, physical) || (*physical & mask) ||
            !dmaToBus(memory->ranges, memory->count, *physical, size, &bus) ||
            !bus || (bus & mask) || bus > UINT32_MAX - (size - 1)) {
            exec->FreeVec(block);
            block = NULL;
        }
    }

    exec->DropInterface((struct Interface*)mmu);
    return block;
}
