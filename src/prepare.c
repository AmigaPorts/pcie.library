/* SPDX-License-Identifier: MPL-2.0 */
#include "allocation.h"

// The QEMU root port puts its MSI-X table and pending bits in BAR0.
// Both PCI bridges use BAR0 for the 31-slot hot-plug controller instead.
static BOOL readBridgeLayout(const struct PciConfig* config, ULONG slot, ULONG id,
    UBYTE* bridge_cap, UBYTE* express)
{
    ULONG shpc, available, offset, flags;

    if (!readBarCapability(config, slot, 0x0c, &shpc, &available) || (shpc && available < 8)) {
        return FALSE;
    }

    *bridge_cap = shpc;
    if (id == 1 && !shpc) {
        *express = 0;
        return TRUE;
    }

    if (!readBarCapability(config, slot, 0x10, &offset, &available)) {
        return FALSE;
    }

    *express = offset;
    if (id == 1) {
        return !offset;
    }

    // PCI Express v2, Root Port or PCI Express to PCI/PCI-X Bridge.
    if (!offset || available < 12 || !readConfig(config, slot, offset + 2, 2, &flags)) {
        return FALSE;
    }

    if (id == 0x000e) {
        return shpc && (flags & 255) == 0x72;
    }

    struct PciMsix msix;
    if (id != 0x000c || shpc || (flags & 255) != 0x42 || !readMsixCapability(config, slot, &msix) ||
        !msix.offset || msix.vectors != 1 || msix.table_bar || msix.table_offset ||
        msix.pending_bar || msix.pending_offset != 0x800) {
        return FALSE;
    }

    *bridge_cap = msix.offset;
    return TRUE;
}

static ULONG fixedBar0Size(const struct PciDevice* device, const struct PciBarSnapshot* snapshot)
{
    const struct PciFunction* function = &device->info.function;
    const ULONG* bars = snapshot->bars;

    if (snapshot->bridge_cap) {
        return function->device_id == 0x000c ? 4096 : 256;
    }

    if (snapshot->count != 6 || snapshot->shifts[0]) {
        return 0;
    }

    // QEMU xHCI revision 1 puts the controller and MSI-X arrays in
    // one 16 KiB register window. Other xHCI implementations can differ.
    if (function->vendor_id == 0x1b36 && function->device_id == 0x000d &&
        classRevision(function) == 0x0c033001 && (bars[0] & 15) == 4 &&
        !bars[2] && !bars[3] && !bars[4] && !bars[5] && !snapshot->rom) {
        return 0x4000;
    }

    // Intel 100 Series/C230 PCH-H, 332691-001EN PM_DATA_BAR, SMBMBAR,
    // SBA and sections 15.1.9-10 (MEI), 18.1.11 (xHCI), 20.1.12-13 (thermal).
    if (function->vendor_id != 0x8086) {
        return 0;
    }

    if (function->device_id == 0xa121 && function->class_code == 0x058000 &&
        (function->device >> 8) == device->config->first_bus && !(bars[0] & 15) &&
        !bars[1] && !bars[2] && !bars[3] && !bars[4] && !bars[5]) {
        return 0x4000;
    }

    if ((bars[0] & 15) != 4) {
        return 0;
    }

    if (function->device_id == 0xa12f && function->class_code == 0x0c0330) {
        return 0x10000;
    }

    if ((function->device >> 8) != device->config->first_bus) {
        return 0;
    }

    // SMBMBAR implements bits 63:8. SBA implements only bits 15:5.
    // Leave I/O decoding active only when SBA is the sole port BAR.
    if (function->device_id == 0xa123 && function->class_code == 0x0c0500 &&
        !bars[2] && !bars[3] && !bars[5] && !snapshot->shifts[4] &&
        (bars[4] & 0xffff001f) == 1 && (bars[4] & 0xffe0)) {
        return 0x100;
    }

    if ((function->device_id == 0xa131 && function->class_code == 0x118000) ||
        ((function->device_id == 0xa13a || function->device_id == 0xa13b) && function->class_code == 0x078000)) {
        return 0x1000;
    }

    return 0;
}

// Both ICH9 functions use real Intel device IDs. Check the emulated
// subsystem before using model-specific masks and again after translation.
static BOOL sameQemuSubsystem(const struct PciConfig* config, ULONG slot)
{
    ULONG subsystem;

    return readConfig(config, slot, 0x2c, 4, &subsystem) && subsystem == 0x11001af4;
}

