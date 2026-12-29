/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/types.h>
#include <stdint.h>

struct ExecBase;
struct PciHosts;

// One entry per IVHD in firmware order. A controller described in more
// than one format shares a guest mapping. Physical is never a guest pointer.
struct IvrsWindow {
    ULONG record, base, size;
    uint64_t physical;
    UWORD device, capability;
    UBYTE type;
};

// Caller supplies the record indices and translated reg pairs. Match the
// segment-zero catalog and PCI capabilities without accessing register banks.
// Discard the scratch array on failure. No requester or DMA policy implied.
BOOL matchIvrsWindows(const struct PciHosts* hosts, const UBYTE* data, ULONG size,
    struct IvrsWindow* windows, ULONG count);

struct IvrsInventory {
    struct IvrsWindow* windows;
    ULONG count;
};

// Classic PC only. Hold the library semaphore and retain the original
// discovery catalog. Start empty. Failure leaves the result unchanged.
BOOL discoverIvrsWindows(struct ExecBase* exec_base, APTR tree_base,
    const struct PciHosts* hosts, struct IvrsInventory* result);
void freeIvrsWindows(struct ExecBase* exec_base, struct IvrsInventory* inventory);
