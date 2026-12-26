/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "host.h"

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

// Revalidate the pending catalog before the first sizing write.
BOOL checkPciReservations(const struct PciCatalog* catalog);

// Called after the complete segment has been sized, before publishing any board.
BOOL assignUnmappedBars(struct ExecBase* exec, APTR tree_base, const struct PciHosts* hosts);