// Check the SATA 1.0 index/data pair at BAR4 + 16.
static BOOL readQemuSata(const struct PciConfig* config, ULONG slot, UBYTE* capability)
{
    ULONG offset, available, revision, location;

    if (!readBarCapability(config, slot, 0x12, &offset, &available)) {
        return FALSE;
    }

    *capability = 0;
    if (!offset) {
        return TRUE;
    }

    if (available < 8 || !readConfig(config, slot, offset + 2, 1, &revision) ||
        !readConfig(config, slot, offset + 4, 4, &location)) {
        return FALSE;
    }

    if (revision == 0x10 && location == 0x48) {
        *capability = offset;
    }

    return TRUE;
}

BOOL snapshotDeviceBars(const struct PciDevice* device, struct PciBarSnapshot* snapshot)
{
    const struct PciFunction* function = &device->info.function;
    ULONG slot = function->device;

    if (!snapshotBars(device->config, slot, function->header_type, snapshot)) {
        return FALSE;
    }

    // Only these revision 0 models have verified sizes. Neither SHPC
    // nor MSI-X specifies the full size of a bridge BAR.
    const ULONG* bars = snapshot->bars;
    if (function->vendor_id == 0x1b36 && classRevision(function) == 0x06040000 &&
        snapshot->count == 2 && !snapshot->rom && !snapshot->shifts[0]) {
        ULONG id = function->device_id;
        BOOL root = id == 0x000c && bars[0] && !(bars[0] & 15) && !bars[1];
        BOOL bridge = (id == 1 || id == 0x000e) && (bars[0] & 15) == 4 &&
            ((bars[0] & ~15U) || bars[1]);

        if ((root || bridge) && !readBridgeLayout(device->config, slot, id,
            &snapshot->bridge_cap, &snapshot->express)) {
            return FALSE;
        }
    }

    // Keep both halves of an assigned BAR untouched before handoff.
    // On xHCI a sizing write can also set BAR write status in USBLEGCTLSTS.
    ULONG size = fixedBar0Size(device, snapshot);

    if (size && ((bars[0] & ~15U) || ((bars[0] & 4) && bars[1]))) {
        snapshot->fixed_bar0_size = size;
        snapshot->memory_probes &= ~1U;

        if (function->device_id == 0xa123) {
            snapshot->pch_smbus = TRUE;
            snapshot->probe_decode &= ~1U;
        }

        if (!snapshot->memory_probes && !snapshot->rom) {
            snapshot->probe_decode &= ~2U;
        }

        return TRUE;
    }

    // QEMU ICH9 revision 2 has a 32-bit I/O decoder at BAR4 on
    // both functions. Keep the usual checks for unassigned slots.
    if (function->vendor_id == 0x8086 && (device->info.command & 7) && device->info.has_subsystem &&
        device->info.subsystem_vendor == 0x1af4 && device->info.subsystem_device == 0x1100 &&
        snapshot->count == 6 && !snapshot->rom && !snapshot->shifts[5] &&
        !bars[0] && !bars[1] && !bars[2] && !bars[3] && (bars[4] & ~3U) && (bars[4] & 3) == 1) {
        if (function->device_id == 0x2930 && classRevision(function) == 0x0c050002 && !bars[5] &&
            !snapshot->shifts[0] && !snapshot->shifts[1] && !snapshot->shifts[2] && !snapshot->shifts[3]) {
            // PM SMBus exposes one 64-byte port range.
            if (!sameQemuSubsystem(device->config, slot)) {
                return FALSE;
            }

            snapshot->qemu_smbus = TRUE;
            snapshot->probe_decode &= ~1U;
        } else if (function->device_id == 0x2922 && classRevision(function) == 0x01060102 &&
            bars[5] && !(bars[5] & 15)) {
            // AHCI exposes a 32-byte port range and a 4 KiB ABAR.
            if (!sameQemuSubsystem(device->config, slot) ||
                !readQemuSata(device->config, slot, &snapshot->qemu_sata)) {
                return FALSE;
            }

            if (snapshot->qemu_sata) {
                snapshot->memory_probes &= ~(1U << 5);
                snapshot->probe_decode &= ~1U;
            }
        }
    }

    // Restrict the PCH-H layout to the integrated AHCI function with
    // assigned memory BARs. Leave placement and other controllers alone.
    if (function->vendor_id != 0x8086 || function->device_id != 0xa102 ||
        function->class_code != 0x010601 || (slot >> 8) != device->config->first_bus ||
        snapshot->count != 6 || snapshot->rom) {
        return TRUE;
    }

    for (unsigned i = 0; i < 6; ++i) {
        if (snapshot->shifts[i] || !bars[i]) {
            return TRUE;
        }
    }

    if (((bars[0] | bars[1] | bars[5]) & 15) ||
        (bars[2] & 3) != 1 || (bars[3] & 3) != 1 || (bars[4] & 0xffff001f) != 1) {
        return TRUE;
    }

    if (!checkCatalogFunction(device) || !readSataLayout(device->config, slot, &snapshot->sata_layout) ||
        !snapshot->sata_layout) {
        return FALSE;
    }

    // A zero port base does not change the memory layout. Only BAR2
    // and BAR3 need sizing writes, with I/O decoding disabled.
    snapshot->memory_probes = 0;
    snapshot->probe_decode = 1;
    return TRUE;
}

