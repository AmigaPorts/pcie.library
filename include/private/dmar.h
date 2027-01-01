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

enum DmarSourceType { DMAR_IOAPIC = 3, DMAR_HPET = 4, DMAR_NAMESPACE = 5 };

// Firmware identity is (type, number). A source ID need not be a PCI
// function and several namespace devices can share one DMA engine.
struct DmarSource {
    struct DmarSource* next;
    ULONG record, unit, registers, size;
    uint64_t physical; // DRHD firmware address, never a guest pointer
    UWORD requester;
    UBYTE type, number;
    const UBYTE* name; // Borrowed ANDD object name for namespace devices only
};

struct DmarPlan {
    struct DmarGroup* groups;
    struct DmarSource* sources;
    // Set by discovery only. Bit n means HPET n exists but has no scope.
    // Its comparators' MSI capabilities cannot be inferred from ACPI.
    ULONG unscoped_hpet[8];
    BOOL interrupts_checked, interrupt_remapping; // DMAR advertises support, not active state.
    ULONG host_width; // DMAR Host Address Width in bits
};

struct DmarInterrupts {
    ULONG ioapics[8], hpets[8];
    BOOL madt;
};

// Collect the 8-bit firmware identifiers from the checked ACPI table set.
// Start with zeroed scratch storage and discard it on any error.
BOOL collectDmarInterrupts(struct DmarInterrupts* ids, const UBYTE* data, ULONG size);
BOOL matchDmarInterrupts(const struct DmarInterrupts* ids, BOOL remapping, struct DmarPlan* plan);

struct DmarTimer {
    UBYTE number; // HPET table number, independent of discovery order
    ULONG capable, selected; // One bit per comparator for FSB delivery
};

// Supply one complete observation per block, matched by the timer owner
// to the same ACPI snapshot. Reject any selected message route, including
// masked comparators. No timer MMIO, interrupt claims or DMA authorization.
BOOL checkDmarTimers(const struct DmarPlan* plan, const struct DmarTimer* timers, ULONG count);

// Hold the library semaphore and retain the DMAR snapshot and unmodified
// discoverPciHosts catalog until release. Start empty. Failure leaves the
// plan unchanged. No configuration writes, handoff or DMA authorization.
BOOL planDmarCatalog(struct ExecBase* exec_base, const struct PciHosts* hosts,
    const UBYTE* data, ULONG size, struct DmarPlan* plan);
void freeDmarPlan(struct ExecBase* exec_base, struct DmarPlan* plan);

struct DmarWindow {
    ULONG record, base, size;
    uint64_t physical;
};

// Match the complete register inventory in firmware order. The caller
// supplies translated guest windows. Discard the scratch array on failure.
BOOL matchDmarWindows(const UBYTE* data, ULONG size, struct DmarWindow* windows, ULONG count);

// Classic PC only. The same lifetime rules as planDmarCatalog apply.
// Bind groups and firmware sources without reading controller registers.
BOOL discoverDmarPlan(struct ExecBase* exec_base, APTR tree_base,
    const struct PciHosts* hosts, struct DmarPlan* plan);

struct DmarState {
    ULONG version, status, faults;
    uint64_t capability, extended;
};

// Classic PC table storage uses CPU physical Fast RAM. Never put these
// pages in a device DMA pool or publish them through the board API.
struct DmarPages {
    APTR address;
    ULONG physical, size;
};

struct DmarUnit {
    struct DmarUnit* next;
    const struct DmarPlan* handoff; // Borrowed by the head only after successful preflight
    ULONG unit;
    struct DmarWindow window;
    struct DmarState state;
    ULONG endpoint_masters, bridge_masters;
    ULONG ioapics, hpets, namespace_devices;
    struct DmarPages tables;
    BOOL pinned; // Hardware may retain the root even on a failed handoff
};

