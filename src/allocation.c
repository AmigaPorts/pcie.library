/* SPDX-License-Identifier: MPL-2.0 */
#include "allocation.h"

#include "capability.h"
#include "pci_memory.h"

struct Assignment {
    struct Assignment* next;
    struct PciDevice* device;
    unsigned index;
    uint64_t address;
    ULONG logical;
    uint64_t current;
};

struct BridgeDecode {
    struct BridgeDecode* next;
    ULONG slot;
    struct PciBridgeWindow memory[2];
    BOOL enabled;
};

struct Placement {
    struct PciAllocation pool;
    struct BridgeDecode* bridges;
    const struct PciCatalog* catalog;
    struct Assignment* assignments;
    const struct PciDevice* device;
    const struct PciBar* bar;
    APTR tree, bridge;
    UWORD parents[256];
    uint64_t address;
    ULONG logical;
};

static BOOL bridgeWindows(struct Placement* search, const struct PciDevice* device)
{
    struct ExecBase* SysBase = search->pool.exec;
    ULONG slot = device->info.function.device;
    const ULONG* forwarding = device->info.forwarding.registers;
    struct PciBridgeWindow memory[2];

    // Plan from the same configuration that must still match at publication.
    if (!decodeBridgeMemory(forwarding[2], forwarding[3], forwarding[4], forwarding[5], memory)) {
        return FALSE;
    }

    struct BridgeDecode* bridge = allocatePciData(SysBase, sizeof(*bridge), FALSE);

    if (!bridge) {
        return FALSE;
    }

    bridge->slot = slot;
    bridge->enabled = (device->info.command & 2) != 0;
    bridge->memory[0] = memory[0];
    bridge->memory[1] = memory[1];
    bridge->next = search->bridges;
    search->bridges = bridge;

    return TRUE;
}

static BOOL readDecode(struct Placement* search, const struct PciHost* host)
{
    UBYTE ends[256];

    if (!readPciParents(search->catalog, &host->config, search->parents, ends)) {
        return FALSE;
    }

    for (const struct PciDevice* d = search->catalog->first; d; d = d->next) {
        if (d->config != &host->config) {
            continue;
        }

        // EA and SR-IOV can own apertures outside the conventional BAR array.
        // Leave these hosts at their firmware assignments until those additional
        // resources can be accounted for as well.
        ULONG slot = d->info.function.device, offset;

        if (!readCapability(d->config, slot, 0x14, &offset) || offset ||
            !readCapability(d->config, slot, 0x10, &offset)) {
            return FALSE;
        }

        // A conventional PCI function can mirror its 256-byte header at 0x100.
        // SR-IOV is a PCI Express capability.
        if (offset && (!readExtCapability(d->config, slot, 0x10, &offset) || offset)) {
            return FALSE;
        }

        if ((d->info.function.header_type & 0x7f) == 1 && !bridgeWindows(search, d)) {
            return FALSE;
        }
    }

    return readAllocationRanges(&search->pool, search->tree, host->key);
}

static BOOL ancestor(const struct Placement* search, ULONG bridge)
{
    unsigned bus = search->device->info.function.device >> 8;

    while (bus != search->device->config->first_bus) {
        ULONG parent = search->parents[bus];

        if (parent == bridge) {
            return TRUE;
        }

        if (parent == 65535) {
            break;
        }

        bus = parent >> 8;
    }

    return FALSE;
}

// On collision advance to the first address beyond the whole reservation.
// UINT64_MAX marks a window with no remaining candidate.
static void exclude(uint64_t first, uint64_t last, uint64_t start, uint64_t end, uint64_t* next)
{
    if (start <= end && first <= end && last >= start && end >= *next) {
        *next = end == UINT64_MAX ? UINT64_MAX : end + 1;
    }
}

