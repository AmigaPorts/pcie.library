/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"

// Intel VT-d sections 8.3, 8.3.1 and 8.4. The ACPI table is little endian
// and records need not be aligned for the guest CPU.
static ULONG word(const UBYTE* p)
{
    return p[0] | ((ULONG)p[1] << 8);
}

static ULONG dword(const UBYTE* p)
{
    return word(p) | (word(p + 2) << 16);
}

static uint64_t address(const UBYTE* p)
{
    return dword(p) | ((uint64_t)dword(p + 4) << 32);
}

// On the PC the ROM's /memory describes CPU-addressed Fast RAM. The
// motherboard area below 16 MiB has separate backing. Cross-check every
// byte against the original variable-length Multiboot memory records.
BOOL checkDmarRam(const struct DmarUnit* units, const UBYTE* map, ULONG bytes, ULONG base, ULONG size)
{
    if (!units || !units->handoff || !units->handoff->groups || !map || base < 0x1000000 ||
        !size || ((base | size) & 4095) || size - 1 > UINT32_MAX - base) {
        return FALSE;
    }

    uint64_t end = (uint64_t)base + size;
    for (const struct DmarUnit* unit = units; unit; unit = unit->next) {
        const struct DmarWindow* window = &unit->window;
        if ((window->physical < end && window->physical + window->size > base) ||
            (window->base < end && (uint64_t)window->base + window->size > base)) {
            return FALSE;
        }
    }
    for (const struct DmarGroup* group = units->handoff->groups; group; group = group->next) {
        for (const struct DmarReservation* region = group->reserved; region; region = region->next) {
            if (region->first < end && region->last >= base) {
                return FALSE;
            }
        }
    }

    // Firmware records can overlap or arrive out of order. Always finish
    // the scan, even if an earlier available record covered the whole bank.
    for (uint64_t first = base; first < end;) {
        uint64_t next = first;
        for (ULONG offset = 0; offset < bytes;) {
            const UBYTE* p = map + offset;
            if (bytes - offset < 4) {
                return FALSE;
            }

            ULONG length = dword(p);
            if (length < 20 || length > bytes - offset - 4) {
                return FALSE;
            }
            offset += length + 4;

            uint64_t start = address(p + 4);
            uint64_t span = address(p + 12);
            if (span > UINT64_MAX - start) {
                return FALSE;
            }
            if (!span || start >= end || start + span <= base) {
                continue;
            }
            if (dword(p + 20) != 1) {
                return FALSE;
            }
            if (start <= first && start + span > next) {
                next = start + span;
            }
        }
        if (next == first) {
            return FALSE;
        }
        first = next;
    }

    return TRUE;
}

static BOOL validTable(const UBYTE* data, ULONG size)
{
    if (!data || size < 48 || data[0] != 'D' || data[1] != 'M' || data[2] != 'A' || data[3] != 'R' ||
        dword(data + 4) != size) {
        return FALSE;
    }

    UBYTE sum = 0;
    for (ULONG i = 0; i < size; ++i) {
        sum += data[i];
    }
    return !sum;
}

static ULONG registerSize(const UBYTE* entry)
{
    return 4096UL << (entry[5] & 15);
}

static BOOL validRegisterBase(uint64_t base, ULONG bytes)
{
    return base && !(base & (bytes - 1)) && base <= UINT64_MAX - bytes;
}

static BOOL addId(ULONG* ids, UBYTE number)
{
    ULONG bit = 1UL << (number & 31);
    if (ids[number >> 5] & bit) {
        return FALSE;
    }

    ids[number >> 5] |= bit;
    return TRUE;
}

