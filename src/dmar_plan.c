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

void freeDmarGroups(struct ExecBase* SysBase, struct DmarGroup* groups)
{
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

BOOL planDmarCatalog(struct ExecBase* SysBase, const struct PciHosts* hosts,
    const UBYTE* data, ULONG size, struct DmarGroup** groups)
{
    if (!SysBase || !hosts || !hosts->first || !hosts->catalog.count || !data || !groups || *groups) {
        return FALSE;
    }

    struct DmarGroup* pending = NULL;
    struct DmarGroup** tail = &pending;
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

    if (device || count != hosts->catalog.count || exact != expected) {
        goto failed;
    }

    *groups = pending;
    return TRUE;
failed:
    freeDmarGroups(SysBase, pending);
    return FALSE;
}