static uint64_t nextAddress(const struct Placement* search, uint64_t first, uint64_t last, uint64_t delta)
{
    uint64_t next = first;

    for (const struct PciExtent* e = search->pool.reserved; e; e = e->next) {
        // Child resources may be described in PCI space, motherboard
        // reservations in CPU space. Exclude both when the host translates.
        exclude(first, last, e->first, e->last, &next);

        uint64_t begin = e->first + e->offset, end = e->last + e->offset;

        if (end >= delta) {
            exclude(first, last, begin > delta ? begin - delta : 0, end - delta, &next);
        }
    }

    for (const struct PciDevice* d = search->catalog->first; d; d = d->next) {
        if (d->config != search->device->config) {
            continue;
        }

        // Without a ROM size we cannot place another BAR at or above
        // its saved base within the ROM's 32-bit address space.
        if (d->resources.disabled_rom) {
            exclude(first, last, d->resources.disabled_rom, UINT32_MAX, &next);
        }

        for (unsigned i = 0; i <= d->resources.count; ++i) {
            const struct PciBar* bar = i == d->resources.count ? &d->resources.rom : &d->resources.bars[i];

            if (bar->size && bar->address && (i == d->resources.count || !(bar->config & 1))) {
                exclude(first, last, bar->address, bar->address + bar->size - 1, &next);
            }
        }
    }

    for (const struct Assignment* a = search->assignments; a; a = a->next) {
        if (a->device->config == search->device->config) {
            exclude(first, last, a->address, a->address + a->device->resources.bars[a->index].size - 1, &next);
        }
    }

    for (const struct BridgeDecode* b = search->bridges; b; b = b->next) {
        if (!ancestor(search, b->slot)) {
            for (unsigned i = 0; i < 2; ++i) {
                exclude(first, last, b->memory[i].first, b->memory[i].last, &next);
            }

            continue;
        }

        // Discovery requires a single route for the entire BAR. Skip the
        // intersection, keeping the unique part of either window available.
        const struct PciBridgeWindow* mem = &b->memory[0];
        const struct PciBridgeWindow* pref = &b->memory[1];
        uint64_t start = mem->first > pref->first ? mem->first : pref->first;
        uint64_t end = mem->last < pref->last ? mem->last : pref->last;

        exclude(first, last, start, end, &next);

        // Only an already enabled, forwarding bridge can supply a child BAR.
        // Non-prefetchable registers cannot live behind a prefetchable window.
        uint64_t following = UINT64_MAX;

        for (unsigned i = 0; b->enabled && i < (search->bar->config & 8 ? 2U : 1U); ++i) {
            const struct PciBridgeWindow* window = &b->memory[i];
            if (window->first > window->last) {
                continue;
            }

            if (window->first <= first && last <= window->last) {
                following = first;
                break;
            }

            if (window->first > first && window->first < following) {
                following = window->first;
            }
        }

        if (following > next) {
            next = following;
        }
    }

    return next;
}

static BOOL placeInWindow(APTR context, ULONG flags, uint64_t bus, uint64_t guest, uint64_t length)
{
    struct Placement* search = context;
    const struct PciBar* bar = search->bar;
    enum PciAddressSpace type = (bar->config & 6) == 4 ? PCI_MEMORY64 : PCI_MEMORY32;
    (void)guest;

    if (search->logical || ((flags >> 24) & 3) != (ULONG)type ||
        ((flags & 0x40000000) && !(bar->config & 8))) {
        return TRUE;
    }

    uint64_t end = bus + length - 1;

    if ((bar->config & 6) == 2 && end > 0xfffff) {
        end = 0xfffff;
    }

    for (const struct PciExtent* e = search->pool.producers; e; e = e->next) {
        uint64_t first = bus > e->first ? bus : e->first;
        uint64_t last = end < e->last ? end : e->last;

        if (!first) {
            first = bar->size;
        }

        while (first <= last && bar->size - 1 <= last - first) {
            first = (first + bar->size - 1) & ~(bar->size - 1);

            if (bar->size - 1 > last - first) {
                break;
            }

            uint64_t next = nextAddress(search, first, first + bar->size - 1, e->offset);

            if (next == first) {
                ULONG logical;

                if (lookupPciAddress(search->tree, search->bridge, type, first, bar->size, &logical) !=
                    PCI_ADDRESS_MAPPED || !logical) {
                    return FALSE;
                }

                search->address = first;
                search->logical = logical;

                return TRUE;
            }

            if (next == UINT64_MAX) {
                break;
            }

            first = next;
        }
    }

    return TRUE;
}

static BOOL eligible(const struct PciDevice* device)
{
    return device->resources_prepared && canAssignPciBars(device);
}

