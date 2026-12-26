/* SPDX-License-Identifier: MPL-2.0 */
#include "catalog.h"
#include "tree_client.h"

// PCI Bus Binding to Open Firmware 2.1, pp. 9-10 and 19-20.
// Each entry contains three address cells followed by two size cells.
static ULONG cell(const UBYTE* data)
{
    return (ULONG)data[0] << 24 | (ULONG)data[1] << 16 | (ULONG)data[2] << 8 | data[3];
}

static uint64_t pair(const UBYTE* data)
{
    return (uint64_t)cell(data) << 32 | cell(data + 4);
}

static BOOL matchesCell(APTR DeviceTreeBase, APTR node, const char* name, ULONG expected)
{
    APTR property = DT_FindProperty(node, (CONST_STRPTR)name);
    if (!property || DT_GetPropLen(property) != 4) {
        return FALSE;
    }

    const UBYTE* value = DT_GetPropValue(property);
    return value && cell(value) == expected;
}

// Match by configuration offset. The order of assigned-addresses need
// not match reg. Reject duplicate entries even when the values agree.
static const UBYTE* findEntry(const UBYTE* data, ULONG count, unsigned offset)
{
    const UBYTE* found = NULL;

    for (ULONG i = 0; i < count; ++i, data += 20) {
        if (data[3] == offset) {
            if (found) {
                return NULL;
            }

            found = data;
        }
    }

    return found;
}

// Two consistent firmware properties can still give a BAR a size that
// covers another register block. Compare PCI addresses before translation.
// All memory BAR types and enabled ROMs share one address space.
static const struct PciBar* assignedBar(const struct PciResources* resources, unsigned index)
{
    if (index == resources->count) {
        return (resources->rom.config & 1) ? &resources->rom : NULL;
    }

    const struct PciBar* bar = &resources->bars[index];
    return bar->address ? bar : NULL;
}

static BOOL disjointAssignments(const struct PciResources* first, const struct PciResources* second)
{
    for (unsigned i = 0; i <= first->count; ++i) {
        const struct PciBar* a = assignedBar(first, i);
        if (!a) {
            continue;
        }

        BOOL io = i < first->count && (a->config & 1);
        for (unsigned j = first == second ? i + 1 : 0; j <= second->count; ++j) {
            const struct PciBar* b = assignedBar(second, j);
            if (!b || io != (j < second->count && (b->config & 1))) {
                continue;
            }

            // Equal assigned bases conflict even before either size is known.
            if (a->address == b->address ||
                (a->address < b->address ? b->address - a->address < a->size
                                          : a->address - b->address < b->size)) {
                return FALSE;
            }
        }
    }

    return TRUE;
}

static BOOL checkAssignmentRoute(const struct PciCatalog* catalog, const struct PciDevice* device,
    const struct PciResources* resources);

BOOL checkCatalogAssignments(const struct PciCatalog* catalog, const struct PciDevice* device,
    const struct PciResources* resources)
{
    if (!disjointAssignments(resources, resources)) {
        return FALSE;
    }

    for (const struct PciDevice* other = catalog->first; other; other = other->next) {
        if (other != device && other->config == device->config && other->resources.count &&
            !disjointAssignments(resources, &other->resources)) {
            return FALSE;
        }
    }

    return checkAssignmentRoute(catalog, device, resources);
}