static BOOL sameAssignments(const struct PciBarSnapshot* saved, const struct PciBarSnapshot* current)
{
    if (saved->count != current->count || saved->rom != current->rom) {
        return FALSE;
    }

    for (unsigned i = 0; i < saved->count; ++i) {
        if (saved->bars[i] != current->bars[i] || saved->shifts[i] != current->shifts[i]) {
            return FALSE;
        }
    }

    return saved->count != 2 || sameForwarding(&saved->forwarding, &current->forwarding);
}

static BOOL sameHeaderAndBars(const struct PciProbe* function, const struct PciBarSnapshot* saved)
{
    const struct PciConfig* config = function->config;
    ULONG slot = function->device;
    struct PciBarSnapshot current;
    ULONG identity, header;

    return readConfig(config, slot, 0, 4, &identity) && identity == function->identity &&
        readConfig(config, slot, 14, 1, &header) && header == function->header &&
        snapshotBars(config, slot, header, &current) && sameAssignments(saved, &current);
}

static BOOL sameConfiguration(const struct PciProbe* function, const struct PciBarSnapshot* saved)
{
    const struct PciConfig* config = function->config;
    ULONG slot = function->device, command;
    UBYTE bridge_cap, express, sata;

    if (saved->bridge_cap && (!readBridgeLayout(config, slot, function->identity >> 16,
        &bridge_cap, &express) || bridge_cap != saved->bridge_cap || express != saved->express)) {
        return FALSE;
    }

    if ((saved->qemu_sata || saved->qemu_smbus) && !sameQemuSubsystem(config, slot)) {
        return FALSE;
    }

    if (saved->qemu_sata && (!readQemuSata(config, slot, &sata) || sata != saved->qemu_sata)) {
        return FALSE;
    }

    // Keep the assignments stable across SATAGC even on the final
    // publication check, when no subsequent probe will catch a move.
    return sameHeaderAndBars(function, saved) &&
        (!saved->sata_layout || (sameSataLayout(config, slot, saved->sata_layout) &&
            sameHeaderAndBars(function, saved))) &&
        sameProbeClass(function) &&
        readConfig(config, slot, 4, 2, &command) && command == function->command && command != 0xffff;
}