static BOOL planHost(struct Placement* search, const struct PciHost* host)
{
    uint64_t sizes = 0;
    struct ExecBase* SysBase = search->pool.exec;

    for (struct PciDevice* d = search->catalog->first; d; d = d->next) {
        if (d->config == &host->config && eligible(d)) {
            for (unsigned i = 0; i < d->resources.count; ++i) {
                if (needsPciAddress(d, i)) {
                    sizes |= d->resources.bars[i].size;
                }
            }
        }
    }

    // Incomplete decode information leaves the firmware assignments in place.
    if (!sizes || !readDecode(search, host)) {
        return TRUE;
    }

    // Every BAR size is a power of two and also its alignment. Place the
    // largest first so a small BAR cannot split the only aligned space.
    for (uint64_t size = UINT64_C(1) << 63; sizes; size >>= 1) {
        if (!(sizes & size)) {
            continue;
        }

        sizes &= ~size;

        for (struct PciDevice* d = search->catalog->first; d; d = d->next) {
            if (d->config != &host->config || !eligible(d)) {
                continue;
            }

            unsigned bus = d->info.function.device >> 8;

            if (bus != d->config->first_bus && search->parents[bus] == 65535) {
                continue;
            }

            for (unsigned i = 0; i < d->resources.count; ++i) {
                if (d->resources.bars[i].size != size || !needsPciAddress(d, i)) {
                    continue;
                }

                search->device = d;
                search->bar = &d->resources.bars[i];
                search->logical = 0;

                if (!visitPciWindows(search->tree, host->key, placeInWindow, search)) {
                    return FALSE;
                }

                if (search->logical) {
                    struct Assignment* a = allocatePciData(SysBase, sizeof(*a), FALSE);

                    if (!a) {
                        return FALSE;
                    }

                    *a = (struct Assignment){search->assignments, d, i, search->address, search->logical,
                        d->resources.bars[i].config};
                    search->assignments = a;
                }
            }
        }
    }

    return TRUE;
}

static BOOL sameFunction(const struct PciDevice* d)
{
    ULONG slot = d->info.function.device;

    if (d->resources.resizable) {
        UBYTE shifts[6];
        if (!readBarSizes(d->config, slot, shifts)) {
            return FALSE;
        }

        for (unsigned i = 0; i < 6; ++i) {
            if (d->resources.resizable & (1U << i)) {
                if (!shifts[i] || d->resources.bars[i].size != (UINT64_C(1) << shifts[i])) {
                    return FALSE;
                }
            } else if (shifts[i]) {
                return FALSE;
            }
        }
    }

    return checkCatalogFunction(d) && sameSataLayout(d->config, slot, d->resources.sata_layout);
}

static BOOL matchesAddress(const struct PciDevice* d, unsigned index, uint64_t value)
{
    ULONG slot = d->info.function.device, offset = 0x10 + 4 * index;
    BOOL wide = (value & 7) == 4;
    ULONG low, high;

    return readConfig(d->config, slot, offset, 4, &low) && low == (ULONG)value &&
        (!wide || (readConfig(d->config, slot, offset + 4, 4, &high) && high == (ULONG)(value >> 32)));
}

static BOOL sameBridge(const struct PciDevice* bridge)
{
    return checkBridgeForwarding(bridge->config, bridge->info.function.device, &bridge->info.forwarding);
}

// A sibling bridge can also start forwarding the proposed address. During
// rollback only the configuration route must still lead to the same device.
static BOOL checkBridges(const struct PciCatalog* catalog, const struct PciDevice* target, BOOL restoring)
{
    if (restoring && (target->info.function.device >> 8) == target->config->first_bus) {
        return TRUE;
    }

    for (const struct PciDevice* d = catalog->first; d; d = d->next) {
        if (d->config != target->config || (d->info.function.header_type & 0x7f) != 1) {
            continue;
        }

        if (restoring) {
            ULONG numbers;

            if (!readConfig(d->config, d->info.function.device, 0x18, 4, &numbers) ||
                numbers != d->info.forwarding.registers[0]) {
                return FALSE;
            }
        } else if (!sameBridge(d)) {
            return FALSE;
        }

        if (!sameFunction(d)) {
            return FALSE;
        }
    }

    return TRUE;
}

static BOOL sameReservedBars(const struct PciDevice* d, const struct Assignment* assignments)
{
    const struct PciResources* resources = &d->resources;
    ULONG offset = resources->count == 2 ? 0x38 : 0x30;
    ULONG rom = resources->disabled_rom ? resources->disabled_rom : (ULONG)resources->rom.config;
    ULONG observed;

    for (unsigned i = 0; i < resources->count; ++i) {
        uint64_t value = resources->bars[i].config;

        for (const struct Assignment* a = assignments; a; a = a->next) {
            if (a->device == d && a->index == i) {
                value = a->current;
                break;
            }
        }

        if (!matchesAddress(d, i, value)) {
            return FALSE;
        }

        if ((value & 7) == 4) {
            ++i;
        }
    }

    return (resources->count != 2 || sameBridge(d)) &&
        readConfig(d->config, d->info.function.device, offset, 4, &observed) && observed == rom;
}

// An enabled controller can move onto a proposed address while another
// board is being sized. Check the reservations as well as the targets.
static BOOL sameReservations(const struct PciCatalog* catalog, const struct Assignment* assignments)
{
    for (const struct PciDevice* d = catalog->first; d; d = d->next) {
        if (!sameReservedBars(d, assignments) || !sameFunction(d)) {
            return FALSE;
        }

        // Verify the live assignments again after reading SATAGC. A
        // placement can still be pending publication in the catalog.
        if (d->resources.sata_layout && (!sameReservedBars(d, assignments) || !checkCatalogFunction(d))) {
            return FALSE;
        }
    }

    return TRUE;
}

