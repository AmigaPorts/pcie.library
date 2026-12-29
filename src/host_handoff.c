/* SPDX-License-Identifier: MPL-2.0 */
#include "host.h"
#include "probe.h"

static BOOL checkStoppedFunction(const struct PciDevice* device, const struct PciFunction* current)
{
    const struct PciDeviceInfo* saved = &device->info;
    const struct PciFunction* function = &saved->function;
    ULONG header = function->header_type & 127;

    if (function->device != current->device || function->vendor_id != current->vendor_id ||
        function->device_id != current->device_id || classRevision(function) != classRevision(current) ||
        function->header_type != current->header_type || header > 1 || saved->command == 0xffff) {
        return FALSE;
    }

    // A vanished master enable alone is not a driver handoff. The original
    // requester must still be claimed. Ownership is advisory, so check the
    // hardware even on claimed functions and on previously inactive ones.
    if (((saved->command & 4) && !device->board.owner) || device->interrupt_set ||
        device->interrupt_allocation || device->interrupt_type || device->interrupt_server ||
        device->interrupt_provider || device->interrupt_library) {
        return FALSE;
    }

    if (header == 1 && !checkBridgeForwarding(device->config, function->device, &saved->forwarding)) {
        return FALSE;
    }

    struct PciProbe probe = {.config = device->config, .device = function->device};
    ULONG command;

    return prepareProbe(&probe) && readConfig(device->config, function->device, 4, 2, &command) &&
        command == (saved->command & ~4U);
}

BOOL checkPciHandoff(const struct PciHosts* hosts)
{
    if (!hosts || !hosts->first || !hosts->catalog.count || hosts->shared_dma.allocations) {
        return FALSE;
    }

    const struct PciDevice* device = hosts->catalog.first;
    const struct PciDevice* last = NULL;
    ULONG remaining = hosts->catalog.count;

    // Replay discovery in catalog order. Walking only the old list would
    // miss a new function or a previously hidden downstream bus.
    for (const struct PciHost* host = hosts->first; host; host = host->next) {
        if (host->dma.allocations) {
            return FALSE;
        }

        ULONG cursor = (ULONG)host->config.first_bus << 8;
        struct PciFunction current;
        enum PciScanResult status;

        while ((status = nextPciFunction(&host->config, &cursor, &current)) == PCI_SCAN_FUNCTION) {
            if (!remaining || !device || device->config != &host->config ||
                !checkStoppedFunction(device, &current)) {
                return FALSE;
            }

            --remaining;
            last = device;
            device = device->next;
        }

        if (status != PCI_SCAN_END) {
            return FALSE;
        }
    }

    return !remaining && !device && last == hosts->catalog.last;
}