BOOL collectDmarInterrupts(struct DmarInterrupts* ids, const UBYTE* data, ULONG size)
{
    if (!ids || !data || size < 36 || dword(data + 4) != size) {
        return FALSE;
    }

    if (dword(data) == UINT32_C(0x54455048)) { // HPET
        // HPET 1.0a section 3.2.4. The number is independent of the
        // block ID and of the order of the tables in the device tree.
        if (size < 56 || data[8] != 1 || data[40] || data[42]) {
            return FALSE;
        }

        uint64_t base = address(data + 44);
        return base && !(base & 1023) && base <= UINT64_MAX - 0x4ff && addId(ids->hpets, data[52]);
    }

    if (dword(data) != UINT32_C(0x43495041)) { // APIC
        return TRUE;
    }
    if (ids->madt || size < 44) {
        return FALSE;
    }

    // ACPI 5.2.12 allows the same controller to be described once in
    // each format. Only its enumeration ID matters for VT-d matching.
    ULONG sapics[8] = {0};
    for (ULONG offset = 44; offset < size;) {
        const UBYTE* entry = data + offset;
        if (size - offset < 2 || entry[1] < 2 || entry[1] > size - offset) {
            return FALSE;
        }
        if (entry[0] == 1 && (entry[1] < 12 || !addId(ids->ioapics, entry[2]))) {
            return FALSE;
        }
        if (entry[0] == 6 && (entry[1] < 16 || !addId(sapics, entry[2]))) {
            return FALSE;
        }
        offset += entry[1];
    }

    for (unsigned i = 0; i < 8; ++i) {
        ids->ioapics[i] |= sapics[i];
    }
    ids->madt = TRUE;
    return TRUE;
}

// VT-d 8.3.1.1 and 8.3.1.2. Every explicit scope needs a firmware
// identity. With INTR_REMAP, every I/O APIC also needs an explicit scope,
// even on an INCLUDE_PCI_ALL unit. Only MSI-capable HPETs require one.
BOOL matchDmarInterrupts(const struct DmarInterrupts* ids, BOOL remapping, struct DmarPlan* plan)
{
    if (!ids || !plan || (remapping && !ids->madt)) {
        return FALSE;
    }

    struct DmarInterrupts remaining = *ids;
    for (const struct DmarSource* source = plan->sources; source; source = source->next) {
        if (source->type == DMAR_NAMESPACE) {
            continue;
        }

        ULONG* mask = source->type == DMAR_IOAPIC ? remaining.ioapics : remaining.hpets;
        unsigned index = source->number >> 5;
        ULONG bit = 1UL << (source->number & 31);
        if (!(mask[index] & bit)) {
            return FALSE;
        }
        mask[index] &= ~bit;
    }

    for (unsigned i = 0; i < 8; ++i) {
        if (remapping && remaining.ioapics[i]) {
            return FALSE;
        }
    }

    for (unsigned i = 0; i < 8; ++i) {
        plan->unscoped_hpet[i] = remaining.hpets[i];
    }
    plan->interrupt_remapping = remapping;
    plan->interrupts_checked = TRUE;
    return TRUE;
}

BOOL checkDmarTimers(const struct DmarPlan* plan, const struct DmarTimer* timers, ULONG count)
{
    if (!plan || !plan->interrupts_checked || count > 256 || (count && !timers)) {
        return FALSE;
    }

    ULONG scoped[8] = {0};
    for (const struct DmarSource* source = plan->sources; source; source = source->next) {
        if (source->type == DMAR_HPET && !addId(scoped, source->number)) {
            return FALSE;
        }
    }

    ULONG seen[8] = {0};
    for (ULONG i = 0; i < count; ++i) {
        const struct DmarTimer* timer = timers + i;
        if (timer->selected || !addId(seen, timer->number)) {
            return FALSE;
        }

        // VT-d 8.3.1.2. A capable comparator still needs a scope when
        // routed through an I/O APIC or when its interrupt is masked.
        ULONG bit = 1UL << (timer->number & 31);
        if (scoped[timer->number >> 5] & bit) {
            if (!timer->capable) {
                return FALSE;
            }
        } else if (plan->interrupt_remapping && timer->capable) {
            return FALSE;
        }
    }

    for (unsigned i = 0; i < 8; ++i) {
        if (seen[i] != (scoped[i] | plan->unscoped_hpet[i])) {
            return FALSE;
        }
    }
    return TRUE;
}

