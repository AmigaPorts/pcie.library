/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "host.h"
#include "msi.h"

struct PciExtent {
    struct PciExtent* next;
    uint64_t first;
    uint64_t last;
    uint64_t offset;
};

struct PciAllocation {
    struct ExecBase* exec;
    struct PciExtent* producers;
    struct PciExtent* reserved;
};

BOOL readAllocationRanges(struct PciAllocation* pool, APTR tree_base, APTR bridge);
void freeAllocationRanges(struct PciAllocation* pool);

// Discovery also needs these placement rules when deciding whether
// another function's disabled expansion ROM needs an exact size.
static inline BOOL canAssignPciBars(const struct PciDevice* device)
{
    return !(device->info.function.header_type & 0x7f) &&
        !(device->info.command & 7) && !device->board.owner;
}

static inline BOOL needsPciAddress(const struct PciDevice* device, unsigned index)
{
    const struct PciBar* bar = &device->resources.bars[index];

    return bar->size && !(bar->config & 1) && (!bar->address || !device->mappings.bars[index]);
}

// A zero slot can still contain required registers. Extend only a
// scratch copy, never the resources used for mapping or publication.
static inline BOOL boundRequiredBars(const struct PciDevice* device, const struct PciMsix* msix,
    struct PciResources* bounds)
{
    const struct PciFunction* function = &device->info.function;

    return (!msix->offset || boundMsixBars(msix, bounds)) &&
        (function->class_code != 0x0c0330 || checkXhciBar(bounds, FALSE)) &&
        (function->class_code != 0x010601 || checkSataBar(device->config, function->device, bounds, FALSE));
}

// Only inactive endpoints can receive new placements. A PCI-to-PCI
// bridge keeps its own BARs in place even with forwarding disabled.
static inline BOOL canSkipZeroBars(const struct PciDevice* device, unsigned count)
{
    return (count == 6 && (device->info.command & 7)) ||
        (count == 2 && (device->info.function.class_code >> 8) == 0x0604);
}

// Only the low slot of an unsized memory BAR can be excluded this
// way. A zero high dword is part of the preceding 64-bit resource.
static inline unsigned zeroBarSlots(const struct PciResources* bounds)
{
    unsigned skip = 0;

    for (unsigned i = 0; i < bounds->count; ++i) {
        const struct PciBar* bar = &bounds->bars[i];

        if ((bar->config & 7) == 4) {
            ++i;
        } else if (!bar->config && !bar->size) {
            skip |= 1U << i;
        }
    }

    return skip;
}

// Revalidate the pending catalog before the first sizing write.
BOOL checkPciReservations(const struct PciCatalog* catalog);

// Called after the complete segment has been sized, before publishing any board.
BOOL assignUnmappedBars(struct ExecBase* exec, APTR tree_base, const struct PciHosts* hosts);