static BOOL decodeAssignments(ULONG slot, const struct PciBarSnapshot* snapshot,
    const UBYTE* reg, const UBYTE* assigned, ULONG count, struct PciResources* resources)
{
    struct PciResources result = {.count = snapshot->count};
    unsigned matched = 0;

    for (unsigned i = 0; i <= snapshot->count; ++i) {
        BOOL rom = i == snapshot->count;
        unsigned offset = rom ? (snapshot->count == 6 ? 0x30 : 0x38) : 0x10 + 4 * i;
        ULONG low = rom ? snapshot->rom : snapshot->bars[i];
        const UBYTE* request = findEntry(reg, count, offset);
        const UBYTE* placement = findEntry(assigned, count, offset);

        if (!low && !request && !placement) {
            continue;
        }

        // A disabled, unassigned expansion ROM can retain a nonzero
        // register after firmware sizing. It decodes no memory. Neither
        // the register nor a firmware copy of the image gives its size.
        if (rom && !request && !placement && !(low & 0x7ff)) {
            result.disabled_rom = low;
            continue;
        }

        if (!request || !placement || pair(request + 4) || pair(request + 12) != pair(placement + 12)) {
            return FALSE;
        }

        uint64_t address = pair(placement + 4);
        uint64_t size = pair(placement + 12);
        if (!address || !size || (size & (size - 1)) || (address & (size - 1))) {
            return FALSE;
        }

        BOOL io = !rom && (low & 1);
        BOOL wide = !rom && (low & 7) == 4;
        ULONG flags = io ? 0x01000000 : wide ? 0x03000000 : 0x02000000;
        ULONG number = (slot << 8) | offset;
        uint64_t mask = ~(size - 1);
        struct PciBar* bar = rom ? &result.rom : &result.bars[i];

        ULONG requirement = flags | number;

        if (rom) {
            if (!decodeRomBar(low, mask, bar)) {
                return FALSE;
            }
        } else {
            if (io) {
                // A relocatable I/O request can require a 16-bit decoder.
                // In an absolute address this bit instead denotes aliasing.
                if (cell(request) & 0x20000000) {
                    mask &= UINT16_MAX;
                    requirement |= 0x20000000;
                }
            } else {
                if (low & 8) {
                    flags |= 0x40000000;
                }

                if ((low & 6) == 2) {
                    flags |= 0x20000000;
                    mask &= 0xfffff;
                }

                requirement = flags | number;
            }

            mask |= low & (io ? 3 : 15);
            ULONG high = 0;

            if (wide) {
                if (i + 1 >= snapshot->count) {
                    return FALSE;
                }

                ++i;
                high = snapshot->bars[i];
            }

            if (!decodeBar(low, high, mask, mask >> 32, bar)) {
                return FALSE;
            }
        }

        if (cell(request) != requirement || cell(placement) != (0x80000000 | flags | number) ||
            bar->address != address || bar->size != size) {
            return FALSE;
        }

        ++matched;
    }

    if (matched != count || !disjointAssignments(&result, &result)) {
        return FALSE;
    }

    *resources = result;
    return TRUE;
}

static const UBYTE* configurationEntry(APTR DeviceTreeBase, APTR node, APTR addresses)
{
    APTR property = DT_FindProperty(node, (CONST_STRPTR)"reg");
    const UBYTE* reg = property ? DT_GetPropValue(property) : NULL;
    ULONG length = property ? DT_GetPropLen(property) : 0;

    if (!reg || length < 20 || length % 20 || (cell(reg) & 0xff0000ff) ||
        pair(reg + 4) || pair(reg + 12)) {
        return NULL;
    }

    // A bridge can describe a secondary bus without assignments of its own.
    if (!addresses) {
        return reg;
    }

    ULONG bytes = DT_GetPropLen(addresses);
    const UBYTE* assigned = DT_GetPropValue(addresses);

    if (bytes != length - 20 || bytes > 7 * 20 || (bytes && !assigned)) {
        return NULL;
    }

    // Both properties must name the same function before selecting a node.
    for (ULONG offset = 0; offset < bytes; offset += 20) {
        if ((cell(assigned + offset) & 0x00ffff00) != cell(reg)) {
            return NULL;
        }
    }

    return reg;
}

static BOOL matchesFunction(APTR DeviceTreeBase, APTR node, const struct PciFunction* function)
{
    return !DT_FindProperty(node, (CONST_STRPTR)"alternate-reg") &&
        matchesCell(DeviceTreeBase, node, "vendor-id", function->vendor_id) &&
        matchesCell(DeviceTreeBase, node, "device-id", function->device_id) &&
        matchesCell(DeviceTreeBase, node, "class-code", function->class_code);
}

static BOOL decodeNode(APTR DeviceTreeBase, const UBYTE* reg, APTR addresses,
    const struct PciBarSnapshot* snapshot, struct PciResources* resources)
{
    ULONG count = DT_GetPropLen(addresses) / 20;

    if (count > snapshot->count + 1U) {
        return FALSE;
    }

    return decodeAssignments(cell(reg) >> 8, snapshot, reg + 20, DT_GetPropValue(addresses), count, resources);
}

