/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include "host.h"
#include "capability.h"
#include "pci_memory.h"

static BOOL readTopology(const struct PciCatalog* catalog, const struct PciConfig* config,
    struct DmarTopology* topology)
{
    UBYTE ends[256];
    if (!readPciParents(catalog, config, topology->parents, ends)) {
        return FALSE;
    }

    for (unsigned bus = config->first_bus + 1; bus <= config->last_bus; ++bus) {
        ULONG bridge = topology->parents[bus];
        if (bridge == 65535) {
            continue;
        }

        ULONG offset, available, flags;
        if (!readBarCapability(config, bridge, 0x10, &offset, &available) || !offset || available < 4 ||
            !readConfig(config, bridge, offset + 2, 2, &flags) || !(flags & 15)) {
            return FALSE;
        }

        unsigned type = (flags >> 4) & 15;
        if (type < 4 || type > 7) {
            return FALSE;
        }
        topology->port[bus] = type;
    }
    return TRUE;
}

void freeDmarPlan(struct ExecBase* SysBase, struct DmarPlan* plan)
{
    while (plan->sources) {
        struct DmarSource* source = plan->sources;
        plan->sources = source->next;
        freePciData(SysBase, source, sizeof(*source));
    }

    struct DmarGroup* groups = plan->groups;
    while (groups) {
        struct DmarGroup* next = groups->next;
        while (groups->reserved) {
            struct DmarReservation* range = groups->reserved;
            groups->reserved = range->next;
            freePciData(SysBase, range, sizeof(*range));
        }

        freePciData(SysBase, groups, sizeof(*groups));
        groups = next;
    }
    *plan = (struct DmarPlan){0};
}

struct ReservationList {
    struct ExecBase* exec;
    struct DmarReservation** head;
};

// Keep the union for this requester only. resolveDmarDevice rejects a
// UINT64_MAX endpoint, so testing for adjacent pages cannot wrap.
static BOOL reserveRange(APTR context, uint64_t first, uint64_t last)
{
    struct ReservationList* list = context;
    struct DmarReservation** link = list->head;

    while (*link && (*link)->last + 1 < first) {
        link = &(*link)->next;
    }

    struct DmarReservation* range = *link;
    if (!range || last + 1 < range->first) {
        struct DmarReservation* entry = allocatePciData(list->exec, sizeof(*entry), FALSE);
        if (!entry) {
            return FALSE;
        }

        *entry = (struct DmarReservation){range, first, last};
        *link = entry;
        return TRUE;
    }

    if (first < range->first) {
        range->first = first;
    }
    if (last > range->last) {
        range->last = last;
    }

    while (range->next && range->next->first <= range->last + 1) {
        struct DmarReservation* next = range->next;
        if (next->last > range->last) {
            range->last = next->last;
        }
        range->next = next->next;
        freePciData(list->exec, next, sizeof(*next));
    }
    return TRUE;
}

// VT-d 8.3.1. Only a multi-hop I/O APIC path needs bridge traversal.
// Integrated sources can have a bus number outside every ECAM window.
static BOOL sourceId(const struct PciHosts* hosts, const UBYTE* scope, UWORD* requester)
{
    unsigned bus = scope[5];
    unsigned last = scope[1] - 2;
    if (last > 6) {
        const struct PciHost* host = hosts->first;
        while (host && host->config.first_bus != bus) {
            host = host->next;
        }

        UWORD parents[256];
        UBYTE ends[256];
        if (scope[0] != DMAR_IOAPIC || !host ||
            !readPciParents(&hosts->catalog, &host->config, parents, ends)) {
            return FALSE;
        }

        for (unsigned i = 6; i < last; i += 2) {
            unsigned bridge = bus << 8 | scope[i] << 3 | scope[i + 1];
            do {
                if (++bus > host->config.last_bus) {
                    return FALSE;
                }
            } while (parents[bus] != bridge);
        }
    }

    *requester = bus << 8 | scope[last] << 3 | scope[last + 1];
    return TRUE;
}

static ULONG word(const UBYTE* p)
{
    return p[0] | (ULONG)p[1] << 8;
}

