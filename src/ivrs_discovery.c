/* SPDX-License-Identifier: MPL-2.0 */
#include "ivrs.h"
#include "dma_acpi.h"
#include "host.h"
#include "pci_memory.h"
#include "devicetree_address.h"
#include "tree_client.h"

void freeIvrsWindows(struct ExecBase* SysBase, struct IvrsInventory* inventory)
{
    if (inventory->windows) {
        freePciData(SysBase, inventory->windows, inventory->count * sizeof(*inventory->windows));
        *inventory = (struct IvrsInventory){0};
    }
}

BOOL discoverIvrsWindows(struct ExecBase* SysBase, APTR DeviceTreeBase,
    const struct PciHosts* hosts, struct IvrsInventory* result)
{
    if (!SysBase || !DeviceTreeBase || !hosts || !hosts->first || !result || result->windows || result->count) {
        return FALSE;
    }

    APTR node = NULL;
    for (const struct PciHost* host = hosts->first; host; host = host->next) {
        struct DmaInventory inventory;
        if (!readDmaInventory(DeviceTreeBase, host->key, &inventory) || !inventory.ivrs ||
            (node && node != inventory.ivrs)) {
            return FALSE;
        }
        node = inventory.ivrs;
    }

    APTR table = DT_FindProperty(node, (CONST_STRPTR)"acpi,table");
    APTR indices = DT_FindProperty(node, (CONST_STRPTR)"acpi,reg-index");
    APTR registers = DT_FindProperty(node, (CONST_STRPTR)"reg");
    if (!table || !indices || !registers || DT_FindProperty(node, (CONST_STRPTR)"acpi,reg-error")) {
        return FALSE;
    }

    // The guest tree supplies one address and one size cell per IVHD.
    const UBYTE* data = DT_GetPropValue(table);
    const UBYTE* records = DT_GetPropValue(indices);
    ULONG size = DT_GetPropLen(table);
    ULONG bytes = DT_GetPropLen(indices);
    ULONG count = bytes / 4;
    if (!data || !records || size < 48 || !count || bytes % 4 || count > (size - 48) / 24 ||
        count > UINT32_MAX / sizeof(struct IvrsWindow) || DT_GetPropLen(registers) != count * 8) {
        return FALSE;
    }

    struct IvrsInventory pending = {.count = count};
    pending.windows = allocatePciData(SysBase, count * sizeof(*pending.windows), FALSE);
    if (!pending.windows) {
        return FALSE;
    }

    for (ULONG i = 0; i < count; ++i) {
        struct IvrsWindow* window = pending.windows + i;
        const UBYTE* p = records + 4 * i;
        window->record = (ULONG)p[0] << 24 | (ULONG)p[1] << 16 | (ULONG)p[2] << 8 | p[3];
        if (!dtGetRegister(DeviceTreeBase, node, i, &window->base, &window->size)) {
            freeIvrsWindows(SysBase, &pending);
            return FALSE;
        }
    }

    if (!matchIvrsWindows(hosts, data, size, pending.windows, count)) {
        freeIvrsWindows(SysBase, &pending);
        return FALSE;
    }

    *result = pending;
    return TRUE;
}
