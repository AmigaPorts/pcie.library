/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/types.h>
#include <stddef.h>
#include <stdint.h>

struct ExecBase;

// Library-owned, validated inbound mappings obtained through devicetree.resource.
// The logical field is in the device tree's CPU address space. On OS4 it
// describes physical RAM, which may differ from an Exec allocation's address.
struct PciDmaRange {
    ULONG logical, size;
    uint64_t bus;
};

// Reject empty, wrapping or ambiguous maps before allocation or publication.
BOOL validateDmaRanges(const struct PciDmaRange* ranges, ULONG count);
BOOL dmaToBus(const struct PciDmaRange* ranges, ULONG count, ULONG address, ULONG size, uint64_t* result);
BOOL dmaToLogical(const struct PciDmaRange* ranges, ULONG count, uint64_t address, ULONG size, ULONG* result);

struct PciDmaAllocation;
struct PciDmaMemory {
    const struct PciDmaRange* ranges;
    ULONG count, alignment;
    struct PciDmaAllocation* allocations;
};

// Zero accepts the candidate. Otherwise skip at least this many bytes
// within the current range. Called under Forbid on Classic.
typedef ULONG (*DmaSkip)(const void* context, ULONG logical, ULONG physical, ULONG size);

// Task context only. The library semaphore protects this state and its retained
// ranges for the complete call. Alignment is a power of two, at least Exec's
// eight-byte allocation quantum, supplied by platform cache discovery. Public
// allocation flags are ignored by the reference ABI, not interpreted as MEMF_*.
// Classic Exec uses public Fast RAM. OS4 uses locked, contiguous shared RAM.
// Both ends are rounded to alignment; logical and bus starts must both align.
// Zero-fill before returning. Exec owns RAM; no separate emulator allocator.
APTR allocateFilteredDma(struct ExecBase* exec_base, struct PciDmaMemory* memory,
    ULONG size, DmaSkip skip, const void* context);

static inline APTR allocateDmaMemory(struct ExecBase* exec_base, struct PciDmaMemory* memory, ULONG size)
{
    return allocateFilteredDma(exec_base, memory, size, NULL, NULL);
}

// Match the exact allocation and original size before releasing it through Exec.
// Wrong sizes, foreign/interior pointers and repeated releases change nothing.
BOOL releaseDmaMemory(struct ExecBase* exec_base, struct PciDmaMemory* memory, APTR address, ULONG size);

// Public PCI release semantics ignore the supplied size. Use the exact base
// address and retained reservation size; never read a caller-supplied pointer.
BOOL releaseDmaBuffer(struct ExecBase* exec_base, struct PciDmaMemory* memory, APTR address);

// The enclosing library must refuse teardown while this returns FALSE.
BOOL dmaMemoryIdle(const struct PciDmaMemory* memory);
