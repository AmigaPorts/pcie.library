/* SPDX-License-Identifier: MPL-2.0 */
#include "host.h"
#include "region.h"
#ifdef __amigaos4__
#include "dma_mapping.h"

// The shared range describes the first bridge's bus address only. The
// public translation vectors must also be able to represent every other one.
static BOOL reachableByAll(const struct PciHosts* hosts, APTR address, ULONG size)
{
    ULONG physical;

    if (!hosts->first || !dmaPhysicalAddress(&hosts->shared_dma, (ULONG)address, &physical)) {
        return FALSE;
    }

    for (const struct PciHost* host = hosts->first->next; host; host = host->next) {
        uint64_t bus;

        if (!dmaToBus(host->dma.ranges, host->dma.count, physical, size, &bus) ||
            !bus || (bus & (host->dma.alignment - 1)) || bus > UINT32_MAX - (size - 1)) {
            return FALSE;
        }
    }

    return TRUE;
}
#endif

APTR allocateBoardDma(struct ExecBase* exec_base, struct PciHosts* hosts,
    const struct pci_dev* board, ULONG size, ULONG flags)
{
    (void)board;
    (void)flags;

    if (!hosts) {
        return NULL;
    }

    APTR address = allocateDmaMemory(exec_base, &hosts->shared_dma, size);

#ifdef __amigaos4__
    if (address && !reachableByAll(hosts, address, size)) {
        releaseDmaMemory(exec_base, &hosts->shared_dma, address, size);
        return NULL;
    }
#endif

    return address;
}

BOOL releaseBoardDma(struct ExecBase* exec_base, struct PciHosts* hosts,
    const struct pci_dev* board, APTR address, ULONG size)
{
    (void)board;
    (void)size;

    return hosts && releaseDmaBuffer(exec_base, &hosts->shared_dma, address);
}

APTR boardLogicalToPhysical(struct PciHosts* hosts, const struct pci_dev* board, APTR address)
{
    if (!hosts) {
        return NULL;
    }

    uint64_t bus;

    if (!deviceBarToBus(&hosts->catalog, board, (ULONG)(uintptr_t)address, &bus)) {
        struct PciDmaMemory* memory = hostDmaMemory(hosts, board);
        ULONG cpu = (ULONG)(uintptr_t)address;

#ifdef __amigaos4__
        if (!dmaPhysicalAddress(&hosts->shared_dma, cpu, &cpu)) {
            return NULL;
        }
#endif
        if (!memory || !dmaToBus(memory->ranges, memory->count, cpu, 1, &bus)) {
            return NULL;
        }
    }

#ifdef __amigaos4__
    if (bus > UINT32_MAX) {
        return NULL;
    }
#endif
    return (APTR)(uintptr_t)(ULONG)bus;
}

APTR boardPhysicalToLogical(struct PciHosts* hosts, const struct pci_dev* board, APTR address)
{
    if (!hosts) {
        return NULL;
    }

    ULONG logical;

    if (!deviceBarToLogical(&hosts->catalog, board, (ULONG)(uintptr_t)address, &logical)) {
        struct PciDmaMemory* memory = hostDmaMemory(hosts, board);

        if (!memory || !dmaToLogical(memory->ranges, memory->count, (ULONG)(uintptr_t)address, 1, &logical)) {
            return NULL;
        }
#ifdef __amigaos4__
        if (!dmaVirtualAddress(&hosts->shared_dma, logical, &logical)) {
            return NULL;
        }
#endif
    }

    return (APTR)(uintptr_t)logical;
}
