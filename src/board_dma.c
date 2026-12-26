/* SPDX-License-Identifier: MPL-2.0 */
#include "host.h"
#include "region.h"
#ifdef __amigaos4__
#include "dma_mapping.h"
#endif

// Compute the distance to the first byte past an overlapping BAR.
// A BAR extending beyond the 32-bit address space excludes the remainder.
static ULONG skipBar(ULONG start, ULONG size, uint64_t base, uint64_t length)
{
    if (base > start + (size - 1) || (base <= start && start - base >= length)) {
        return 0;
    }

    if (length - 1 > UINT32_MAX - base) {
        return UINT32_MAX;
    }

    return (ULONG)(base + length - start);
}

// Both address lookups prefer BARs to RAM. Check the entire buffer, since
// a smaller BAR inside it leaves both endpoint translations unchanged.
static ULONG skipConflicts(const void* context, ULONG logical, ULONG physical, ULONG size)
{
    const struct PciHosts* hosts = context;

    for (const struct PciHost* host = hosts->first; host; host = host->next) {
        uint64_t bus;

        if (!dmaToBus(host->dma.ranges, host->dma.count, physical, size, &bus) ||
            (bus & (host->dma.alignment - 1)) || bus > UINT32_MAX - (size - 1)) {
            return UINT32_MAX;
        }

        if (!bus) {
            return host->dma.alignment;
        }

        for (const struct PciDevice* device = hosts->catalog.first; device; device = device->next) {
            if (device->config != &host->config || !device->resources_prepared) {
                continue;
            }

            if (device->resources.count != 2 && device->resources.count != 6) {
                return UINT32_MAX;
            }

            for (unsigned i = 0; i < device->resources.count; ++i) {
                const struct PciBar* bar = device->resources.bars + i;
                ULONG mapping = device->mappings.bars[i];

                if (!mapping || !bar->size) {
                    continue;
                }

                ULONG offset = skipBar(logical, size, mapping, bar->size);
                if (!offset) {
                    offset = skipBar((ULONG)bus, size, bar->address, bar->size);
                }

                if (offset) {
                    return offset;
                }
            }
        }
    }

    return 0;
}

APTR allocateBoardDma(struct ExecBase* exec_base, struct PciHosts* hosts,
    const struct pci_dev* board, ULONG size, ULONG flags)
{
    (void)board;
    (void)flags;

    if (!hosts || !hosts->first) {
        return NULL;
    }

    return allocateFilteredDma(exec_base, &hosts->shared_dma, size, skipConflicts, hosts);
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
