/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "enumeration.h"
#include <stdint.h>

struct DmarRoute {
    ULONG record; // acpi,reg-index value, counting every DMAR structure
    ULONG unit;   // reg pair, counting only DRHD records across all segments
    ULONG size;
    uint64_t physical; // Firmware address, never a guest pointer
};

// Resolve a segment-zero catalog function using the checked readPciParents
// snapshot for its host. The path identifies the firmware owner, not the
// complete set of requester aliases. No config, MMIO or DMA operations.
// Keep the table and topology stable. The optional sink sees inclusive RMRR
// ranges only after validation. Stage its results privately until success.
// Failure leaves the route unchanged.
BOOL resolveDmarDevice(const UBYTE* data, ULONG size, const struct PciConfig* config,
    const struct PciFunction* function, const UWORD parents[256], struct DmarRoute* route,
    BOOL (*reserve)(APTR, uint64_t, uint64_t), APTR context);
