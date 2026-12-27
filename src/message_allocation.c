/* SPDX-License-Identifier: MPL-2.0 */
#include "message_allocation.h"
#include "interrupt_client.h"
#include "pci_memory.h"
#include <libraries/pci_constants.h>
#include <libraries/bcmpcie_errors.h>

LONG pciInterruptError(LONG status)
{
    switch (status) {
        case INTERR_BUSY:
        case INTERR_TRIGGER:
        case INTERR_NOT_READY:
        case INTERR_REGISTERED:
            return PCIE_ERR_BUSY;
        case INTERR_UNSUPPORTED:
        case INTERR_NO_CONTROLLER:
        case INTERR_NOT_ROUTABLE:
            return PCIE_ERR_NOTSUPP;
        case INTERR_NO_MESSAGES:
        case INTERR_NO_MEMORY:
            return PCIE_ERR_NOMEM;
        case INTERR_BAD_NUMBER:
        case INTERR_BAD_ARGUMENT:
            return PCIE_ERR_INVAL;
        case INTERR_NOT_FOUND:
            return PCIE_ERR_NODEV;
        default:
            return PCIE_ERR_IO;
    }
}

LONG releasePciMessages(struct ExecBase* SysBase, struct PciMessageAllocation* allocation)
{
    if (!SysBase || !allocation) {
        return PCIE_ERR_INVAL;
    }

    if (!allocation->messages) {
        return allocation->provider || allocation->type || allocation->count || allocation->capacity ?
            PCIE_ERR_INVAL : PCIE_OK;
    }

    if (!allocation->provider || !allocation->capacity || allocation->capacity > 2048 ||
        allocation->count > allocation->capacity ||
        (allocation->type != PCI_IRQ_MSI && allocation->type != PCI_IRQ_MSIX) ||
        (allocation->type == PCI_IRQ_MSI && (allocation->capacity > 32 ||
            (allocation->count && (allocation->count & (allocation->count - 1)))))) {
        return PCIE_ERR_INVAL;
    }

    PciInterruptProvider* InterruptBase = allocation->provider;

    while (allocation->count) {
        ULONG count = allocation->type == PCI_IRQ_MSI ? allocation->count : 1;
        ULONG first = allocation->count - count;
        LONG status = FreeInterruptMessages(&allocation->messages[first], count);

        if (status) {
            return pciInterruptError(status);
        }

        allocation->count = first;
    }

    freePciData(SysBase, allocation->messages, allocation->capacity * sizeof(*allocation->messages));
    *allocation = (struct PciMessageAllocation){0};

    return PCIE_OK;
}

LONG reservePciMessages(struct ExecBase* SysBase, PciInterruptProvider* InterruptBase,
    APTR controller, ULONG type, ULONG minimum, ULONG maximum, ULONG limit, struct PciMessageAllocation* allocation)
{
    if (!SysBase || !allocation || !maximum || minimum > maximum || !limit ||
        (type != PCI_IRQ_MSI && type != PCI_IRQ_MSIX) ||
        (type == PCI_IRQ_MSI ? limit > 32 || (limit & (limit - 1)) : limit > 2048)) {
        return PCIE_ERR_INVAL;
    }

    if (allocation->messages || allocation->provider || allocation->type || allocation->count || allocation->capacity) {
        return PCIE_ERR_BUSY;
    }

    if (!hasInterruptProvider(InterruptBase)) {
        return PCIE_ERR_NOTSUPP;
    }

    if (!controller) {
        return PCIE_ERR_NOTSUPP;
    }

    if (!minimum) {
        minimum = 1;
    }

    ULONG capacity = maximum < limit ? maximum : limit;

    if (type == PCI_IRQ_MSI) {
        ULONG count = 1;

        while (count <= capacity / 2) {
            count *= 2;
        }

        capacity = count;
    }

    if (capacity < minimum) {
        return PCIE_ERR_NOMEM;
    }

    struct InterruptMessage* messages = allocatePciData(SysBase, capacity * sizeof(*messages), TRUE);

    if (!messages) {
        return PCIE_ERR_NOMEM;
    }

    *allocation = (struct PciMessageAllocation){InterruptBase, messages, type, 0, capacity};

    LONG status = INTERR_NO_MEMORY;

    if (type == PCI_IRQ_MSI) {
        for (ULONG count = capacity; count >= minimum; count /= 2) {
            status = AllocInterruptMessages(controller, count, INTMF_BLOCK, messages);

            if (status == INTERR_NO_MESSAGES) {
                status = INTERR_NO_MEMORY;
            }

            if (!status) {
                allocation->count = count;

                return count;
            }

            if (status != INTERR_NO_MEMORY) {
                break;
            }
        }
    } else {
        while (allocation->count < capacity) {
            status = AllocInterruptMessages(controller, 1, 0, messages + allocation->count);

            if (status == INTERR_NO_MESSAGES) {
                status = INTERR_NO_MEMORY;
            }

            if (status) {
                break;
            }

            ++allocation->count;
        }

        if (allocation->count == capacity ||
            (status == INTERR_NO_MEMORY && allocation->count >= minimum)) {
            return allocation->count;
        }
    }

    LONG cleanup = releasePciMessages(SysBase, allocation);

    return cleanup ? cleanup : pciInterruptError(status);
}