BOOL prepareUnprobedResources(APTR tree_base, APTR bridge, struct PciDevice* device,
    const struct PciBarSnapshot* saved, const struct PciResources* resources)
{
    struct PciDevice pending = *device;

    if (saved->count == 2 && !sameForwarding(&device->info.forwarding, &saved->forwarding)) {
        return FALSE;
    }

    // Both firmware properties can agree on a stale size. Reject that
    // assignment before translating it, even if its base is unchanged.
    ULONG size = fixedBar0Size(device, saved);

    if ((size && resources->bars[0].size != size) ||
        ((saved->pch_smbus || saved->qemu_smbus) && resources->bars[4].mask != fixedBarMask(saved, 4))) {
        return FALSE;
    }

    unsigned resizable = 0;
    for (unsigned i = 0; i < saved->count; ++i) {
        uint64_t mask = saved->sata_layout || saved->qemu_sata ? fixedBarMask(saved, i) : 0;
        if (mask && resources->bars[i].mask != mask) {
            return FALSE;
        }

        if (saved->shifts[i]) {
            if (resources->bars[i].size != (UINT64_C(1) << saved->shifts[i])) {
                return FALSE;
            }

            resizable |= 1U << i;
        }
    }

    if (!prepareDeviceResources(tree_base, bridge, &pending, resources)) {
        return FALSE;
    }

    // Firmware can move a BAR while its CPU address is being resolved.
    // Retain the original record unless the entire function still matches.
    const struct PciFunction* info = &device->info.function;
    const struct PciProbe function = {
        .config = device->config, .device = info->device,
        .identity = (ULONG)info->device_id << 16 | info->vendor_id,
        .class_revision = classRevision(info), .header = info->header_type, .command = device->info.command
    };

    if (!sameConfiguration(&function, saved)) {
        return FALSE;
    }

    pending.resources.resizable = resizable;
    pending.resources.sata_layout = saved->sata_layout;
    *device = pending;
    return TRUE;
}

static BOOL restoreCommand(const struct PciProbe* function, ULONG command, const struct PciBarSnapshot* saved)
{
    const struct PciConfig* config = function->config;
    ULONG slot = function->device;

    // Retry a transport failure once. A retry can recover the hardware
    // state, but the original failure still prevents publication.
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        struct PciBarSnapshot current;
        ULONG identity, header, observed;

        if (!readConfig(config, slot, 0, 4, &identity) || !readConfig(config, slot, 14, 1, &header)) {
            continue;
        }

        if (identity != function->identity || header != function->header) {
            return FALSE;
        }

        if (!snapshotBars(config, slot, header, &current) || !readConfig(config, slot, 4, 2, &observed)) {
            continue;
        }

        // A BAR checked earlier can change while a later BAR is sized or
        // mapped. Never re-enable decoding over a different assignment.
        if (observed != function->command || !sameAssignments(saved, &current)) {
            return FALSE;
        }

        if (saved->sata_layout) {
            UBYTE layout;

            if (!readSataLayout(config, slot, &layout)) {
                continue;
            }

            if (layout != saved->sata_layout) {
                return FALSE;
            }

            // Matching selectors and BARs are not enough to restore I/O
            // decoding if the function changed during the SATAGC read.
            ULONG class_revision;

            if (!readConfig(config, slot, 0, 4, &identity) ||
                !readConfig(config, slot, 8, 4, &class_revision) ||
                !readConfig(config, slot, 14, 1, &header)) {
                continue;
            }

            if (identity != function->identity || class_revision != function->class_revision ||
                header != function->header) {
                return FALSE;
            }

            if (!snapshotBars(config, slot, header, &current) || !readConfig(config, slot, 4, 2, &observed)) {
                continue;
            }

            if (observed != function->command || !sameAssignments(saved, &current)) {
                return FALSE;
            }
        }

        if (command == function->command) {
            return attempt == 0;
        }

        BOOL written = writeConfig(config, slot, 4, 2, command);

        if (readConfig(config, slot, 4, 2, &observed) && observed == command) {
            return written && attempt == 0;
        }
    }

    return FALSE;
}

static BOOL validBridgeBuses(const struct PciConfig* config, ULONG slot, ULONG numbers)
{
    unsigned primary = numbers & 255;
    unsigned secondary = (numbers >> 8) & 255;
    unsigned subordinate = (numbers >> 16) & 255;

    return (!secondary && !subordinate) || (primary == (slot >> 8) && primary < secondary &&
        secondary <= subordinate && subordinate <= config->last_bus);
}

// A later pass must not adopt a new power state or silently lose a
// status or message check while preparing a function or its bridge.
static BOOL prepareCatalogProbe(const struct PciDevice* device, struct PciProbe* probe)
{
    const struct PciResources* saved = &device->resources;

    if (!prepareProbe(probe)) {
        return FALSE;
    }

    return device->resources_prepared || !saved->count ||
        (probe->device_status == saved->device_status && probe->power_control == saved->power_control &&
            probe->msi == saved->msi && probe->msix == saved->msix &&
            (!probe->power_control || probe->power_state == saved->power_state));
}