BOOL readAssignedBars(APTR DeviceTreeBase, APTR bridge, const struct PciFunction* function,
    const struct PciBarSnapshot* snapshot, struct PciResources* resources, BOOL* supplied)
{
    APTR node = NULL;
    BOOL found = FALSE;

    while ((node = DT_GetChild(bridge, node))) {
        APTR addresses = DT_FindProperty(node, (CONST_STRPTR)"assigned-addresses");
        if (!addresses) {
            continue;
        }

        const UBYTE* reg = configurationEntry(DeviceTreeBase, node, addresses);

        if (!reg) {
            return FALSE;
        }

        if ((cell(reg) >> 8) != function->device) {
            continue;
        }

        if (found || !matchesFunction(DeviceTreeBase, node, function) ||
            !decodeNode(DeviceTreeBase, reg, addresses, snapshot, resources)) {
            return FALSE;
        }

        found = TRUE;
    }

    *supplied = found;
    return TRUE;
}

static BOOL decodeBridgeIo(ULONG io, ULONG high, struct PciBridgeWindow* window)
{
    if ((io & 15) != ((io >> 8) & 15) || (io & 15) > 1) {
        return FALSE;
    }

    if (!(io & 1)) {
        high = 0;
    }

    window->first = ((high & 0xffff) << 16) | ((io & 0xf0) << 8);
    window->last = (high & 0xffff0000) | (io & 0xf000) | 0xfff;

    return TRUE;
}

static BOOL readBridgeIo(const struct PciConfig* config, ULONG slot, struct PciBridgeWindow* window)
{
    ULONG io, high = 0;

    return readConfig(config, slot, 0x1c, 2, &io) &&
        (!(io & 1) || readConfig(config, slot, 0x30, 4, &high)) && decodeBridgeIo(io, high, window);
}

// PCI binding section 3.1. Check the bridge's forwarding registers once
// on descent, before accepting any assignments on the secondary bus.
static BOOL checkBridgeRanges(APTR DeviceTreeBase, APTR node, const struct PciConfig* config, ULONG slot)
{
    APTR ranges = DT_FindProperty(node, (CONST_STRPTR)"ranges");
    if (!ranges) {
        return TRUE;
    }

    const UBYTE* data = DT_GetPropValue(ranges);
    ULONG length = DT_GetPropLen(ranges);
    ULONG command;

    if (!data || !length || length % 32 || !readConfig(config, slot, 4, 2, &command) || command == 0xffff) {
        return FALSE;
    }

    struct PciBridgeWindow memory[2], io;
    BOOL have_memory = FALSE, have_io = FALSE;

    for (ULONG offset = 0; offset < length; offset += 32) {
        const UBYTE* range = data + offset;
        ULONG child = cell(range), parent = cell(range + 12);
        ULONG space = child & 0x03000000;
        BOOL prefetch = (child & 0x40000000) != 0;
        uint64_t base = pair(range + 4), size = pair(range + 24);
        const struct PciBridgeWindow* window;

        if (!space || ((child | parent) & ~0xc3000000UL) || ((child ^ parent) & 0x43000000) ||
            pair(range + 16) != base || !size || size - 1 > UINT64_MAX - base ||
            (space != 0x03000000 && base + (size - 1) > UINT32_MAX)) {
            return FALSE;
        }

        if (space == 0x01000000) {
            if (prefetch || !(command & 1) || have_io || !readBridgeIo(config, slot, &io)) {
                return FALSE;
            }

            have_io = TRUE;
            window = &io;
        } else {
            if (!(command & 2) || (!have_memory && !readBridgeMemory(config, slot, memory))) {
                return FALSE;
            }

            have_memory = TRUE;
            window = &memory[prefetch ? 1 : 0];
        }

        if (base != window->first || base + (size - 1) != window->last) {
            return FALSE;
        }
    }

    return TRUE;
}

