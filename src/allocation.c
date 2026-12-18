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
    BOOL applied;
};

struct BridgeDecode {
    struct BridgeDecode* next;
    ULONG slot;
    uint64_t first[2], last[2];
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
    const struct PciConfig* config = device->config;
    ULONG slot = device->info.function.device;
    ULONG mem, pref, base_high = 0, limit_high = 0;

    if (!readConfig(config, slot, 0x20, 4, &mem) ||
        !readConfig(config, slot, 0x24, 4, &pref) || (mem & 0x000f000f) ||
        (pref & 15) != ((pref >> 16) & 15) || (pref & 15) > 1) {
        return FALSE;
    }

    if ((pref & 1) && (!readConfig(config, slot, 0x28, 4, &base_high) ||
        !readConfig(config, slot, 0x2c, 4, &limit_high))) {
        return FALSE;
    }

    struct BridgeDecode* bridge = allocatePciData(SysBase, sizeof(*bridge), FALSE);

    if (!bridge) {
        return FALSE;
    }

    bridge->slot = slot;
    bridge->enabled = (device->info.command & 2) != 0;
    bridge->first[0] = (uint64_t)(mem & 0xfff0) << 16;
    bridge->last[0] = (mem & 0xfff00000) | 0xfffff;
    bridge->first[1] = ((uint64_t)base_high << 32) | ((uint64_t)(pref & 0xfff0) << 16);
    bridge->last[1] = ((uint64_t)limit_high << 32) | (pref & 0xfff00000) | 0xfffff;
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
                exclude(first, last, b->first[i], b->last[i], &next);
            }

            continue;
        }

        // Only an already enabled, forwarding bridge can supply a child BAR.
        // Non-prefetchable registers cannot live behind a prefetchable window.
        uint64_t following = UINT64_MAX;

        for (unsigned i = 0; b->enabled && i < (search->bar->config & 8 ? 2U : 1U); ++i) {
            if (b->first[i] > b->last[i]) {
                continue;
            }

            if (b->first[i] <= first && last <= b->last[i]) {
                following = first;
                break;
            }

            if (b->first[i] > first && b->first[i] < following) {
                following = b->first[i];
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
    return device->resources_prepared && !(device->info.function.header_type & 0x7f) &&
        !(device->info.command & 7) && !device->board.owner;
}

static BOOL needsAddress(const struct PciDevice* device, unsigned index)
{
    const struct PciBar* bar = &device->resources.bars[index];

    return bar->size && !(bar->config & 1) && (!bar->address || !device->mappings.bars[index]);
}

static BOOL planHost(struct Placement* search, const struct PciHost* host)
{
    uint64_t sizes = 0;
    struct ExecBase* SysBase = search->pool.exec;

    for (struct PciDevice* d = search->catalog->first; d; d = d->next) {
        if (d->config == &host->config && eligible(d)) {
            for (unsigned i = 0; i < d->resources.count; ++i) {
                if (needsAddress(d, i)) {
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
                if (d->resources.bars[i].size != size || !needsAddress(d, i)) {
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

                    *a = (struct Assignment){search->assignments, d, i, search->address, search->logical, FALSE};
                    search->assignments = a;
                }
            }
        }
    }

    return TRUE;
}

static BOOL matchesAddress(const struct Assignment* a, uint64_t value)
{
    const struct PciDevice* d = a->device;
    ULONG slot = d->info.function.device, offset = 0x10 + 4 * a->index;
    BOOL wide = (d->resources.bars[a->index].config & 6) == 4;
    ULONG low, high;

    return readConfig(d->config, slot, offset, 4, &low) && low == (ULONG)value &&
        (!wide || (readConfig(d->config, slot, offset + 4, 4, &high) && high == (ULONG)(value >> 32)));
}

static BOOL writeAddress(const struct Assignment* a, uint64_t value)
{
    const struct PciDevice* d = a->device;
    ULONG slot = d->info.function.device, offset = 0x10 + 4 * a->index;
    BOOL wide = (d->resources.bars[a->index].config & 6) == 4;

    BOOL upper = !wide || writeConfig(d->config, slot, offset + 4, 4, value >> 32);
    BOOL lower = writeConfig(d->config, slot, offset, 4, (ULONG)value);

    return upper && lower && matchesAddress(a, value);
}

static BOOL applyAssignments(struct Assignment* assignments)
{
    for (struct Assignment* a = assignments; a; a = a->next) {
        struct PciDevice* d = a->device;
        const struct PciBar* bar = &d->resources.bars[a->index];
        ULONG identity, command;
        ULONG slot = d->info.function.device;

        if (!readConfig(d->config, slot, 0, 4, &identity) ||
            identity != ((ULONG)d->info.function.device_id << 16 | d->info.function.vendor_id) ||
            !readConfig(d->config, slot, 4, 2, &command) || command != d->info.command ||
            !matchesAddress(a, bar->config)) {
            return FALSE;
        }

        a->applied = TRUE;

        if (!writeAddress(a, a->address | (bar->config & 15))) {
            if (!writeAddress(a, bar->config)) {
                return FALSE;
            }

            a->applied = FALSE;
        }
    }

    for (const struct Assignment* a = assignments; a; a = a->next) {
        if (a->applied) {
            struct PciBar* bar = &a->device->resources.bars[a->index];

            bar->address = a->address;
            bar->config = a->address | (bar->config & 15);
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

    good = good && applyAssignments(search.assignments);

    while (search.assignments) {
        struct Assignment* a = search.assignments;

        search.assignments = a->next;

        if (!good && a->applied) {
            writeAddress(a, a->device->resources.bars[a->index].config);
        }

        freePciData(SysBase, a, sizeof(*a));
    }

    return good;
}
