/* SPDX-License-Identifier: MPL-2.0 */
#include "interrupt_vectors.h"
#include "interrupt_allocation.h"
#include "interrupt.h"
#include "intx.h"
#include "pci_memory.h"
#include <libraries/pci_constants.h>
#include <libraries/bcmpcie_errors.h>

static LONG detach(struct PciCatalog* catalog, struct PciDevice* device, ULONG vector)
{
    struct PciInterruptServer* server = &device->interrupt_set->servers[vector];

    if (!server->bound) {
        return PCIE_OK;
    }

    LONG result;

    if (device->interrupt_type == PCI_IRQ_INTX) {
        if (!enableIntx(catalog, &device->board, FALSE)) {
            return PCIE_ERR_IO;
        }

        result = unbindDeviceInterrupt(catalog, &device->board, &server->server);

        if (result) {
            result = pciInterruptError(result);
        }
    } else {
        result = unbindDeviceMessage(catalog, &device->board, vector, &server->server);
    }

    if (!result) {
        server->bound = FALSE;

        // During whole-set teardown retain the comparison key until the
        // provider releases its reservation. The callback only uses client.
        if (device->interrupt_set->ready) {
            server->owner = NULL;
        }
    }

    return result;
}

LONG freeInterruptVectors(struct ExecBase* SysBase, struct PciCatalog* catalog, struct pci_dev* board)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (!SysBase || !device) {
        return PCIE_ERR_INVAL;
    }

    struct PciInterruptSet* set = device->interrupt_set;

    if (set) {
        set->ready = FALSE;

        for (ULONG vector = 0; vector < set->count; ++vector) {
            set->servers[vector].client = NULL;
        }

        LONG result = device->interrupt_type == PCI_IRQ_INTX ?
            (enableIntx(catalog, board, FALSE) ? PCIE_OK : PCIE_ERR_IO) : stopDeviceMessages(catalog, board);

        if (result) {
            return result;
        }

        for (ULONG vector = 0; vector < set->count; ++vector) {
            result = detach(catalog, device, vector);

            if (result) {
                return result;
            }
        }
    }

    LONG result = releaseDeviceReservations(SysBase, catalog, board);

    if (result) {
        return result;
    }

    if (set) {
        device->interrupt_set = NULL;
        freePciData(SysBase, set, sizeof(*set) + set->count * sizeof(*set->servers));
    }

    return PCIE_OK;
}

LONG remLegacyInterruptServer(struct ExecBase* SysBase, struct PciCatalog* catalog,
    struct pci_dev* board, struct Interrupt* client)
{
    struct PciDevice* device = catalogDevice(catalog, board);
    struct PciInterruptSet* set = device ? device->interrupt_set : NULL;

    // Legacy registration allocates exactly one vector. Validate before
    // retiring any client, including on retries after a refused release.
    if (!client || !set || set->count != 1 || set->servers[0].owner != client) {
        return PCIE_ERR_INVAL;
    }

    return freeInterruptVectors(SysBase, catalog, board);
}

LONG allocateInterruptVectors(struct ExecBase* SysBase, PciInterruptProvider* interrupt_base,
    struct PciCatalog* catalog, struct pci_dev* board, ULONG minimum, ULONG maximum, ULONG flags)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (!SysBase || !device || !validInterruptRequest(minimum, maximum, flags)) {
        return PCIE_ERR_INVAL;
    }

    struct PciInterruptSet* previous = device->interrupt_set;
    struct PciInterruptAllocation* allocation = device->interrupt_allocation;

    // FreeIntVectors cannot tell its caller that cleanup failed. Retry only
    // whole-set retirement or a reservation already being rolled back. Even
    // an empty ready set still belongs to the caller that allocated it.
    if (previous || (allocation && allocation->phase == PCI_INTERRUPT_RELEASING)) {
        if ((previous && previous->ready) || freeInterruptVectors(SysBase, catalog, board)) {
            return PCIE_ERR_BUSY;
        }
    }

    LONG count = reserveDeviceInterrupts(SysBase, interrupt_base, catalog, board, minimum, maximum, flags);

    if (count < 1) {
        return count;
    }

    struct PciInterruptSet* set = allocatePciData(SysBase, sizeof(*set) + count * sizeof(*set->servers), TRUE);

    if (!set) {
        // A refused release stays reachable through the private device record;
        // FreeIntVectors or the next allocation can retry without a set.
        releaseDeviceReservations(SysBase, catalog, board);

        return PCIE_ERR_NOMEM;
    }

    set->count = count;

    for (ULONG vector = 0; vector < set->count; ++vector) {
        initPciInterruptServer(set->servers + vector);
    }

    device->interrupt_set = set;

    LONG result = device->interrupt_type == PCI_IRQ_INTX ?
        (enableIntx(catalog, board, FALSE) ? PCIE_OK : PCIE_ERR_IO) : programDeviceMessages(catalog, board);

    if (result) {
        freeInterruptVectors(SysBase, catalog, board);

        return result;
    }

    set->ready = TRUE;

    return count;
}