// PCI binding section 12. A PCI-to-PCI bridge forwards the address
// unchanged. Only the host translates it to a CPU address.
static BOOL forwardsAssignments(APTR DeviceTreeBase, APTR bus, APTR host, APTR addresses)
{
    ULONG bytes = DT_GetPropLen(addresses);
    const UBYTE* assigned = DT_GetPropValue(addresses);

    while (bus != host && bytes) {
        APTR ranges = DT_FindProperty(bus, (CONST_STRPTR)"ranges");
        const UBYTE* data = ranges ? DT_GetPropValue(ranges) : NULL;
        ULONG length = ranges ? DT_GetPropLen(ranges) : 0;

        if (!data || !length || length % 32) {
            return FALSE;
        }

        unsigned matched = 0;
        for (ULONG offset = 0; offset < length; offset += 32) {
            const UBYTE* range = data + offset;
            ULONG child = cell(range);
            ULONG space = child & 0x03000000;
            uint64_t base = pair(range + 4), size = pair(range + 24);

            for (ULONG i = 0; i < bytes / 20; ++i) {
                const UBYTE* entry = assigned + i * 20;
                uint64_t address = pair(entry + 4);
                uint64_t last = address + (pair(entry + 12) - 1);

                if ((cell(entry) & 0x03000000) != space || last < base || address > base + (size - 1)) {
                    continue;
                }

                if ((matched & (1U << i)) || address < base || last > base + (size - 1) ||
                    ((child & 0x40000000) && !(cell(entry) & 0x40000000))) {
                    return FALSE;
                }

                matched |= 1U << i;
            }
        }

        if (matched != (1U << (bytes / 20)) - 1 || !(bus = DT_GetParent(bus))) {
            return FALSE;
        }
    }

    return TRUE;
}

// PCI-to-PCI Bridge Architecture, Bridge Control. ISA filtering applies
// only inside the ordinary window. VGA forwarding is independent of it.
static BOOL routedIo(const struct PciBar* bar, const struct PciBridgeWindow* window,
    UBYTE control, BOOL downstream)
{
    if (bar->address > UINT32_MAX || (bar->size && bar->size - 1 > UINT32_MAX - bar->address)) {
        return FALSE;
    }

    ULONG first = bar->address;
    ULONG last = bar->size ? first + (bar->size - 1) : first;

    // Both base and limit reading zero can mean an unimplemented I/O
    // window. Do not rely on that range to reach a downstream device.
    BOOL ordinary = window->first <= window->last &&
        !(downstream && !window->first && window->last == 0xfff);

    // Ordinary windows have 4 KiB granularity. Within each 1 KiB block
    // below 64 KiB the special ranges are either disjoint or redundant.
    while (first < 0x10000 && (control & 12)) {
        ULONG end = first | 0x3ff;
        ULONG low = first & 0x3ff;
        ULONG high = last < end ? last & 0x3ff : 0x3ff;
        BOOL normal = ordinary && first >= window->first && first <= window->last;
        BOOL vga = (control & 8) && (!(control & 16) || first < 0x400);
        ULONG limit = control & 4 ? 0xff : 0x3ff;

        if (downstream) {
            if (!(normal && high <= limit) &&
                !(vga && ((low >= 0x3b0 && high <= 0x3bb) || (low >= 0x3c0 && high <= 0x3df)))) {
                return FALSE;
            }
        } else if ((normal && low <= limit) ||
            (vga && ((low <= 0x3bb && high >= 0x3b0) || (low <= 0x3df && high >= 0x3c0)))) {
            return FALSE;
        }

        if (last <= end) {
            return TRUE;
        }
        first = end + 1;
    }

    if (downstream) {
        return ordinary && first >= window->first && last <= window->last;
    }

    return !ordinary || last < window->first || first > window->last;
}

static BOOL routedBar(const struct PciBar* bar, const struct PciBridgeWindow* windows,
    unsigned count, BOOL downstream)
{
    uint64_t last = bar->address;
    BOOL matched = FALSE;

    // Unknown lengths stay zero in the pending catalog. Only the base
    // can be checked until sizing supplies the last byte.
    if (bar->size) {
        if (bar->size - 1 > UINT64_MAX - last) {
            return FALSE;
        }

        last += bar->size - 1;
    }

    for (unsigned i = 0; i < count; ++i) {
        const struct PciBridgeWindow* window = &windows[i];

        if (window->first > window->last || last < window->first || bar->address > window->last) {
            continue;
        }

        // Only memory has a second window, reserved for prefetchable BARs.
        if (matched || bar->address < window->first || last > window->last ||
            (i == 1 && !(bar->config & 8))) {
            return FALSE;
        }

        matched = TRUE;
    }

    return matched == downstream;
}