// Disabling bridge decode also affects forwarding. Check the entire live
// bus interval, including functions whose own BARs need no sizing.
static BOOL checkBridgeRequests(const struct PciCatalog* catalog, const struct PciProbe* bridge, ULONG numbers)
{
    const struct PciConfig* config = bridge->config;
    ULONG current;
    unsigned secondary = (numbers >> 8) & 255;
    unsigned subordinate = (numbers >> 16) & 255;

    if (secondary || subordinate) {
        for (const struct PciDevice* child = catalog->first; child; child = child->next) {
            ULONG slot = child->info.function.device;
            unsigned bus = slot >> 8;

            if (child->config != config || bus < secondary || bus > subordinate) {
                continue;
            }

            struct PciProbe probe = {.config = config, .device = slot};

            if (!checkCatalogFunction(child) || !prepareCatalogProbe(child, &probe)) {
                return FALSE;
            }

            if ((child->info.function.header_type & 0x7f) == 1 &&
                !checkBridgeForwarding(config, slot, &child->info.forwarding)) {
                return FALSE;
            }

            if (!checkCatalogFunction(child)) {
                return FALSE;
            }
        }
    }

    return readConfig(config, bridge->device, 0x18, 4, &current) && current == numbers;
}

// Retain the register values for revalidation, including the upper dword
// and disabled ROM. Keep lengths supplied by the device for preflight.
static BOOL checkAssignedBases(const struct PciCatalog* catalog, const struct PciDevice* device,
    const struct PciBarSnapshot* snapshot, struct PciResources* bounds)
{
    *bounds = (struct PciResources){.count = snapshot->count, .sata_layout = snapshot->sata_layout};

    for (unsigned i = 0; i < snapshot->count; ++i) {
        struct PciBar* bar = &bounds->bars[i];
        ULONG low = snapshot->bars[i];
        unsigned shift = snapshot->shifts[i];
        uint64_t mask = fixedBarMask(snapshot, i);

        if (mask) {
            BOOL wide = (low & 7) == 4;
            ULONG high = wide ? snapshot->bars[i + 1] : 0;

            if (!decodeBar(low, high, (ULONG)mask, mask >> 32, bar)) {
                return FALSE;
            }

            if (wide) {
                ++i;
            }

            continue;
        }

        bar->config = low;
        bar->address = low & (low & 1 ? ~3U : ~15U);

        if (shift) {
            // Classic has no runtime helper for variable 64-bit left shifts.
            bar->size = shift < 32 ? 1U << shift : (uint64_t)(1U << (shift - 32)) << 32;
            bounds->resizable |= 1U << i;
        }

        if ((low & 7) == 4) {
            ++i;
            uint64_t high = (uint64_t)snapshot->bars[i] << 32;

            bar->config |= high;
            bar->address |= high;
        }
    }

    bounds->rom.config = snapshot->rom;
    bounds->rom.address = snapshot->rom & ~0x7ffU;

    // Earlier functions may have been sized since our read-only pass.
    // Do not probe a changed assignment even if it is still disjoint.
    const struct PciResources* saved = &device->resources;
    if (!device->resources_prepared && saved->count) {
        if (saved->count != bounds->count || saved->rom.config != bounds->rom.config ||
            saved->sata_layout != bounds->sata_layout) {
            return FALSE;
        }

        for (unsigned i = 0; i < saved->count; ++i) {
            if (saved->bars[i].config != bounds->bars[i].config || saved->bars[i].size != bounds->bars[i].size) {
                return FALSE;
            }
        }
    }

    return checkCatalogAssignments(catalog, device, bounds);
}

// A disabled expansion ROM has no mapping. Its size can still affect
// placement of another endpoint on this host. An unsized candidate
// might have an unassigned memory BAR even when all its slots read zero.
static BOOL mayPlaceBars(const struct PciCatalog* catalog, const struct PciConfig* config)
{
    for (const struct PciDevice* device = catalog->first; device; device = device->next) {
        if (device->config != config || !canAssignPciBars(device)) {
            continue;
        }

        if (!device->resources_prepared) {
            return TRUE;
        }

        for (unsigned i = 0; i < device->resources.count; ++i) {
            if (needsPciAddress(device, i)) {
                return TRUE;
            }
        }
    }

    return FALSE;
}

