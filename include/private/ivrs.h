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
    const UBYTE* memory; // Consecutive IVMD records following this IVHD
    ULONG memory_count;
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

enum IvrsMemoryFlags {
    IVRS_UNITY = 1,
    IVRS_READ = 2,
    IVRS_WRITE = 4,
    IVRS_EXCLUSION = 8
};

struct IvrsMemory {
    struct IvrsMemory* next;
    uint64_t first, last; // Inclusive physical bytes, without rounding
    UWORD first_device, last_device; // Original scope within this controller
    UBYTE flags; // Zero prohibits mapping. Exclusion overrides the other bits.
};

struct IvrsRoute {
    const struct PciDevice* device;
    const struct IvrsWindow* window;
    const struct IvrsRoute* first; // First catalog member sharing this requester
    UWORD requester;
    struct IvrsSetting function_setting, requester_setting;
    struct IvrsMemory* memory; // Read through first->memory for the whole group
};

struct IvrsPlan {
    struct IvrsRoute* routes;
    ULONG count;
};

// Keep the checked inventory, tree and discovery catalog stable until the
// plan is freed. Start empty. Failure leaves the result unchanged. Includes
// IVMD requirements for catalog requesters only. Does not authorize DMA.
BOOL planIvrsCatalog(struct ExecBase* exec_base, const struct PciHosts* hosts,
    const struct IvrsInventory* inventory, struct IvrsPlan* result);
void freeIvrsPlan(struct ExecBase* exec_base, struct IvrsPlan* plan);