LONG addInterruptVectorServer(struct ExecBase* SysBase, struct PciCatalog* catalog,
    struct pci_dev* board, ULONG vector, struct Interrupt* client)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (!SysBase || !device || !client || !client->is_Code || !device->interrupt_set ||
        vector >= device->interrupt_set->count) {
        return PCIE_ERR_INVAL;
    }

    struct PciInterruptSet* set = device->interrupt_set;

    if (!set->ready) {
        return PCIE_ERR_BUSY;
    }

    struct PciInterruptServer* server = set->servers + vector;

    if (server->owner || server->bound) {
        return server->client == client && server->bound ? PCIE_OK : PCIE_ERR_BUSY;
    }

#if defined(__mc68000__) || defined(__amigaos4__)
    // interrupt.library orders the forwarding server at registration time.
    server->server.is_Node.ln_Pri = client->is_Node.ln_Pri;
#endif

    LONG result;

    if (device->interrupt_type == PCI_IRQ_INTX) {
        result = bindDeviceInterrupt(device->interrupt_provider, catalog, board, &server->server);

        if (result) {
            result = pciInterruptError(result);
        }
    } else {
        result = bindDeviceMessage(SysBase, catalog, board, vector, &server->server);
    }

    if (result) {
        return result;
    }

    server->bound = TRUE;
    server->owner = client;
    server->client = client;
    result = device->interrupt_type == PCI_IRQ_INTX ?
        (enableIntx(catalog, board, TRUE) ? PCIE_OK : PCIE_ERR_IO) : activateDeviceMessage(catalog, board, vector);

    if (result) {
        server->client = NULL;

        // The hardware may have accepted an unverified write. A refused detach
        // leaves only our inert server attached, never the caller's object.
        detach(catalog, device, vector);
    }

    return result;
}

LONG remInterruptVectorServer(struct PciCatalog* catalog, struct pci_dev* board,
    ULONG vector, struct Interrupt* client)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (!device || !client || !device->interrupt_set || vector >= device->interrupt_set->count) {
        return PCIE_ERR_INVAL;
    }

    struct PciInterruptServer* server = device->interrupt_set->servers + vector;

    if (!server->owner) {
        return PCIE_ERR_NODEV;
    }

    if (server->owner != client) {
        return PCIE_ERR_INVAL;
    }

    server->client = NULL;

    return detach(catalog, device, vector);
}

BOOL maskInterruptVector(struct PciCatalog* catalog, struct pci_dev* board, ULONG vector, BOOL mask)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (!device || !device->interrupt_set || !device->interrupt_set->ready ||
        vector >= device->interrupt_set->count || !device->interrupt_set->servers[vector].client) {
        return FALSE;
    }

    return device->interrupt_type == PCI_IRQ_INTX ? maskIntx(catalog, board, vector, mask) :
        maskDeviceMessage(catalog, board, vector, mask);
}

ULONG getInterruptVectorType(struct PciCatalog* catalog, struct pci_dev* board)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    return device && device->interrupt_set && device->interrupt_set->ready ? device->interrupt_type : 0;
}