// Decide before checking for idle interrupts and requests if the only
// remaining probes would be inaccessible zero slots or a disabled ROM.
// Leave mixed functions to the catalog's normal two sizing passes.
static BOOL planReadOnly(APTR tree_base, APTR bridge, const struct PciCatalog* catalog,
    const struct PciDevice* device, struct PciBarSnapshot* snapshot, const struct PciResources* resources)
{
    if (snapshot->probe_decode != 2 || (snapshot->rom & 0x7ff)) {
        return TRUE;
    }

    unsigned probes = snapshot->memory_probes;
    if (probes) {
        if (!canSkipZeroBars(device, snapshot->count) || probes != zeroBarSlots(resources)) {
            return TRUE;
        }

        ULONG logical;
        enum PciAddressResult result = lookupPciAddress(tree_base, bridge, PCI_MEMORY32, 0, 1, &logical);

        if (result != PCI_ADDRESS_OUTSIDE_WINDOW) {
            return result != PCI_ADDRESS_INVALID;
        }

        struct PciMsix msix;
        struct PciResources bounds = *resources;

        if (!readMsixCapability(device->config, device->info.function.device, &msix) ||
            !boundRequiredBars(device, &msix, &bounds)) {
            return FALSE;
        }

        if (probes != zeroBarSlots(&bounds)) {
            return TRUE;
        }
    }

    if (snapshot->rom && (!(device->info.command & 7) || mayPlaceBars(catalog, device->config))) {
        return TRUE;
    }

    snapshot->memory_probes = 0;
    snapshot->skip_rom = snapshot->rom != 0;
    snapshot->probe_decode = 0;
    return TRUE;
}

