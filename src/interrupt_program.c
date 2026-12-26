/* SPDX-License-Identifier: MPL-2.0 */
#include "interrupt_allocation.h"
#include <libraries/pci_constants.h>
#include <libraries/bcmpcie_errors.h>

static BOOL validAllocation(const struct PciDevice* device)
{
    const struct PciInterruptAllocation* allocation = device->interrupt_allocation;

    return allocation && allocation->messages.messages && allocation->messages.count &&
        allocation->messages.count <= allocation->messages.capacity &&
        allocation->messages.provider == device->interrupt_provider && device->interrupt_provider &&
        allocation->messages.type == device->interrupt_type &&
        (device->interrupt_type == PCI_IRQ_MSI || device->interrupt_type == PCI_IRQ_MSIX);
}

static BOOL sameTableBar(const struct PciDevice* device, unsigned index)
{
    if (index >= device->resources.count || index >= 6) {
        return FALSE;
    }

    uint64_t expected = device->resources.bars[index].config;
    ULONG slot = device->info.function.device;
    ULONG offset = 0x10 + index * 4;
    ULONG value;

    if (!readConfig(device->config, slot, offset, 4, &value) || value != (ULONG)expected) {
        return FALSE;
    }

    if ((expected & 7) == 4) {
        return index + 1 < device->resources.count && index < 5 &&
            readConfig(device->config, slot, offset + 4, 4, &value) && value == expected >> 32;
    }

    return TRUE;
}

// The provider can take time to reserve the vectors. Check the function and
// both capability locations again before using any saved register address.
static LONG checkMessageTarget(const struct PciDevice* device)
{
    const struct PciFunction* function = &device->info.function;
    const struct PciInterruptAllocation* allocation = device->interrupt_allocation;
    const struct PciConfig* config = device->config;
    ULONG slot = function->device;
    ULONG value;

    if (!readConfig(config, slot, 0, 4, &value) ||
        value != ((ULONG)function->device_id << 16 | function->vendor_id) ||
        !readConfig(config, slot, 8, 4, &value) ||
        value != (function->class_code << 8 | function->revision) ||
        !readConfig(config, slot, 14, 1, &value) || value != function->header_type) {
        return PCIE_ERR_IO;
    }

    struct PciMsi msi;
    struct PciMsix msix;

    if (!readMsiCapability(config, slot, &msi) || !readMsixCapability(config, slot, &msix)) {
        return PCIE_ERR_IO;
    }

    if ((msi.control & 1) || (msix.control & 0x8000)) {
        return PCIE_ERR_BUSY;
    }

    // Compare layout only. Pending bits can change independently of setup.
    const struct PciMsix* saved = &allocation->msix;

    if (msi.offset != allocation->msi.offset || ((msi.control ^ allocation->msi.control) & 0x18e) ||
        msix.offset != saved->offset || msix.vectors != saved->vectors ||
        msix.table_bar != saved->table_bar || msix.table_offset != saved->table_offset ||
        msix.pending_bar != saved->pending_bar || msix.pending_offset != saved->pending_offset) {
        return PCIE_ERR_IO;
    }

    if (device->interrupt_type == PCI_IRQ_MSIX) {
        if (!sameTableBar(device, msix.table_bar) ||
            (msix.pending_bar != msix.table_bar && !sameTableBar(device, msix.pending_bar)) ||
            !readConfig(config, slot, 4, 2, &value) || !(value & 2)) {
            return PCIE_ERR_IO;
        }
    }

    return PCIE_OK;
}

LONG programDeviceMessages(struct PciCatalog* catalog, struct pci_dev* board)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (!device || !validAllocation(device)) {
        return PCIE_ERR_INVAL;
    }

    struct PciInterruptAllocation* allocation = device->interrupt_allocation;

    if (allocation->phase != PCI_INTERRUPT_RESERVED || device->interrupt_server || device->interrupt_library) {
        return PCIE_ERR_BUSY;
    }

    LONG status = checkMessageTarget(device);

    if (status) {
        return status;
    }

    ULONG slot = device->info.function.device;

    // Mark ownership before the first possible write. A failed readback does
    // not prove that the device ignored the write, so release must stay blocked.
    allocation->phase = PCI_INTERRUPT_PROGRAMMING;

    if (device->interrupt_type == PCI_IRQ_MSI) {
        if (!programMsi(device->config, slot, &allocation->msi, allocation->messages.count,
                allocation->messages.messages)) {
            return PCIE_ERR_IO;
        }

        if (allocation->msi.control & 0x100) {
            for (ULONG vector = 0; vector < allocation->messages.count; ++vector) {
                if (!maskMsiVector(device->config, slot, &allocation->msi, vector, TRUE)) {
                    return PCIE_ERR_IO;
                }
            }
        }
    } else {
        if (!enableMsix(device->config, slot, &allocation->msix, FALSE, TRUE)) {
            return PCIE_ERR_IO;
        }

        // The function mask alone is insufficient once registration later
        // unmasks the function. Unallocated entries must stay individually masked.
        for (ULONG vector = 0; vector < allocation->msix.vectors; ++vector) {
            if (!maskMsixVector(&allocation->tables, vector, TRUE)) {
                return PCIE_ERR_IO;
            }
        }

        for (ULONG vector = 0; vector < allocation->messages.count; ++vector) {
            if (!programMsixVector(&allocation->tables, vector, allocation->messages.messages + vector)) {
                return PCIE_ERR_IO;
            }
        }
    }

    allocation->phase = PCI_INTERRUPT_PROGRAMMED;

    return PCIE_OK;
}

LONG stopDeviceMessages(struct PciCatalog* catalog, struct pci_dev* board)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (!device || !validAllocation(device)) {
        return PCIE_ERR_INVAL;
    }

    struct PciInterruptAllocation* allocation = device->interrupt_allocation;

    if (allocation->phase == PCI_INTERRUPT_STOPPED || allocation->phase == PCI_INTERRUPT_RELEASING) {
        return PCIE_OK;
    }

    // Before the first programming attempt only the provider reservation is
    // ours. Never disable a live device that failed the read-only checks.
    if (allocation->phase == PCI_INTERRUPT_RESERVED) {
        allocation->phase = PCI_INTERRUPT_STOPPED;
        return PCIE_OK;
    }

    allocation->phase = PCI_INTERRUPT_STOPPING;

    ULONG slot = device->info.function.device;
    BOOL stopped = device->interrupt_type == PCI_IRQ_MSI ?
        enableMsi(device->config, slot, &allocation->msi, FALSE) :
        enableMsix(device->config, slot, &allocation->msix, FALSE, TRUE);

    if (!stopped) {
        return PCIE_ERR_IO;
    }

    allocation->phase = PCI_INTERRUPT_STOPPED;

    return PCIE_OK;
}
