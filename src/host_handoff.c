/* SPDX-License-Identifier: MPL-2.0 */
#include "host.h"
#include "probe.h"

// A driver stops its controller through a firmware mapping. Other
// functions can also move a decoder onto that range during the handoff.
// Compare even unsized slots without issuing any sizing writes.
static BOOL sameHandoffBars(const struct PciDevice* device)
{
    const struct PciFunction* function = &device->info.function;
    const struct PciResources* saved = &device->resources;
    struct PciBarSnapshot current;

    if (!sameSataLayout(device->config, function->device, saved->sata_layout) ||
        !snapshotBars(device->config, function->device, function->header_type, &current) ||
        current.count != saved->count ||
        current.rom != (saved->disabled_rom ? saved->disabled_rom : saved->rom.config) ||
        (current.count == 2 && !sameForwarding(&device->info.forwarding, &current.forwarding))) {
        return FALSE;
    }

    unsigned resizable = 0;
    for (unsigned i = 0; i < current.count; ++i) {
        const struct PciBar* bar = &saved->bars[i];
        uint64_t value = current.bars[i];

        // Classic has no runtime helper for variable 64-bit shifts.
        unsigned shift = current.shifts[i];
        if (shift) {
            uint64_t size = shift < 32 ? 1U << shift : (uint64_t)(1U << (shift - 32)) << 32;

            if (bar->size != size) {
                return FALSE;
            }

            resizable |= 1U << i;
        }

        // snapshotBars has checked that a wide BAR has an upper slot.
        if ((value & 7) == 4) {
            value |= (uint64_t)current.bars[++i] << 32;
        }

        if (value != bar->config) {
            return FALSE;
        }
    }

    return resizable == saved->resizable;
}

BOOL clearHandoffMaster(struct PciDevice* device, ULONG command)
{
    if (!device || !device->board.owner || device->handoff_owner || !device->resources_prepared ||
        !(device->info.command & 4) || command != (device->info.command & ~4U)) {
        return FALSE;
    }

    const struct PciConfig* config = device->config;
    ULONG slot = device->info.function.device;
    ULONG current;

    if (!checkCatalogFunction(device) || !sameHandoffBars(device) ||
        !checkHandoffCapabilities(config, slot) ||
        !writeConfig(config, slot, 4, 2, command) ||
        !readConfig(config, slot, 4, 2, &current) || current != command ||
        !checkHandoffCapabilities(config, slot)) {
        return FALSE;
    }

    // The board owner alone is advisory. Remember the particular claim
    // that requested the clear and observed its complete readback.
    device->handoff_owner = device->board.owner;
    return TRUE;
}

static BOOL checkHandoffFunction(const struct PciDevice* device, const struct PciFunction* current,
    BOOL stopped)
{
    const struct PciDeviceInfo* saved = &device->info;
    const struct PciFunction* function = &saved->function;
    ULONG header = function->header_type & 127;

    if (function->device != current->device || function->vendor_id != current->vendor_id ||
        function->device_id != current->device_id || classRevision(function) != classRevision(current) ||
        function->header_type != current->header_type || header > 1 || saved->command == 0xffff) {
        return FALSE;
    }

    if (device->interrupt_set || device->interrupt_allocation || device->interrupt_type ||
        device->interrupt_server || device->interrupt_provider || device->interrupt_library) {
        return FALSE;
    }

    // Existing masters need complete mappings before the drivers can
    // take ownership. A cleared command alone cannot prove a handoff.
    if (!stopped && (device->board.owner || device->handoff_owner)) {
        return FALSE;
    }

    if ((saved->command & 4) && (!device->resources_prepared ||
        (stopped && (!device->handoff_owner || device->handoff_owner != device->board.owner)))) {
        return FALSE;
    }

    ULONG expected = stopped ? saved->command & ~4U : saved->command;
    ULONG command;

    return checkHandoffCapabilities(device->config, function->device) && sameHandoffBars(device) &&
        readConfig(device->config, function->device, 4, 2, &command) && command == expected;
}

static BOOL checkHandoffCatalog(const struct PciHosts* hosts, BOOL stopped)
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
                !checkHandoffFunction(device, &current, stopped)) {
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

BOOL checkPciHandoffStart(const struct PciHosts* hosts)
{
    return checkHandoffCatalog(hosts, FALSE);
}

BOOL checkPciHandoff(const struct PciHosts* hosts)
{
    return checkHandoffCatalog(hosts, TRUE);
}
