/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "enumeration.h"
#include <stdint.h>

struct DmarTopology {
    UWORD parents[256]; // readPciParents snapshot
    UBYTE port[256];    // upstream bridge's PCIe Device/Port Type per secondary bus
};

struct DmarCoverage {
    ULONG expected, exact;
};

struct DmarRoute {
    ULONG record; // acpi,reg-index value, counting every DMAR structure
    ULONG unit;   // reg pair, counting only DRHD records across all segments
    ULONG size;
    uint64_t physical; // Firmware address, never a guest pointer
    UWORD requester;
    BOOL shared;
    struct DmarCoverage scopes;
};

// Resolve a segment-zero catalog function and its PCIe-to-PCI bridge alias.
// Walk each real function once across all hosts. Sum exact and require it
// to equal expected before accepting the catalog. Combine reservations for
// devices sharing a requester. No config, MMIO or DMA operations.
// Keep the table and topology stable. The optional sink sees inclusive RMRR
// ranges only after validation. Stage its results privately until success.
// Failure leaves the route unchanged.
BOOL resolveDmarDevice(const UBYTE* data, ULONG size, const struct PciConfig* config,
    const struct PciFunction* function, const struct DmarTopology* topology, struct DmarRoute* route,
    BOOL (*reserve)(APTR, uint64_t, uint64_t), APTR context);
