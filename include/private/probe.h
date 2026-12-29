/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "config.h"
#include "resource.h"

struct PciResources {
    struct PciBar bars[6];
    struct PciBar rom;
    UBYTE count;
    UBYTE resizable;
    // Pending catalog only. Zero slots outside the host windows that
    // cannot receive a placement and are not required by a capability.
    UBYTE skip_zero;
    // Keep the status and message capability offsets and PMCSR PowerState
    // until the pending assignment is replaced by sized resources.
    UBYTE device_status;
    UBYTE power_control, power_state;
    UBYTE msi, msix;
    // Intel PCH AHCI size selectors retained across catalog passes.
    UBYTE sata_layout;
    // Nonzero for an inactive expansion ROM left unsized by discovery.
    // Preserve its register separately from known, sized resources.
    ULONG disabled_rom;
};

struct PciForwarding {
    ULONG registers[7];
    UBYTE io_control;
};

// Type 1 bus numbers and forwarding windows. Exclude Secondary Status.
static inline BOOL readBridgeForwarding(const struct PciConfig* config, ULONG device,
    struct PciForwarding* forwarding)
{
    for (unsigned i = 0; i < sizeof(forwarding->registers) / sizeof(forwarding->registers[0]); ++i) {
        unsigned offset = 0x18 + 4 * i;

        if (!readConfig(config, device, offset, offset == 0x1c ? 2 : 4, &forwarding->registers[i])) {
            return FALSE;
        }
    }

    // Secondary Bus Reset can hide children during discovery. Reject it
    // before retaining ISA Enable, VGA Enable and VGA 16-bit Decode.
    ULONG control;

    if (!readConfig(config, device, 0x3e, 2, &control) || (control & 0x40)) {
        return FALSE;
    }

    forwarding->io_control = control & 0x1c;
    return TRUE;
}

static inline BOOL sameForwarding(const struct PciForwarding* saved, const struct PciForwarding* current)
{
    for (unsigned i = 0; i < sizeof(saved->registers) / sizeof(saved->registers[0]); ++i) {
        if (saved->registers[i] != current->registers[i]) {
            return FALSE;
        }
    }

    return saved->io_control == current->io_control;
}

static inline BOOL checkBridgeForwarding(const struct PciConfig* config, ULONG device,
    const struct PciForwarding* saved)
{
    struct PciForwarding current;

    return readBridgeForwarding(config, device, &current) && sameForwarding(saved, &current);
}

// Read the original assignments while decoding is still in its firmware
// state. Keep exclusive access from this snapshot through command restore.
struct PciBarSnapshot {
    ULONG bars[6];
    struct PciForwarding forwarding;
    ULONG rom;
    UBYTE count;
    UBYTE shifts[6];
    // Command register decode bits required off for catalog sizing.
    UBYTE probe_decode;
    // Low slots of memory BARs still requiring a sizing write.
    UBYTE memory_probes;
    // Retain a disabled ROM's register for revalidation without sizing it.
    UBYTE skip_rom;
    UBYTE sata_layout;
    // SATA capability identifying QEMU's ICH9 index/data pair.
    UBYTE qemu_sata;
    UBYTE pch_smbus, qemu_smbus;
    // Capability offsets used to identify a fixed bridge BAR0 layout.
    UBYTE bridge_cap, express;
    ULONG fixed_bar0_size;
};

// Only a transport failure can be retried during recovery. A successful
// read outside AHCI mode or with a reserved MSS or ASSEL yields no layout.
static inline BOOL readSataLayout(const struct PciConfig* config, ULONG device, UBYTE* layout)
{
    ULONG value;

    if (!readConfig(config, device, 0x9c, 4, &value)) {
        return FALSE;
    }

    // Both SATAGC size selectors can be zero. Mark valid pairs separately.
    if ((value & 0x10000) || (value & 0x18) == 0x18 || (value & 7) == 7) {
        *layout = 0;
    } else {
        *layout = 0x80 | (value & 31);
    }

    return TRUE;
}

static inline BOOL sameSataLayout(const struct PciConfig* config, ULONG device, UBYTE layout)
{
    UBYTE current;

    return !layout || (readSataLayout(config, device, &current) && current == layout);
}

ULONG pchSataMask(UBYTE layout, unsigned index);

static inline uint64_t fixedBarMask(const struct PciBarSnapshot* snapshot, unsigned index)
{
    if (snapshot->fixed_bar0_size && !index) {
        if (!(snapshot->bars[0] & 4)) {
            return ~(snapshot->fixed_bar0_size - 1U);
        }

        return ~(uint64_t)(snapshot->fixed_bar0_size - 1) | 4;
    }

    if (snapshot->pch_smbus && index == 4) {
        return 0xffe1;
    }

    if (snapshot->qemu_smbus && index == 4) {
        return 0xffffffc1;
    }

    if (snapshot->qemu_sata) {
        if (index == 4) {
            return 0xffffffe1;
        }

        if (index == 5) {
            return 0xfffff000;
        }
    }

    return snapshot->sata_layout ? pchSataMask(snapshot->sata_layout, index) : 0;
}

struct PciProbe {
    const struct PciConfig* config;
    ULONG device, identity, class_revision, header, command;
    UBYTE device_status;
    UBYTE power_control, power_state;
    UBYTE msi, msix;
};

static inline BOOL sameProbeClass(const struct PciProbe* function)
{
    ULONG value;

    return readConfig(function->config, function->device, 8, 4, &value) && value == function->class_revision;
}

static inline BOOL hasProbeChecks(const struct PciProbe* function)
{
    return function->device_status || function->power_control || function->msi || function->msix;
}

// Enabled message interrupts, power changes and pending requests prevent
// sizing. Passing these checks cannot establish exclusive access.
BOOL readProbeCapabilities(struct PciProbe* function, BOOL handoff);
BOOL checkHandoffCapabilities(const struct PciConfig* config, ULONG device);
BOOL prepareProbe(struct PciProbe* function);
BOOL probeRequestsIdle(const struct PciProbe* function);
BOOL sameProbeState(const struct PciProbe* function);

BOOL snapshotBars(const struct PciConfig* config, ULONG device, ULONG header, struct PciBarSnapshot* snapshot);
// Catalog discovery never sizes an unassigned expansion ROM. Pass NULL
// for the probe when live sizes cover every standard BAR.
BOOL probeSavedBars(const struct PciProbe* function, const struct PciBarSnapshot* snapshot,
    struct PciResources* resources);

// Internal operation for a library-owned function. The caller must
// exclude configuration changes and all users of its resources for the entire
// operation. I/O and memory decoding must already be disabled. Bus mastering
// controls outgoing transactions and is preserved; this does not stop DMA.
// Supports endpoint and PCI bridge headers. Upper halves of 64-bit BARs remain
// empty in the result. Bridge forwarding windows are not BARs and are untouched.
// Restore every probed BAR before decoding its response, including on errors.
// Failure leaves output unchanged; an inaccessible/disappearing device can still
// prevent restoration. No command/status writes, allocation or address mapping.
BOOL probeResources(const struct PciConfig* config, ULONG device, struct PciResources* resources);