static BOOL prepareDevice(APTR tree_base, APTR bridge, struct PciCatalog* catalog,
    struct pci_dev* board, BOOL allow_probe)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (!tree_base || !bridge || !device || (!allow_probe && device->resources_prepared) ||
        device->interrupt_set || device->interrupt_allocation ||
        device->interrupt_type || device->interrupt_server || device->interrupt_provider ||
        device->interrupt_library) {
        return FALSE;
    }

    const struct PciConfig* config = device->config;
    ULONG slot = device->info.function.device;
    if (!checkCatalogFunction(device)) {
        return FALSE;
    }

    ULONG identity = (ULONG)device->info.function.device_id << 16 | device->info.function.vendor_id;
    ULONG header = device->info.function.header_type;
    ULONG command = device->info.command;
    struct PciBarSnapshot snapshot;

    if (!snapshotDeviceBars(device, &snapshot) ||
        (snapshot.count == 2 && !sameForwarding(&device->info.forwarding, &snapshot.forwarding))) {
        return FALSE;
    }

    struct PciResources resources;
    BOOL supplied;

    if (!readAssignedBars(tree_base, bridge, &device->info.function, &snapshot, &resources, &supplied)) {
        return FALSE;
    }

    if (supplied) {
        return checkCatalogAssignments(catalog, device, &resources) &&
            prepareUnprobedResources(tree_base, bridge, device, &snapshot, &resources);
    }

    if (!checkAssignedBases(catalog, device, &snapshot, &resources)) {
        return FALSE;
    }

    // Validate the route even if all the bridge's remaining slots can
    // be left untouched and no downstream request check will follow.
    if (snapshot.count == 2 && (snapshot.probe_decode || snapshot.bridge_cap) &&
        !validBridgeBuses(config, slot, snapshot.forwarding.registers[0])) {
        return FALSE;
    }

    // The catalog checked address zero before probing any host. Apply
    // its exclusions only after verifying every pending BAR again.
    if (allow_probe && !device->resources_prepared && device->resources.count) {
        if (canSkipZeroBars(device, snapshot.count)) {
            snapshot.memory_probes &= ~device->resources.skip_zero;
        }

        if ((command & 7) && snapshot.rom && !(snapshot.rom & 0x7ff) && !mayPlaceBars(catalog, config)) {
            snapshot.skip_rom = TRUE;
        }

        if (!snapshot.memory_probes && (!snapshot.rom || snapshot.skip_rom)) {
            snapshot.probe_decode &= ~2U;
        }
    }

    // Host and ISA bridges describe system decoding, not endpoint BARs. Their
    // decode-enable bits can be read-only one (RAM and legacy I/O stay enabled).
    // A type-0 system bridge with no assigned BAR or ROM needs no sizing writes;
    // the host apertures are described by the firmware's device-tree ranges.
    // Do not apply this to endpoints or silently discard a nonzero bridge BAR.
    ULONG bridge_class = device->info.function.class_code >> 8;

    if (snapshot.probe_decode && (bridge_class == 0x0600 || bridge_class == 0x0601) && !(header & 0x7f)) {
        BOOL empty = !snapshot.rom;

        for (unsigned i = 0; i < snapshot.count; ++i) {
            if (snapshot.bars[i]) {
                empty = FALSE;
            }
        }

        if (empty) {
            const struct PciResources resources = {.count = 6};

            return prepareUnprobedResources(tree_base, bridge, device, &snapshot, &resources);
        }
    }

    if (snapshot.fixed_bar0_size || snapshot.qemu_sata || snapshot.qemu_smbus || !allow_probe ||
        (snapshot.count == 2 && !device->resources.count)) {
        if (!planReadOnly(tree_base, bridge, catalog, device, &snapshot, &resources)) {
            return FALSE;
        }
    }

    // No sizing writes means no need to interrupt decoding or forwarding.
    // Revalidate the live sizes and assignments after address translation.
    if (!snapshot.probe_decode) {
        return probeSavedBars(NULL, &snapshot, &resources) &&
            prepareUnprobedResources(tree_base, bridge, device, &snapshot, &resources);
    }

    ULONG disabled = command & ~(ULONG)snapshot.probe_decode, observed;
    const struct PciProbe original = {
        .config = config, .device = slot, .identity = identity,
        .class_revision = classRevision(&device->info.function), .header = header, .command = command
    };
    struct PciProbe function = original;
    function.command = disabled;

    if ((command & 3) && (header & 0x7f) == 1 &&
        !checkBridgeRequests(catalog, &original, snapshot.forwarding.registers[0])) {
        return FALSE;
    }

    if (!prepareCatalogProbe(device, &function)) {
        return FALSE;
    }

    // Include functions that would go directly to a mask write with both
    // decode bits already clear. The actual probe takes a fresh snapshot.
    if (!allow_probe || (command & 3)) {
        if (!sameConfiguration(&original, &snapshot) || !probeRequestsIdle(&function) ||
            (hasProbeChecks(&function) && !sameConfiguration(&original, &snapshot))) {
            return FALSE;
        }
    }

    if (!allow_probe) {
        resources.device_status = function.device_status;
        resources.power_control = function.power_control;
        resources.power_state = function.power_state;
        resources.msi = function.msi;
        resources.msix = function.msix;
        device->resources = resources;
        return TRUE;
    }

    // Word transactions preserve adjacent write-one-to-clear status. The caller
    // excludes BAR consumers. Bus mastering controls outgoing transactions, not
    // BAR decoding; preserve it throughout rather than trying to stop device DMA.
    if (command != disabled) {
        BOOL written = writeConfig(config, slot, 4, 2, disabled);
        BOOL read = readConfig(config, slot, 4, 2, &observed);

        if (!written || !read || observed != disabled ||
            (snapshot.count == 2 && !sameConfiguration(&function, &snapshot))) {
            restoreCommand(&function, command, &snapshot);
            return FALSE;
        }
    }

    if (!probeSavedBars(&function, &snapshot, &resources)) {
        if (command != disabled) {
            restoreCommand(&function, command, &snapshot);
        }

        return FALSE;
    }

    struct PciDevice pending = *device;
    BOOL mapped = checkCatalogAssignments(catalog, device, &resources) &&
        prepareDeviceResources(tree_base, bridge, &pending, &resources);

    // Even an unavailable mapping must leave a successfully restored device in
    // its original decode state. It does not authorize reassignment or publication.
    if (!restoreCommand(&function, command, &snapshot) || !mapped || !sameProbeState(&function) ||
        !sameConfiguration(&original, &snapshot)) {
        return FALSE;
    }

    *device = pending;

    return TRUE;
}

BOOL prepareReadOnlyDevice(APTR tree_base, APTR bridge, struct PciCatalog* catalog, struct pci_dev* board)
{
    return prepareDevice(tree_base, bridge, catalog, board, FALSE);
}

BOOL prepareAssignedDevice(APTR tree_base, APTR bridge, struct PciCatalog* catalog, struct pci_dev* board)
{
    return prepareDevice(tree_base, bridge, catalog, board, TRUE);
}