static BOOL routedResources(const struct PciResources* resources, const struct PciBridgeWindow* memory,
    const struct PciBridgeWindow* io, ULONG command, UBYTE control, BOOL downstream)
{
    for (unsigned i = 0; i <= resources->count; ++i) {
        const struct PciBar* bar = assignedBar(resources, i);
        if (!bar) {
            continue;
        }

        if (i < resources->count && (bar->config & 1)) {
            if (command & 1) {
                if (!routedIo(bar, io, control, downstream)) {
                    return FALSE;
                }
            } else if (downstream) {
                return FALSE;
            }
        } else if (!routedBar(bar, memory, command & 2 ? 2 : 0, downstream)) {
            return FALSE;
        }
    }

    return TRUE;
}

static BOOL decodeSavedWindows(const struct PciDevice* bridge, struct PciBridgeWindow memory[2],
    struct PciBridgeWindow* io)
{
    const ULONG* saved = bridge->info.forwarding.registers;
    ULONG command = bridge->info.command;

    return (!(command & 1) || decodeBridgeIo(saved[1], saved[6], io)) &&
        (!(command & 2) || decodeBridgeMemory(saved[2], saved[3], saved[4], saved[5], memory));
}

// Check the temporary capability bounds and each newly measured range
// against the same bridge snapshots as the pending bases. Only the bridge
// leading to this device may claim the range on each upstream bus.
static BOOL checkAssignmentRoute(const struct PciCatalog* catalog, const struct PciDevice* device,
    const struct PciResources* resources)
{
    unsigned bus = device->info.function.device >> 8;
    const struct PciDevice* path = NULL;

    for (;;) {
        const struct PciDevice* parent = NULL;

        for (const struct PciDevice* bridge = catalog->first; bridge; bridge = bridge->next) {
            if (bridge->config != device->config || (bridge->info.function.header_type & 0x7f) != 1) {
                continue;
            }

            unsigned primary = bridge->info.function.device >> 8;
            unsigned secondary = (bridge->info.forwarding.registers[0] >> 8) & 255;

            if (primary == bus) {
                struct PciBridgeWindow memory[2], io;

                if (!decodeSavedWindows(bridge, memory, &io) ||
                    !routedResources(resources, memory, &io, bridge->info.command,
                        bridge->info.forwarding.io_control, bridge == path)) {
                    return FALSE;
                }
            }

            if (secondary && secondary == bus) {
                if (parent || primary >= bus) {
                    return FALSE;
                }

                parent = bridge;
            }
        }

        // The full host walk checks for missing parents and invalid bus
        // intervals before the capability pass and again after sizing.
        if (!parent) {
            return TRUE;
        }

        path = parent;
        bus = parent->info.function.device >> 8;
    }
}

// A bridge can decode a window that firmware omitted from ranges. On
// its primary bus only assignments routed through this bridge may match,
// including when the same memory is reachable by two window types.
static BOOL checkBridgeWindows(const struct PciCatalog* catalog, const struct PciConfig* config,
    const UWORD* parents, BOOL use_snapshot)
{
    for (const struct PciDevice* bridge = catalog->first; bridge; bridge = bridge->next) {
        if (bridge->config != config || (bridge->info.function.header_type & 0x7f) != 1) {
            continue;
        }

        ULONG slot = bridge->info.function.device;
        ULONG command;
        struct PciBridgeWindow memory[2], io;

        if (use_snapshot) {
            command = bridge->info.command;
            if (!decodeSavedWindows(bridge, memory, &io)) {
                return FALSE;
            }
        } else if (!readConfig(config, slot, 4, 2, &command) || command == 0xffff ||
            ((command & 1) && !readBridgeIo(config, slot, &io)) ||
            ((command & 2) && !readBridgeMemory(config, slot, memory))) {
            return FALSE;
        }

        for (const struct PciDevice* device = catalog->first; device; device = device->next) {
            if (device->config != config || (!use_snapshot && !device->resources_prepared)) {
                continue;
            }

            // Follow the validated parent chain up to this bus. A bridge's
            // own BARs reside on its primary side.
            ULONG target = device->info.function.device;
            while ((target >> 8) > (slot >> 8)) {
                if (!parents || parents[target >> 8] == 65535) {
                    return FALSE;
                }

                target = parents[target >> 8];
            }

            if ((target >> 8) != (slot >> 8)) {
                continue;
            }

            BOOL downstream = target == slot && device != bridge;
            if (!routedResources(&device->resources, memory, &io, command,
                    bridge->info.forwarding.io_control, downstream)) {
                return FALSE;
            }
        }
    }

    return TRUE;
}

