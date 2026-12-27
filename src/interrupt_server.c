/* SPDX-License-Identifier: MPL-2.0 */
#include "interrupt.h"
#include "catalog.h"
#include <exec/interrupts.h>
#include "interrupt_client.h"
#include <libraries/pci_constants.h>

LONG bindDeviceInterrupt(PciInterruptProvider* InterruptBase, struct PciCatalog* catalog,
    struct pci_dev* board, struct Interrupt* server)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (!device || !server || !server->is_Code) {
        return INTERR_BAD_ARGUMENT;
    }

    if (!hasInterruptProvider(InterruptBase)) {
        return INTERR_NOT_READY;
    }

    if (device->interrupt_type && device->interrupt_type != PCI_IRQ_INTX) {
        return INTERR_NOT_ROUTABLE;
    }

    if (device->interrupt_type && device->interrupt_provider != InterruptBase) {
        return INTERR_NOT_READY;
    }

    if (device->interrupt_allocation) {
        return INTERR_NOT_READY;
    }

    if (!device->interrupt_prepared) {
        return INTERR_NOT_READY;
    }

    if (!device->info.interrupt_pin || device->info.interrupt_pin > 4) {
        return INTERR_NOT_ROUTABLE;
    }

    if (device->interrupt_server) {
        return device->interrupt_server == server && device->interrupt_library == InterruptBase ?
            0 : INTERR_REGISTERED;
    }

    // The private resolved IRQ remains authoritative even if a caller changes
    // the writable public pci_dev. Polarity must be set before registration.
    ULONG flags = (device->interrupt_edge ? INTF_EDGE : 0) | (device->interrupt_active_low ? INTF_ACTIVE_LOW : 0);
    LONG status = AddInterruptServer(device->interrupt_irq, flags, server);

    if (status) {
        return status;
    }

    device->interrupt_server = server;
    device->interrupt_library = InterruptBase;

    return 0;
}

LONG unbindDeviceInterrupt(struct PciCatalog* catalog, struct pci_dev* board, struct Interrupt* server)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (!device || !server) {
        return INTERR_BAD_ARGUMENT;
    }

    if (!device->interrupt_server) {
        return INTERR_NOT_FOUND;
    }

    if (device->interrupt_server != server) {
        return INTERR_BAD_ARGUMENT;
    }

    PciInterruptProvider* InterruptBase = device->interrupt_library;

    if (!InterruptBase) {
        return INTERR_NOT_READY;
    }

    LONG status = RemInterruptServer(device->interrupt_irq, server);

    if (status) {
        return status;
    }

    device->interrupt_server = NULL;
    device->interrupt_library = NULL;

    return 0;
}
