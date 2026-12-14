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

// Called after the complete segment has been sized, before publishing any board.
BOOL assignUnmappedBars(struct ExecBase* exec, APTR tree_base, const struct PciHosts* hosts);
