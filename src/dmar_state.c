/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include "catalog.h"
#include "host.h"
#include "io.h"
#include "pci_memory.h"

// Intel VT-d 10.4. Use aligned little-endian 32-bit transactions, including
// for the two halves of the read-only capability registers.
static uint64_t readCapabilityPair(const UBYTE* address)
{
    ULONG low = readPciLong(address);
    ULONG high = readPciLong(address + 4);

    return (uint64_t)high << 32 | low;
}

static BOOL readState(const struct DmarWindow* window, struct DmarState* state)
{
    const UBYTE* base = (const UBYTE*)(uintptr_t)window->base;
    state->version = readPciLong(base);
    if (state->version < 0x10 || state->version > 0xff) {
        return FALSE;
    }

    state->status = readPciLong(base + 0x1c);
    state->faults = readPciLong(base + 0x34);
    state->capability = readCapabilityPair(base + 8);
    state->extended = readCapabilityPair(base + 0x10);

    if (state->status == UINT32_MAX || state->faults == UINT32_MAX ||
        state->capability == UINT64_MAX || state->extended == UINT64_MAX) {
        return FALSE;
    }

    // IRO and FRO are in 16-byte units. Validate the invalidation pair and
    // the entire fault record array, without accessing either one.
    ULONG invalidation = ((state->extended >> 8) & 0x3ff) * 16;
    ULONG records = ((state->capability >> 24) & 0x3ff) * 16;
    ULONG bytes = (((state->capability >> 40) & 255) + 1) * 16;
    return invalidation >= 0x50 && records >= 0x50 &&
        invalidation + 16 <= window->size && records + bytes <= window->size &&
        (invalidation + 16 <= records || records + bytes <= invalidation);
}

static BOOL sameStates(const struct DmarUnit* units)
{
    for (const struct DmarUnit* unit = units; unit; unit = unit->next) {
        struct DmarState current;
        const struct DmarState* saved = &unit->state;
        if (!readState(&unit->window, &current) || current.version != saved->version ||
            current.status != saved->status || current.faults != saved->faults ||
            current.capability != saved->capability || current.extended != saved->extended) {
            return FALSE;
        }
    }

    return TRUE;
}

static BOOL checkDevices(const struct DmarGroup* group)
{
    const struct PciDevice* device = group->first;
    for (ULONG i = 0; i < group->members; ++i) {
        if (!device || !checkCatalogFunction(device)) {
            return FALSE;
        }

        const struct PciFunction* function = &device->info.function;
        if ((function->header_type & 127) == 1 &&
            !checkBridgeForwarding(device->config, function->device, &device->info.forwarding)) {
            return FALSE;
        }
        device = device->next;
    }
    return device == (group->next ? group->next->first : NULL);
}

BOOL freeDmarUnits(struct ExecBase* SysBase, struct DmarUnit* units)
{
    for (const struct DmarUnit* unit = units; unit; unit = unit->next) {
        if (unit->pinned) {
            return FALSE;
        }
    }

    while (units) {
        struct DmarUnit* next = units->next;
        freeDmarPages(SysBase, &units->tables);
        freePciData(SysBase, units, sizeof(*units));
        units = next;
    }
    return TRUE;
}

// A single DRHD can serve many PCI groups and firmware devices. Check
// every binding before the first register read, even for an existing unit.
static struct DmarUnit* collectUnit(struct ExecBase* SysBase, struct DmarUnit** list,
    ULONG index, const struct DmarWindow* window)
{
    if (!window->base || (window->base & 4095) || window->size < 4096 ||
        window->size - 1 > UINT32_MAX - window->base) {
        return NULL;
    }

    for (struct DmarUnit* unit = *list; unit; unit = unit->next) {
        if (unit->unit == index) {
            if (unit->window.record != window->record || unit->window.base != window->base ||
                unit->window.size != window->size || unit->window.physical != window->physical) {
                return NULL;
            }
            return unit;
        }
    }

    struct DmarUnit* unit = allocatePciData(SysBase, sizeof(*unit), TRUE);
    if (unit) {
        unit->unit = index;
        unit->window = *window;
        unit->next = *list;
        *list = unit;
    }
    return unit;
}

