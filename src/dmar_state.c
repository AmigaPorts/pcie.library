/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include "catalog.h"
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

void freeDmarUnits(struct ExecBase* SysBase, struct DmarUnit* units)
{
    while (units) {
        struct DmarUnit* next = units->next;
        freePciData(SysBase, units, sizeof(*units));
        units = next;
    }
}

BOOL sampleDmarUnits(struct ExecBase* SysBase, const struct DmarGroup* groups, struct DmarUnit** result)
{
    if (!SysBase || !groups || !result || *result) {
        return FALSE;
    }

    struct DmarUnit* pending = NULL;
    for (const struct DmarGroup* group = groups; group; group = group->next) {
        const struct DmarRoute* route = &group->route;
        if (!group->members || !group->registers || (group->registers & 4095) ||
            route->size < 4096 || route->size - 1 > UINT32_MAX - group->registers || !checkDevices(group)) {
            goto failed;
        }

        struct DmarUnit* unit = pending;
        while (unit && unit->unit != route->unit) {
            unit = unit->next;
        }

        if (!unit) {
            unit = allocatePciData(SysBase, sizeof(*unit), TRUE);
            if (!unit) {
                goto failed;
            }
            unit->unit = route->unit;
            unit->window = (struct DmarWindow){route->record, group->registers, route->size, route->physical};
            unit->next = pending;
            pending = unit;
        } else if (unit->window.record != route->record || unit->window.base != group->registers ||
            unit->window.size != route->size || unit->window.physical != route->physical) {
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

    // Bracket a second configuration check with two independent samples.
    // Never return a partial list if any device or controller has changed.
    for (struct DmarUnit* unit = pending; unit; unit = unit->next) {
        if (!readState(&unit->window, &unit->state)) {
            goto failed;
        }
    }
    for (const struct DmarGroup* group = groups; group; group = group->next) {
        if (!checkDevices(group)) {
            goto failed;
        }
    }
    for (const struct DmarUnit* unit = pending; unit; unit = unit->next) {
        struct DmarState current;
        const struct DmarState* saved = &unit->state;
        if (!readState(&unit->window, &current) || current.version != saved->version ||
            current.status != saved->status || current.faults != saved->faults ||
            current.capability != saved->capability || current.extended != saved->extended) {
            goto failed;
        }
    }

    *result = pending;
    return TRUE;
failed:
    freeDmarUnits(SysBase, pending);
    return FALSE;
}