BOOL checkPciReservations(const struct PciCatalog* catalog)
{
    return sameReservations(catalog, NULL);
}

enum AddressResult {
    ADDRESS_FAILED,
    ADDRESS_REJECTED,
    ADDRESS_WRITTEN
};

// The target was just read. If the function check also reads SATAGC,
// confirm the exact intermediate address and command before proceeding.
static BOOL samePlacement(const struct Assignment* a)
{
    const struct PciDevice* d = a->device;

    return sameFunction(d) && (!d->resources.sata_layout ||
        (matchesAddress(d, a->index, a->current) && checkCatalogFunction(d)));
}

static enum AddressResult writeAddress(const struct PciCatalog* catalog, struct Assignment* a, uint64_t value)
{
    const struct PciDevice* d = a->device;
    ULONG offset = 0x10 + 4 * a->index;
    unsigned halves = (value & 7) == 4 ? 2 : 1;
    BOOL restoring = value == d->resources.bars[a->index].config;

    // Keep the exact intermediate value so rollback can check the same
    // ownership conditions, including a failure between the two halves.
    while (halves) {
        unsigned index = --halves;
        ULONG word = index ? value >> 32 : (ULONG)value;
        uint64_t previous = a->current;
        uint64_t next = index ? ((uint64_t)word << 32) | (ULONG)previous : value;

        if (next == previous) {
            continue;
        }

        if (!checkBridges(catalog, d, restoring) ||
            !matchesAddress(d, a->index, a->current) || !samePlacement(a)) {
            return ADDRESS_FAILED;
        }

        if (!writeConfig(d->config, d->info.function.device, offset + 4 * index, 4, word)) {
            return ADDRESS_REJECTED;
        }

        a->current = next;

        if (!matchesAddress(d, a->index, a->current)) {
            // A device may ignore an unsupported assignment.
            if (matchesAddress(d, a->index, previous)) {
                a->current = previous;
                return ADDRESS_REJECTED;
            }

            return ADDRESS_FAILED;
        }

        if (!samePlacement(a)) {
            return ADDRESS_FAILED;
        }
    }

    return ADDRESS_WRITTEN;
}

static BOOL applyAssignments(const struct PciCatalog* catalog, struct Assignment* assignments)
{
    if (!checkPciReservations(catalog)) {
        return FALSE;
    }

    for (struct Assignment* a = assignments; a; a = a->next) {
        const struct PciBar* bar = &a->device->resources.bars[a->index];

        enum AddressResult result = writeAddress(catalog, a, a->address | (bar->config & 15));

        // A device can reject a placement and stay unmapped. A changed
        // configuration invalidates the plan for the whole catalog.
        if (result == ADDRESS_FAILED ||
            (result == ADDRESS_REJECTED && writeAddress(catalog, a, bar->config) != ADDRESS_WRITTEN)) {
            return FALSE;
        }
    }

    if (assignments && !sameReservations(catalog, assignments)) {
        return FALSE;
    }

    for (const struct Assignment* a = assignments; a; a = a->next) {
        struct PciBar* bar = &a->device->resources.bars[a->index];

        if (a->current != bar->config) {
            bar->address = a->address;
            bar->config = a->current;
            a->device->board.base_address[a->index] = a->logical;
            a->device->board.base_size[a->index] = (ULONG)bar->mask;
            a->device->mappings.bars[a->index] = a->logical;
        }
    }

    return TRUE;
}

BOOL assignUnmappedBars(struct ExecBase* SysBase, APTR tree_base, const struct PciHosts* hosts)
{
    struct Placement search = {.pool.exec = SysBase, .catalog = &hosts->catalog, .tree = tree_base};
    BOOL good = TRUE;

    for (const struct PciHost* host = hosts->first; good && host; host = host->next) {
        search.bridge = host->key;
        good = planHost(&search, host);

        while (search.bridges) {
            struct BridgeDecode* b = search.bridges;

            search.bridges = b->next;
            freePciData(SysBase, b, sizeof(*b));
        }

        freeAllocationRanges(&search.pool);
    }

    good = good && applyAssignments(search.catalog, search.assignments);

    while (search.assignments) {
        struct Assignment* a = search.assignments;

        search.assignments = a->next;

        if (!good && a->current != a->device->resources.bars[a->index].config) {
            writeAddress(search.catalog, a, a->device->resources.bars[a->index].config);
        }

        freePciData(SysBase, a, sizeof(*a));
    }

    return good;
}
