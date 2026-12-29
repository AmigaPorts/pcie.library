/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include "io.h"

// Intel VT-d 9.1, 9.3 and 9.8. The root and each context table have
// 256 sixteen-byte entries. Second-stage tables have 512 eight-byte
// entries. Use 4 KiB leaves so a reservation never grants adjacent RAM.
enum { PAGE_SIZE = 4096, PRESENT = 1, READ_WRITE = 3 };

// Count distinct prefixes of the sorted, disjoint RMRRs. Two ranges
// separated by a hole can still share any number of intermediate tables.
static uint64_t childPages(const struct DmarGroup* group, ULONG levels)
{
    uint64_t count = 0;
    for (ULONG level = 1; level < levels; ++level) {
        uint64_t previous = UINT64_MAX;
        for (const struct DmarReservation* r = group->reserved; r; r = r->next) {
            uint64_t first = r->first >> 12;
            uint64_t last = r->last >> 12;
            for (ULONG i = 0; i < level; ++i) {
                first >>= 9;
                last >>= 9;
            }
            count += last - first + (first != previous);
            previous = last;
        }
    }
    return count;
}

BOOL planDmarTables(const struct DmarUnit* units, const struct DmarUnit* unit, struct DmarLayout* result)
{
    if (!units || !units->handoff || !unit || !result) {
        return FALSE;
    }
    const struct DmarUnit* owner = units;
    while (owner && owner != unit) {
        owner = owner->next;
    }
    if (!owner || unit->state.status || unit->state.faults || unit->namespace_devices) {
        return FALSE;
    }

    const struct DmarPlan* plan = units->handoff;
    ULONG cap = (ULONG)unit->state.capability;
    ULONG nd = cap & 7;
    ULONG maximum = ((cap >> 16) & 63) + 1;
    if (!plan->groups || plan->host_width < 32 || plan->host_width > 52 || nd == 7) {
        return FALSE;
    }

    // Keep domain zero unused, including on units caching absent entries.
    // A bridge alias has one requester and one domain for all its members.
    ULONG domains = 0, buses[8] = {0};
    uint64_t pages = 1;
    ULONG needed = 32;
    for (const struct DmarGroup* group = plan->groups; group; group = group->next) {
        if (group->route.unit != unit->unit) {
            continue;
        }
        if (++domains >= (1UL << (4 + 2 * nd))) {
            return FALSE;
        }
        ++pages; // Second-stage root
        unsigned bus = group->route.requester >> 8;
        ULONG bit = 1UL << (bus & 31);
        if (!(buses[bus >> 5] & bit)) {
            buses[bus >> 5] |= bit;
            ++pages; // Context table
        }

        uint64_t end = 0;
        for (const struct DmarReservation* r = group->reserved; r; r = r->next) {
            if (r->first < end || r->first > r->last || (r->first & 4095) || (r->last & 4095) != 4095 ||
                r->last == UINT64_MAX) {
                return FALSE;
            }
            end = r->last + 1;
        }
        if (end) {
            ULONG width = 32;
            for (ULONG high = (end - 1) >> 32; high; high >>= 1) {
                ++width;
            }
            if (width > needed) {
                needed = width;
            }
        }
    }

    // CAP.MGAW and the selected CAP.SAGAW both limit device addresses.
    // Only the explicitly reserved pages need identity translations.
    if (needed > maximum || needed > plan->host_width) {
        return FALSE;
    }
    ULONG levels = 3;
    while (levels <= 5 && (needed > 12 + 9 * levels || !(cap & (1UL << (levels + 6))))) {
        ++levels;
    }
    if (levels > 5) {
        return FALSE;
    }

    for (const struct DmarGroup* group = plan->groups; group; group = group->next) {
        if (group->route.unit == unit->unit) {
            pages += childPages(group, levels);
        }
    }
    if (pages > UINT32_MAX / PAGE_SIZE) {
        return FALSE;
    }
    *result = (struct DmarLayout){(ULONG)pages, domains, levels};
    return TRUE;
}

struct TableWriter {
    const struct DmarPages* pages;
    ULONG used;
};

// All table storage is freshly zeroed Classic Fast RAM below 4 GiB.
// Only a reserved leaf can have a nonzero high address word.
static UBYTE* childTable(struct TableWriter* writer, UBYTE* entry, ULONG flags)
{
    const struct DmarPages* pages = writer->pages;
    ULONG value = readPciLong(entry);
    ULONG offset;
    if (value) {
        offset = (value & ~4095UL) - pages->physical;
        if ((value & 4095) != flags || !offset || offset >= writer->used) {
            return NULL;
        }
    } else {
        if (writer->used >= pages->size) {
            return NULL;
        }
        offset = writer->used;
        writer->used += PAGE_SIZE;
        writePciLong(entry, (pages->physical + offset) | flags);
    }
    return (UBYTE*)pages->address + offset;
}

static BOOL mapReserved(struct TableWriter* writer, UBYTE* root, ULONG levels, const struct DmarReservation* r)
{
    // VT-d 3.16. Grant read/write only to the scoped requester's domain.
    for (uint64_t address = r->first; address <= r->last; address += PAGE_SIZE) {
        UBYTE* table = root;
        unsigned index[5];
        uint64_t page = address >> 12;
        for (ULONG i = 0; i < levels; ++i) {
            index[i] = page & 511;
            page >>= 9;
        }
        for (ULONG i = levels - 1; i; --i) {
            table = childTable(writer, table + 8 * index[i], READ_WRITE);
            if (!table) {
                return FALSE;
            }
        }

        UBYTE* leaf = table + 8 * index[0];
        writePciLong(leaf + 4, address >> 32);
        writePciLong(leaf, (ULONG)address | READ_WRITE);
    }
    return TRUE;
}

BOOL buildDmarTables(const struct DmarUnit* units, const struct DmarUnit* unit, const struct DmarPages* pages)
{
    struct DmarLayout layout;
    if (!pages || !pages->address || !pages->physical || (((uintptr_t)pages->address | pages->physical) & 4095) ||
        !planDmarTables(units, unit, &layout) || pages->size != layout.pages * PAGE_SIZE ||
        pages->size - 1 > UINT32_MAX - pages->physical) {
        return FALSE;
    }

    UBYTE* root = pages->address;
    for (ULONG offset = 0; offset < pages->size; offset += 4) {
        if (readPciLong(root + offset)) {
            return FALSE;
        }
    }

    struct TableWriter writer = {pages, PAGE_SIZE};
    ULONG domain = 0;
    for (const struct DmarGroup* group = units->handoff->groups; group; group = group->next) {
        if (group->route.unit != unit->unit) {
            continue;
        }
        UWORD id = group->route.requester;
        UBYTE* context = childTable(&writer, root + 16 * (id >> 8), PRESENT);
        if (!context) {
            return FALSE;
        }
        UBYTE* entry = context + 16 * (id & 255);
        if (readPciLong(entry)) {
            return FALSE;
        }
        writePciLong(entry + 8, (++domain << 8) | (layout.levels - 2));
        UBYTE* second = childTable(&writer, entry, PRESENT);
        if (!second) {
            return FALSE;
        }
        for (const struct DmarReservation* r = group->reserved; r; r = r->next) {
            if (!mapReserved(&writer, second, layout.levels, r)) {
                return FALSE;
            }
        }
    }
    return writer.used == pages->size;
}