BOOL sampleDmarUnits(struct ExecBase* SysBase, const struct DmarPlan* plan, struct DmarUnit** result)
{
    if (!SysBase || !plan || !plan->groups || !plan->interrupts_checked || !result || *result) {
        return FALSE;
    }

    struct DmarUnit* pending = NULL;
    for (const struct DmarGroup* group = plan->groups; group; group = group->next) {
        const struct DmarRoute* route = &group->route;
        if (!group->members || !checkDevices(group)) {
            goto failed;
        }

        struct DmarWindow window = {route->record, group->registers, route->size, route->physical};
        struct DmarUnit* unit = collectUnit(SysBase, &pending, route->unit, &window);
        if (!unit) {
            goto failed;
        }

        const struct PciDevice* device = group->first;
        for (ULONG i = 0; i < group->members; ++i) {
            if (device->info.command & 4) {
                if ((device->info.function.header_type & 127) == 1) {
                    ++unit->bridge_masters;
                } else {
                    ++unit->endpoint_masters;
                }
            }
            device = device->next;
        }
    }

    for (const struct DmarSource* source = plan->sources; source; source = source->next) {
        struct DmarWindow window = {source->record, source->registers, source->size, source->physical};
        struct DmarUnit* unit = collectUnit(SysBase, &pending, source->unit, &window);
        if (!unit) {
            goto failed;
        }

        switch (source->type) {
            case DMAR_IOAPIC:
                ++unit->ioapics;
                break;
            case DMAR_HPET:
                ++unit->hpets;
                break;
            case DMAR_NAMESPACE:
                ++unit->namespace_devices;
                break;
            default:
                goto failed;
        }
    }

    // Bracket a second configuration check with two independent samples.
    // Never return a partial list if any device or controller has changed.
    for (struct DmarUnit* unit = pending; unit; unit = unit->next) {
        if (!readState(&unit->window, &unit->state)) {
            goto failed;
        }
    }
    for (const struct DmarGroup* group = plan->groups; group; group = group->next) {
        if (!checkDevices(group)) {
            goto failed;
        }
    }
    if (!sameStates(pending)) {
        goto failed;
    }

    *result = pending;
    return TRUE;
failed:
    freeDmarUnits(SysBase, pending);
    return FALSE;
}

BOOL beginDmarHandoff(struct ExecBase* SysBase, const struct PciHosts* hosts, const struct DmarPlan* plan,
    const struct DmarTimer* timers, ULONG count, struct DmarUnit** result)
{
    if (!SysBase || !hosts || !plan || !plan->groups || plan->groups->first != hosts->catalog.first ||
        !result || *result || !checkDmarTimers(plan, timers, count) || !checkPciHandoffStart(hosts)) {
        return FALSE;
    }

    struct DmarUnit* pending = NULL;
    if (!sampleDmarUnits(SysBase, plan, &pending)) {
        return FALSE;
    }

    // This path stops PCI functions only. Leave firmware state, including
    // latched status and faults, and unclaimed ACPI DMA engines alone.
    for (const struct DmarUnit* unit = pending; unit; unit = unit->next) {
        if (unit->state.status || unit->state.faults || unit->namespace_devices) {
            freeDmarUnits(SysBase, pending);
            return FALSE;
        }
    }

    pending->handoff = plan;
    *result = pending;
    return TRUE;
}

BOOL checkDmarHandoff(const struct PciHosts* hosts, const struct DmarUnit* units,
    const struct DmarTimer* timers, ULONG count)
{
    // The discovery catalog still records the original command. Only
    // checkPciHandoff verifies the changed command against the live claim.
    return hosts && units && !units->pinned && units->handoff && units->handoff->groups &&
        units->handoff->groups->first == hosts->catalog.first && checkDmarTimers(units->handoff, timers, count) &&
        checkPciHandoff(hosts) && sameStates(units) &&
        checkPciHandoff(hosts) && sameStates(units);
}

BOOL prepareDmarRoots(struct ExecBase* SysBase, APTR tree_base, const struct PciHosts* hosts,
    struct DmarUnit* units, const struct DmarTimer* timers, ULONG count)
{
    // Check the whole list before taking ownership of any allocation.
    // A repeated call must never discard an earlier set of tables.
    for (const struct DmarUnit* unit = units; unit; unit = unit->next) {
        if (unit->tables.address || unit->tables.physical || unit->tables.size) {
            return FALSE;
        }
    }

    if (!SysBase || !tree_base || !checkDmarHandoff(hosts, units, timers, count)) {
        return FALSE;
    }

    for (struct DmarUnit* unit = units; unit; unit = unit->next) {
        struct DmarLayout layout;
        if (!planDmarTables(units, unit, &layout) ||
            !allocateDmarPages(SysBase, tree_base, units, layout.pages, &unit->tables) ||
            !buildDmarTables(units, unit, &unit->tables)) {
            goto failed;
        }
    }

    // Building a large reserved region can take time. Recheck all stopped
    // claims and controller observations before retaining any of the roots.
    if (checkDmarHandoff(hosts, units, timers, count)) {
        return TRUE;
    }

failed:
    for (struct DmarUnit* unit = units; unit; unit = unit->next) {
        freeDmarPages(SysBase, &unit->tables);
    }
    return FALSE;
}
