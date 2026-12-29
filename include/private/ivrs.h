/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/types.h>
#include <stdint.h>

struct ExecBase;
struct PciHosts;
struct PciDevice;

// One entry per IVHD in firmware order. A controller described in more
// than one format shares a guest mapping. Physical is never a guest pointer.
struct IvrsWindow {
    ULONG record, base, size;
    uint64_t physical;
    UWORD device, capability;
    UBYTE type;
    const UBYTE* entries; // Borrowed from the immutable IVRS table
    UWORD length;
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

struct IvrsSetting {
    UBYTE flags;
    BOOL ats_disabled;
};

struct IvrsRoute {
    const struct PciDevice* device;
    const struct IvrsWindow* window;
    const struct IvrsRoute* first; // First catalog member sharing this requester
    UWORD requester;
    struct IvrsSetting function_setting, requester_setting;
};

struct IvrsPlan {
    struct IvrsRoute* routes;
    ULONG count;
};

// Keep the checked inventory, tree and discovery catalog stable until the
// plan is freed. Start empty. Failure leaves the result unchanged. PCI
// requester coverage only, without IVMD policy or DMA authorization.
BOOL planIvrsCatalog(struct ExecBase* exec_base, const struct PciHosts* hosts,
    const struct IvrsInventory* inventory, struct IvrsPlan* result);
void freeIvrsPlan(struct ExecBase* exec_base, struct IvrsPlan* plan);
