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

struct ExecBase;
struct PciHosts;

struct DmarReservation {
    struct DmarReservation* next;
    uint64_t first, last; // Inclusive firmware addresses
};

struct DmarGroup {
    struct DmarGroup* next;
    const struct PciDevice* first;
    ULONG members; // Consecutive entries in the borrowed PCI catalog
    struct DmarRoute route; // scopes.exact counts all real members of this group
    struct DmarReservation* reserved;
    ULONG registers; // Read-only guest address, zero until discovery succeeds
};

// Use the checked DMAR snapshot and the unmodified discoverPciHosts catalog.
// Hold the library semaphore and keep the catalog stable until the list is
// released. Start with an empty list. No configuration writes, controller
// handoff or DMA authorization. Failure leaves the list empty.
BOOL planDmarCatalog(struct ExecBase* exec_base, const struct PciHosts* hosts,
    const UBYTE* data, ULONG size, struct DmarGroup** groups);
void freeDmarGroups(struct ExecBase* exec_base, struct DmarGroup* groups);

struct DmarWindow {
    ULONG record, base, size;
    uint64_t physical;
};

// Match the complete register inventory in firmware order. The caller
// supplies translated guest windows. Discard the scratch array on failure.
BOOL matchDmarWindows(const UBYTE* data, ULONG size, struct DmarWindow* windows, ULONG count);

// Classic PC only. The same lifetime rules as planDmarCatalog apply.
// Validate the device tree and bind all groups without reading registers.
BOOL discoverDmarGroups(struct ExecBase* exec_base, APTR tree_base,
    const struct PciHosts* hosts, struct DmarGroup** groups);

struct DmarState {
    ULONG version, status, faults;
    uint64_t capability, extended;
};

struct DmarUnit {
    struct DmarUnit* next;
    ULONG unit;
    struct DmarWindow window;
    struct DmarState state;
    ULONG endpoint_masters, bridge_masters;
};

// Sample each distinct controller used by discoverDmarGroups. Keep the
// catalog and register mappings stable under the same library semaphore.
// A successful sample can describe active firmware. Even a zero status
// and no enabled bus masters do not establish ownership or quiescence.
// Start with an empty list. Failure leaves it empty.
BOOL sampleDmarUnits(struct ExecBase* exec_base, const struct DmarGroup* groups, struct DmarUnit** result);
void freeDmarUnits(struct ExecBase* exec_base, struct DmarUnit* units);