// Sample each controller referenced by a PCI group or firmware source
// in discoverDmarPlan, including units with no PCI clients. Keep the
// catalog and register mappings stable under the same library semaphore.
// A successful sample can describe active firmware. Even a zero status
// and no enabled bus masters do not establish ownership or quiescence.
// Start with an empty list. Failure leaves it empty.
BOOL sampleDmarUnits(struct ExecBase* exec_base, const struct DmarPlan* plan, struct DmarUnit** result);
// Refuse the entire release if any tables may still be in use.
BOOL freeDmarUnits(struct ExecBase* exec_base, struct DmarUnit* units);

// After inspecting the firmware BARs and reservations, before driver
// claims. Retain the checked plan and original catalog until freeDmarUnits.
// As with sampleDmarUnits, keep the output empty on entry and on failure.
BOOL beginDmarHandoff(struct ExecBase* exec_base, const struct PciHosts* hosts, const struct DmarPlan* plan,
    const struct DmarTimer* timers, ULONG count, struct DmarUnit** result);

// Under the same library semaphore, supply fresh timer observations after
// the drivers stop. Unchanged state alone does not establish ownership or
// drain DMA. A diagnostic sample cannot substitute for beginDmarHandoff.
BOOL checkDmarHandoff(const struct PciHosts* hosts, const struct DmarUnit* units,
    const struct DmarTimer* timers, ULONG count);

// Under the same semaphore, with drivers stopped and timer routing held
// stable. Prepare all roots together, once per handoff. Failure leaves
// existing storage unchanged. No controller may reference these pages.
BOOL prepareDmarRoots(struct ExecBase* exec_base, APTR tree_base, const struct PciHosts* hosts,
    struct DmarUnit* units, const struct DmarTimer* timers, ULONG count);

// Before installing roots, with exclusive ownership of all controllers,
// stopped drivers, stable timer routing and the library semaphore held.
// Supply writable windows in unit list order. Discovery alone supplies
// read-only windows and cannot authorize this operation. Limit each command
// to polls completion reads. On failure keep masters stopped, including on
// units already drained. Does not publish tables or authorize DMA.
BOOL drainDmarHandoff(const struct PciHosts* hosts, const struct DmarUnit* units,
    const struct DmarTimer* timers, ULONG count, const struct DmarWindow* owned, ULONG windows, ULONG polls);

// Same ownership and exclusion requirements as drainDmarHandoff. Start
// with fresh, fully built tables. Retain the complete handoff while
// pinned, even on failure. Keep bus mastering disabled. Only firmware
// reservations are mapped at this point.
BOOL enableDmarTranslation(struct ExecBase* exec_base, const struct PciHosts* hosts, struct DmarUnit* units,
    const struct DmarTimer* timers, ULONG count, const struct DmarWindow* owned, ULONG windows, ULONG polls);

BOOL checkDmarRam(const struct DmarUnit* units, const UBYTE* map, ULONG bytes, ULONG base, ULONG size);

// Task context under the library semaphore. Supply a complete handoff
// sample and an empty result. Pages are zeroed and unpublished. Only
// free pages that no hardware can reference.
BOOL allocateDmarPages(struct ExecBase* exec_base, APTR tree_base, const struct DmarUnit* units,
    ULONG count, struct DmarPages* result);
void freeDmarPages(struct ExecBase* exec_base, struct DmarPages* pages);

struct DmarLayout {
    ULONG pages, domains, levels;
};

// One legacy root per unit in the complete checked list. Keep the plan
// and list stable. Build only in a fresh, unpublished allocateDmarPages
// allocation of exactly the planned size. Discard its contents on failure.
// No controller writes, cache publication or ordinary buffer mappings.
BOOL planDmarTables(const struct DmarUnit* units, const struct DmarUnit* unit, struct DmarLayout* result);
BOOL buildDmarTables(const struct DmarUnit* units, const struct DmarUnit* unit, const struct DmarPages* pages);