BOOL matchDmarWindows(const UBYTE* data, ULONG size, struct DmarWindow* windows, ULONG count)
{
    if (!windows || !count || !validTable(data, size)) {
        return FALSE;
    }

    // Include units in other segments and units without current clients.
    // Their positions still determine the reg indices of later devices.
    ULONG unit = 0, record = 0;
    for (ULONG offset = 48; offset < size; ++record) {
        if (size - offset < 4) {
            return FALSE;
        }
        const UBYTE* entry = data + offset;
        ULONG length = word(entry + 2);
        if (length < 4 || length > size - offset) {
            return FALSE;
        }
        offset += length;

        if (word(entry) != 0) {
            continue;
        }
        if (length < 16 || unit >= count) {
            return FALSE;
        }

        struct DmarWindow* window = &windows[unit];
        uint64_t physical = address(entry + 8);
        ULONG bytes = registerSize(entry);
        if (window->record != record || window->size != bytes || !validRegisterBase(physical, bytes) ||
            !window->base || (window->base & 4095) || bytes - 1 > UINT32_MAX - window->base) {
            return FALSE;
        }

        for (ULONG i = 0; i < unit; ++i) {
            const struct DmarWindow* other = &windows[i];
            if ((physical < other->physical + other->size && other->physical < physical + bytes) ||
                (window->base < (uint64_t)other->base + other->size &&
                    other->base < (uint64_t)window->base + bytes)) {
                return FALSE;
            }
        }
        window->physical = physical;
        ++unit;
    }
    return unit == count;
}

struct DevicePath {
    UBYTE root, last;
    BOOL bridge;
    unsigned depth;
    UBYTE slots[256];
};

static BOOL devicePath(const struct PciConfig* config, const struct PciFunction* function,
    const struct DmarTopology* topology, struct DevicePath* path)
{
    ULONG slot = function->device;
    unsigned bus = slot >> 8;
    unsigned header = function->header_type & 127;

    if (header > 1 || bus < config->first_bus || bus > config->last_bus) {
        return FALSE;
    }

    path->root = config->first_bus;
    path->last = config->last_bus;
    path->bridge = header == 1;
    path->depth = 0;

    // Store the endpoint first. Each step must reach a strictly lower bus.
    for (;;) {
        path->slots[path->depth++] = (UBYTE)slot;
        if (bus == path->root) {
            return TRUE;
        }

        // Root, upstream and downstream ports preserve the requester ID.
        // Only accept a PCIe-to-PCI bridge immediately above an endpoint.
        unsigned type = topology->port[bus];
        if (type < 4 || type > 7 || (type == 7 && (path->depth != 1 || path->bridge))) {
            return FALSE;
        }

        slot = topology->parents[bus];
        unsigned primary = slot >> 8;

        if (primary >= bus || primary < path->root) {
            return FALSE;
        }
        bus = primary;
    }
}

static BOOL matchScopes(const UBYTE* scope, ULONG remaining, const struct DevicePath* path,
    BOOL include_all, BOOL* matched, struct DmarCoverage* scopes)
{
    *matched = FALSE;

    while (remaining) {
        if (remaining < 8 || scope[1] < 8 || scope[1] > remaining || (scope[1] & 1)) {
            return FALSE;
        }

        unsigned type = scope[0], length = scope[1];
        unsigned depth = (length - 6) / 2;
        BOOL prefix = scope[5] == path->root;

        for (unsigned i = 0; i < depth; ++i) {
            unsigned device = scope[6 + 2 * i], function = scope[7 + 2 * i];
            if (device > 31 || function > 7) {
                return FALSE;
            }
            if (i < path->depth && path->slots[path->depth - 1 - i] != (device << 3 | function)) {
                prefix = FALSE;
            }
        }

        // I/O APIC, HPET and namespace source IDs are not PCI paths.
        if (type == 1 || type == 2) {
            // This host owns the complete bus interval. A scope starting
            // inside it must name the root, never a downstream bus.
            if (include_all || (scope[5] > path->root && scope[5] <= path->last)) {
                return FALSE;
            }
            if (scopes) {
                ++scopes->expected;
            }
            if (prefix && depth <= path->depth) {
                // A subtree includes the named bridge and its descendants.
                BOOL bridge = depth < path->depth || path->bridge;
                if ((type == 2) != bridge) {
                    return FALSE;
                }
                if (scopes && depth == path->depth) {
                    ++scopes->exact;
                }
                *matched = TRUE;
            } else if (prefix && !path->bridge) {
                // The firmware path continues beyond an endpoint.
                return FALSE;
            }
        } else if (type < 3 || type > 5) {
            return FALSE;
        }

        remaining -= length;
        scope += length;
    }
    return TRUE;
}

