/* SPDX-License-Identifier: MPL-2.0 */
#include "interrupt.h"
#include "catalog.h"
#include "interrupt_client.h"

#include "tree_client.h"

// An explicit MSI parent wins. Older PC trees have a single message
// controller. Never guess between several or ignore a malformed binding.
static APTR messageController(APTR DeviceTreeBase, APTR root, APTR bridge, PciInterruptProvider* InterruptBase)
{
    APTR parent = DT_FindProperty(bridge, (CONST_STRPTR)"msi-parent");

    if (parent) {
        return dtResolvePhandle(DeviceTreeBase, root, parent);
    }

    if (DT_FindProperty(bridge, (CONST_STRPTR)"msi-map")) {
        return NULL;
    }

    struct InterruptController* controller = NULL;
    APTR key = NULL;

    while ((controller = NextInterruptController(controller))) {
        if (controller->ic_Ops->ico_AllocMessages) {
            if (key) {
                return NULL;
            }

            key = controller->ic_Key;
        }
    }

    return key;
}

BOOL prepareDeviceInterrupt(APTR tree_base, APTR root, APTR bridge, PciInterruptProvider* InterruptBase,
    struct PciCatalog* catalog, struct pci_dev* board)
{
    if (!tree_base || !root || !bridge || !hasInterruptProvider(InterruptBase)) {
        return FALSE;
    }

    struct PciDevice* device = catalogDevice(catalog, board);

    if (!device || device->interrupt_set || device->interrupt_allocation || device->interrupt_server ||
        device->interrupt_type || device->interrupt_provider || device->interrupt_library ||
        device->info.interrupt_pin > 4) {
        return FALSE;
    }

    struct InterruptRoute route = {0};

    if (device->info.interrupt_pin) {
        struct DtInterrupt description;

        if (!resolveDeviceInterrupt(tree_base, root, bridge, catalog, device, &description) ||
            ResolveInterrupt(description.domain, (const ULONG*)description.specifier, description.cells, &route)) {
            return FALSE;
        }
    }

    // A zero pin explicitly means no INTx source. Otherwise the public library
    // query supplies the namespace and binding interpretation; PCI never guesses
    // a GSI from the configuration line byte or inspects controller internals.
    device->board.irq = route.ir_Number;
    device->interrupt_irq = route.ir_Number;
    device->interrupt_edge = !!(route.ir_Flags & INTF_EDGE);
    device->interrupt_active_low = !!(route.ir_Flags & INTF_ACTIVE_LOW);
    device->message_controller = messageController(tree_base, root, bridge, InterruptBase);
    device->interrupt_prepared = TRUE;

    return TRUE;
}
