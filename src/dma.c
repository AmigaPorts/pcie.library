/* SPDX-License-Identifier: MPL-2.0 */
#include "dma.h"

#include <exec/execbase.h>
#include <exec/memory.h>
#include "pci_memory.h"
#ifdef __amigaos4__
#include "dma_mapping.h"
#endif

struct PciDmaAllocation {
    struct PciDmaAllocation* next;
    APTR address;
    ULONG requested, reserved;
#ifdef __amigaos4__
    ULONG physical;
#endif
};

#ifdef __amigaos4__
BOOL dmaPhysicalAddress(const struct PciDmaMemory* memory, ULONG logical, ULONG* physical)
{
    for (const struct PciDmaAllocation* record = memory->allocations; record; record = record->next) {
        ULONG offset = logical - (ULONG)record->address;

        if (offset < record->requested) {
            *physical = record->physical + offset;
            return TRUE;
        }
    }

    return FALSE;
}

BOOL dmaVirtualAddress(const struct PciDmaMemory* memory, ULONG physical, ULONG* logical)
{
    for (const struct PciDmaAllocation* record = memory->allocations; record; record = record->next) {
        ULONG offset = physical - record->physical;

        if (offset < record->requested) {
            *logical = (ULONG)record->address + offset;
            return TRUE;
        }
    }

    return FALSE;
}
#else
static APTR claimMemory(struct ExecBase* SysBase, const struct PciDmaMemory* memory, ULONG size,
    DmaSkip skip, const void* context)
{
    // Exec's free lists are task-owned. Forbid covers this walk and AllocAbs;
    // no interrupt code is permitted to allocate/free system memory.
    APTR result = NULL;

    Forbid();

    for (struct MemHeader* header = (struct MemHeader*)SysBase->MemList.lh_Head;
         header->mh_Node.ln_Succ && !result; header = (struct MemHeader*)header->mh_Node.ln_Succ) {
        if ((header->mh_Attributes & (MEMF_PUBLIC | MEMF_FAST)) != (MEMF_PUBLIC | MEMF_FAST)) {
            continue;
        }

        for (struct MemChunk* chunk = header->mh_First; chunk && !result; chunk = chunk->mc_Next) {
            uint64_t start = (uintptr_t)chunk, end = start + chunk->mc_Bytes;

            for (ULONG i = 0; i < memory->count; ++i) {
                const struct PciDmaRange* range = memory->ranges + i;

                if ((range->bus - range->logical) & (memory->alignment - 1)) {
                    continue;
                }

                uint64_t first = start > range->logical ? start : range->logical;
                uint64_t last = (uint64_t)range->logical + range->size;

                if (last > end) {
                    last = end;
                }

                uint64_t mask = memory->alignment - 1;
                first = (first + mask) & ~mask;

                while (first < last && size <= last - first) {
                    ULONG offset = skip ? skip(context, (ULONG)first, (ULONG)first, size) : 0;
                    if (!offset) {
                        result = AllocAbs(size, (APTR)(uintptr_t)first);
                        break;
                    }

                    first = (first + offset + mask) & ~mask;
                }

                // AllocAbs may have split the chunk. Never follow it again.
                if (result) {
                    break;
                }
            }

            if (result) {
                break;
            }
        }
    }

    Permit();

    return result;
}
#endif

APTR allocateFilteredDma(struct ExecBase* SysBase, struct PciDmaMemory* memory,
    ULONG size, DmaSkip skip, const void* context)
{
    if (!SysBase || !memory || !size || memory->alignment < 8 ||
        (memory->alignment & (memory->alignment - 1)) || size > UINT32_MAX - (memory->alignment - 1) ||
        !validateDmaRanges(memory->ranges, memory->count)) {
        return NULL;
    }

#ifdef __amigaos4__
    if (!SysBase->MainInterface) {
        return NULL;
    }
#endif

    struct PciDmaAllocation* record = allocatePciData(SysBase, sizeof(*record), FALSE);

    if (!record) {
        return NULL;
    }

    // Keep both ends off other allocations' cache lines, including the trailing
    // partial line of an odd-sized request.
    ULONG reserved = (size + memory->alignment - 1) & ~(memory->alignment - 1);
#ifdef __amigaos4__
    APTR address = claimDmaPages(SysBase, memory, reserved, &record->physical);

    if (address && skip && skip(context, (ULONG)address, record->physical, reserved)) {
        freePciData(SysBase, address, reserved);
        address = NULL;
    }
#else
    APTR address = claimMemory(SysBase, memory, reserved, skip, context);
#endif

    if (!address) {
        freePciData(SysBase, record, sizeof(*record));

        return NULL;
    }

#ifndef __amigaos4__
    for (ULONG i = 0; i < reserved; ++i) {
        ((UBYTE*)address)[i] = 0;
    }
#endif

    record->address = address;
    record->requested = size;
    record->reserved = reserved;
    record->next = memory->allocations;
    memory->allocations = record;

    return address;
}

static BOOL release(struct ExecBase* SysBase, struct PciDmaMemory* memory, APTR address, ULONG size, BOOL check_size)
{
    if (!SysBase || !memory || !address) {
        return FALSE;
    }

    struct PciDmaAllocation** link = &memory->allocations;

    while (*link) {
        struct PciDmaAllocation* record = *link;

        if (record->address == address) {
            if (check_size && record->requested != size) {
                return FALSE;
            }

            *link = record->next;
            freePciData(SysBase, record->address, record->reserved);
            freePciData(SysBase, record, sizeof(*record));

            return TRUE;
        }

        link = &record->next;
    }

    return FALSE;
}

BOOL releaseDmaMemory(struct ExecBase* SysBase, struct PciDmaMemory* memory, APTR address, ULONG size)
{
    return release(SysBase, memory, address, size, TRUE);
}

BOOL releaseDmaBuffer(struct ExecBase* SysBase, struct PciDmaMemory* memory, APTR address)
{
    return release(SysBase, memory, address, 0, FALSE);
}

BOOL dmaMemoryIdle(const struct PciDmaMemory* memory)
{
    return memory && !memory->allocations;
}