BOOL resolveDmarDevice(const UBYTE* data, ULONG size, const struct PciConfig* config,
    const struct PciFunction* function, const struct DmarTopology* topology, struct DmarRoute* route,
    BOOL (*reserve)(APTR, uint64_t, uint64_t), APTR context)
{
    struct DevicePath path;
    if (!config || !function || !topology || !route || !validTable(data, size) ||
        !devicePath(config, function, topology, &path)) {
        return FALSE;
    }

    struct DmarRoute selected = {0};
    selected.shared = path.depth > 1 && topology->port[function->device >> 8] == 7;
    selected.requester = selected.shared ? function->device & 0xff00 : function->device;
    BOOL have_default = FALSE;
    ULONG unit = 0, record = 0;

    for (ULONG offset = 48; offset < size; ++record) {
        const UBYTE* entry = data + offset;
        if (size - offset < 4) {
            return FALSE;
        }
        ULONG length = word(entry + 2);
        if (length < 4 || length > size - offset) {
            return FALSE;
        }
        offset += length;

        BOOL matched;
        if (word(entry) == 0) {
            if (length < 16) {
                return FALSE;
            }
            ULONG ordinal = unit++;
            if (word(entry + 6)) {
                continue;
            }

            BOOL all = entry[4] & 1;
            ULONG bytes = registerSize(entry);
            uint64_t base = address(entry + 8);

            if (have_default || !validRegisterBase(base, bytes) ||
                (!all && length == 16) ||
                !matchScopes(entry + 16, length - 16, &path, all, &matched, &selected.scopes)) {
                return FALSE;
            }

            // Secondary:00.0 can be the requester even when that function
            // is absent. It must agree on ownership but cannot satisfy an
            // explicit scope or claim an absent device's reserved memory.
            if (selected.shared && path.slots[0] && !all) {
                BOOL alias;
                path.slots[0] = 0;
                if (!matchScopes(entry + 16, length - 16, &path, FALSE, &alias, NULL) || alias != matched) {
                    return FALSE;
                }
                path.slots[0] = (UBYTE)function->device;
            }

            have_default = all;
            if (matched && selected.size) {
                return FALSE;
            }
            if (matched || (all && !selected.size)) {
                selected.record = record;
                selected.unit = ordinal;
                selected.size = bytes;
                selected.physical = base;
            }
        } else if (word(entry) == 1) {
            if (length < 32) {
                return FALSE;
            }
            if (word(entry + 6)) {
                continue;
            }

            uint64_t first = address(entry + 8), last = address(entry + 16);
            if (first >= last || (first & 4095) || (last & 4095) != 4095 || last == UINT64_MAX ||
                !matchScopes(entry + 24, length - 24, &path, FALSE, &matched, &selected.scopes)) {
                return FALSE;
            }
        }
    }

    if (!selected.size) {
        return FALSE;
    }

    // RMRRs can precede their DRHD. Finish validating the entire inventory
    // before notifying the caller, including for a catch-all unit.
    if (reserve) {
        for (ULONG offset = 48; offset < size;) {
            const UBYTE* entry = data + offset;
            ULONG length = word(entry + 2);
            offset += length;
            if (word(entry) != 1 || word(entry + 6)) {
                continue;
            }

            BOOL matched;
            if (!matchScopes(entry + 24, length - 24, &path, FALSE, &matched, NULL) ||
                (matched && !reserve(context, address(entry + 8), address(entry + 16)))) {
                return FALSE;
            }
        }
    }

    *route = selected;
    return TRUE;
}