// resolveDmarDevice has checked every record boundary and segment-zero
// scope, including each path pair. Collect sources once per table, even
// for DRHDs that have no matching PCI function.
static BOOL planSources(struct ExecBase* SysBase, const struct PciHosts* hosts,
    const UBYTE* data, ULONG size, struct DmarPlan* plan)
{
    struct DmarSource** tail = &plan->sources;
    ULONG record = 0, unit = 0;
    for (ULONG offset = 48; offset < size; ++record) {
        const UBYTE* entry = data + offset;
        ULONG type = word(entry), length = word(entry + 2);
        offset += length;

        if (type > 1) {
            continue;
        }

        ULONG ordinal = unit;
        if (!type) {
            ++unit;
        }
        if (word(entry + 6)) {
            continue;
        }

        for (const UBYTE* scope = entry + (type ? 24 : 16); scope < entry + length; scope += scope[1]) {
            if (scope[0] < DMAR_IOAPIC) {
                continue;
            }

            // Only PCI groups have an RMRR union. Never silently lose a
            // reservation for an engine outside those groups.
            UWORD requester;
            if (type || !sourceId(hosts, scope, &requester)) {
                return FALSE;
            }

            for (const struct DmarSource* prior = plan->sources; prior; prior = prior->next) {
                if ((prior->type == scope[0] && prior->number == scope[4]) ||
                    (prior->requester == requester && prior->unit != ordinal)) {
                    return FALSE;
                }
            }

            for (const struct DmarGroup* group = plan->groups; group; group = group->next) {
                if (group->route.requester == requester && group->route.unit != ordinal) {
                    return FALSE;
                }
            }

            struct DmarSource* source = allocatePciData(SysBase, sizeof(*source), TRUE);
            if (!source) {
                return FALSE;
            }

            source->record = record;
            source->unit = ordinal;
            source->requester = requester;
            source->type = scope[0];
            source->number = scope[4];
            *tail = source;
            tail = &source->next;
        }
    }

    // ANDD declarations may precede or follow the referencing DRHD.
    for (ULONG offset = 48; offset < size;) {
        const UBYTE* entry = data + offset;
        ULONG length = word(entry + 2);
        offset += length;
        if (word(entry) != 4) {
            continue;
        }

        if (length < 11 || entry[8] != '\\' || entry[length - 1]) {
            return FALSE;
        }
        for (ULONG i = 9; i < length - 1; ++i) {
            if (!entry[i] || entry[i] > 127) {
                return FALSE;
            }
        }

        struct DmarSource* source = plan->sources;
        while (source && (source->type != DMAR_NAMESPACE || source->number != entry[7])) {
            source = source->next;
        }
        if (!source || source->name) {
            return FALSE;
        }
        source->name = entry + 8;
    }

    for (const struct DmarSource* source = plan->sources; source; source = source->next) {
        if (source->type == DMAR_NAMESPACE && !source->name) {
            return FALSE;
        }
    }
    return TRUE;
}

BOOL planDmarCatalog(struct ExecBase* SysBase, const struct PciHosts* hosts,
    const UBYTE* data, ULONG size, struct DmarPlan* plan)
{
    if (!SysBase || !hosts || !hosts->first || !hosts->catalog.count || !data ||
        !plan || plan->groups || plan->sources) {
        return FALSE;
    }

    struct DmarPlan pending = {0};
    struct DmarGroup** tail = &pending.groups;
    const struct PciDevice* device = hosts->catalog.first;
    ULONG count = 0, expected = 0, exact = 0;

    // appendCatalog emits one ordered run per host. A PCIe-to-PCI bridge
    // aliases all functions on its secondary bus, including a sparse bus.
    for (const struct PciHost* host = hosts->first; host; host = host->next) {
        struct DmarTopology topology = {0};
        if (!readTopology(&hosts->catalog, &host->config, &topology)) {
            goto failed;
        }

        struct DmarGroup* group = NULL;
        ULONG previous = 0;
        while (device && device->config == &host->config) {
            const struct PciFunction* function = &device->info.function;
            BOOL bridge = (function->header_type & 127) == 1;
            if (bridge != (function->class_code >> 8 == 0x0604) ||
                (group && function->device <= previous) || count >= hosts->catalog.count) {
                goto failed;
            }

            if (!group || !group->route.shared || (function->device >> 8) != (previous >> 8)) {
                group = allocatePciData(SysBase, sizeof(*group), TRUE);
                if (!group) {
                    goto failed;
                }
                group->first = device;
                *tail = group;
                tail = &group->next;
            }

            struct ReservationList list = {SysBase, &group->reserved};
            struct DmarRoute route;
            if (!resolveDmarDevice(data, size, &host->config, function, &topology, &route, reserveRange, &list)) {
                goto failed;
            }

            if (!count) {
                expected = route.scopes.expected;
            }
            if (expected != route.scopes.expected || route.scopes.exact > expected - exact) {
                goto failed;
            }
            exact += route.scopes.exact;

            if (group->members) {
                if (!route.shared || route.requester != group->route.requester || route.unit != group->route.unit) {
                    goto failed;
                }
                group->route.scopes.exact += route.scopes.exact;
            } else {
                group->route = route;
            }

            ++group->members;
            ++count;
            previous = function->device;
            device = device->next;
        }
    }

    if (device || count != hosts->catalog.count || exact != expected ||
        !planSources(SysBase, hosts, data, size, &pending)) {
        goto failed;
    }

    pending.host_width = data[36] + 1;
    *plan = pending;
    return TRUE;
failed:
    freeDmarPlan(SysBase, &pending);
    return FALSE;
}