BOOL checkPciBarRoutes(const struct PciCatalog* catalog, const struct PciConfig* config)
{
    UWORD parents[256];
    UBYTE ends[256];

    if (!readPciParents(catalog, config, parents, ends)) {
        return FALSE;
    }

    // An orphaned bus has no parent window to test in the bridge walk.
    for (const struct PciDevice* device = catalog->first; device; device = device->next) {
        unsigned bus = device->info.function.device >> 8;

        if (device->config == config && bus != config->first_bus && parents[bus] == 65535) {
            return FALSE;
        }
    }

    return checkBridgeWindows(catalog, config, parents, TRUE);
}

// Walk the supplied nodes first. A uniformly stale BDF in reg and
// assigned-addresses would otherwise be invisible to a per-device lookup.
BOOL prepareFirmwareBars(APTR DeviceTreeBase, APTR bridge, const struct PciConfig* config,
    const struct PciCatalog* catalog)
{
    UWORD parents[256];
    UBYTE ends[256];
    BOOL have_parents = FALSE, have_assignments = FALSE;
    unsigned current = config->first_bus;
    APTR bus = bridge, node = NULL;

    // Use the tree's parent links instead of one stack frame per bridge.
    for (;;) {
        node = DT_GetChild(bus, node);
        if (!node) {
            if (bus == bridge) {
                return !have_assignments || checkBridgeWindows(catalog, config, have_parents ? parents : NULL, FALSE);
            }

            current = parents[current] >> 8;
            node = bus;
            bus = DT_GetParent(node);
            if (!bus) {
                return FALSE;
            }
            continue;
        }

        APTR buses = DT_FindProperty(node, (CONST_STRPTR)"bus-range");
        APTR addresses = DT_FindProperty(node, (CONST_STRPTR)"assigned-addresses");
        if (!addresses && !buses && !DT_GetChild(node, NULL)) {
            continue;
        }

        const UBYTE* reg = configurationEntry(DeviceTreeBase, node, addresses);
        if (!reg || (cell(reg) >> 16) != current) {
            return FALSE;
        }

        struct PciMatch match = {.fields = PCI_MATCH_SLOT, .slot = cell(reg) >> 8};
        struct PciDevice* device = findCatalogDevice(catalog, NULL, &match);

        if (!device || device->config != config || device->resources_prepared ||
            !matchesFunction(DeviceTreeBase, node, &device->info.function)) {
            return FALSE;
        }

        const struct PciFunction* function = &device->info.function;
        if (addresses) {
            struct PciBarSnapshot snapshot;
            struct PciResources resources;

            if (!snapshotBars(config, function->device, function->header_type, &snapshot) ||
                !decodeNode(DeviceTreeBase, reg, addresses, &snapshot, &resources) ||
                !forwardsAssignments(DeviceTreeBase, bus, bridge, addresses)) {
                return FALSE;
            }

            if (!checkCatalogAssignments(catalog, device, &resources) ||
                !prepareUnprobedResources(DeviceTreeBase, bridge, device, &snapshot, &resources)) {
                return FALSE;
            }

            have_assignments = TRUE;
        }

        if (!buses && ((function->header_type & 0x7f) != 1 || !DT_GetChild(node, NULL))) {
            continue;
        }

        if ((function->header_type & 0x7f) != 1 || (function->class_code >> 8) != 0x0604 ||
            !buses || DT_GetPropLen(buses) != 8 || !matchesCell(DeviceTreeBase, node, "#address-cells", 3) ||
            !matchesCell(DeviceTreeBase, node, "#size-cells", 2)) {
            return FALSE;
        }

        if (!have_parents) {
            if (!readPciParents(catalog, config, parents, ends)) {
                return FALSE;
            }
            have_parents = TRUE;
        }

        const UBYTE* numbers = DT_GetPropValue(buses);
        ULONG secondary = numbers ? cell(numbers) : 0;

        if (secondary <= current || secondary > config->last_bus || parents[secondary] != function->device ||
            !ends[secondary] || ends[secondary] != cell(numbers + 4) ||
            !checkBridgeRanges(DeviceTreeBase, node, config, function->device)) {
            return FALSE;
        }

        // A secondary bus has one parent and can be described only once.
        ends[secondary] = 0;
        current = secondary;
        bus = node;
        node = NULL;
    }
}
