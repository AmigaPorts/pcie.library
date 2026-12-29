/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include "dma_acpi.h"
#include "host.h"
#include "pci_memory.h"
#include "devicetree_address.h"
#include "tree_client.h"

static BOOL readWindows(APTR DeviceTreeBase, APTR node, const UBYTE* indices,
    struct DmarWindow* windows, ULONG count)
{
    for (ULONG i = 0; i < count; ++i) {
        const UBYTE* p = indices + 4 * i;
        windows[i].record = (ULONG)p[0] << 24 | (ULONG)p[1] << 16 | (ULONG)p[2] << 8 | p[3];
        if (!dtGetRegister(DeviceTreeBase, node, i, &windows[i].base, &windows[i].size)) {
            return FALSE;
        }
    }

    return TRUE;
}

// readDmaInventory has validated the complete table set and checksums.
// Match by the payload, since the acpi,signature label is optional.
static BOOL checkInterrupts(APTR DeviceTreeBase, APTR node, BOOL remapping, struct DmarPlan* plan)
{
    struct DmarInterrupts ids = {0};
    APTR tables = DT_GetParent(node);
    APTR key = NULL;

    while ((key = dtFindCompatible(DeviceTreeBase, tables, key, "acpi,table"))) {
        APTR table = DT_FindProperty(key, (CONST_STRPTR)"acpi,table");
        if (!table || !collectDmarInterrupts(&ids, DT_GetPropValue(table), DT_GetPropLen(table))) {
            return FALSE;
        }
    }

    return matchDmarInterrupts(&ids, remapping, plan);
}

BOOL discoverDmarPlan(struct ExecBase* SysBase, APTR DeviceTreeBase,
    const struct PciHosts* hosts, struct DmarPlan* plan)
{
    if (!SysBase || !DeviceTreeBase || !hosts || !hosts->first || !plan || plan->groups || plan->sources) {
        return FALSE;
    }

    APTR node = NULL;
    for (const struct PciHost* host = hosts->first; host; host = host->next) {
        struct DmaInventory inventory;
        if (!readDmaInventory(DeviceTreeBase, host->key, &inventory) || !inventory.dmar ||
            (node && node != inventory.dmar)) {
            return FALSE;
        }
        node = inventory.dmar;
    }

    APTR table = DT_FindProperty(node, (CONST_STRPTR)"acpi,table");
    APTR indices = DT_FindProperty(node, (CONST_STRPTR)"acpi,reg-index");
    APTR registers = DT_FindProperty(node, (CONST_STRPTR)"reg");
    if (!table || !indices || !registers || DT_FindProperty(node, (CONST_STRPTR)"acpi,reg-error")) {
        return FALSE;
    }

    // The PC publishes one address cell and one size cell per DRHD.
    // Bound the allocation by the number of minimum-size DRHD records.
    const UBYTE* data = DT_GetPropValue(table);
    const UBYTE* records = DT_GetPropValue(indices);
    ULONG size = DT_GetPropLen(table);
    ULONG bytes = DT_GetPropLen(indices);
    ULONG count = bytes / 4;
    if (!data || !records || size < 48 || !count || bytes % 4 || count > (size - 48) / 16 ||
        count > UINT32_MAX / sizeof(struct DmarWindow) || DT_GetPropLen(registers) != count * 8) {
        return FALSE;
    }

    struct DmarWindow* windows = allocatePciData(SysBase, count * sizeof(*windows), FALSE);
    if (!windows) {
        return FALSE;
    }

    struct DmarPlan pending = {0};
    BOOL valid = readWindows(DeviceTreeBase, node, records, windows, count) &&
        matchDmarWindows(data, size, windows, count) && planDmarCatalog(SysBase, hosts, data, size, &pending);

    for (struct DmarGroup* group = pending.groups; group; group = group->next) {
        const struct DmarRoute* route = &group->route;
        if (route->unit >= count || route->record != windows[route->unit].record ||
            route->physical != windows[route->unit].physical || route->size != windows[route->unit].size) {
            valid = FALSE;
            break;
        }

        group->registers = windows[route->unit].base;
    }

    for (struct DmarSource* source = pending.sources; source; source = source->next) {
        if (source->unit >= count || source->record != windows[source->unit].record) {
            valid = FALSE;
            break;
        }

        source->registers = windows[source->unit].base;
        source->size = windows[source->unit].size;
        source->physical = windows[source->unit].physical;
    }

    freePciData(SysBase, windows, count * sizeof(*windows));
    if (!valid || !checkInterrupts(DeviceTreeBase, node, data[37] & 1, &pending)) {
        freeDmarPlan(SysBase, &pending);
        return FALSE;
    }

    *plan = pending;
    return TRUE;
}
