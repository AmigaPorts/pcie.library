/* SPDX-License-Identifier: MPL-2.0 */
#include "state.h"
#include "allocation.h"
#include "interrupt.h"
#include "interrupt_client.h"
#include "msi.h"
#include "tree_client.h"

#ifdef __amigaos4__
#include <interfaces/exec.h>
#else
#define __NOLIBBASE__
#include <proto/exec.h>
#endif

static APTR openTree(struct ExecBase* SysBase)
{
#ifdef __amigaos4__
    struct ExecIFace* exec = (struct ExecIFace*)SysBase->MainInterface;
    if (!exec) {
        return NULL;
    }

    struct Library* resource = exec->OpenResource("devicetree.resource");

    return resource ? exec->GetInterface(resource, "main", 1, NULL) : NULL;
#else
    return OpenResource((CONST_STRPTR)"devicetree.resource");
#endif
}

static PciInterruptProvider* openInterrupts(struct ExecBase* SysBase)
{
#ifdef __amigaos4__
    struct ExecIFace* exec = (struct ExecIFace*)SysBase->MainInterface;
    struct Library* library = exec->OpenLibrary(INTERRUPTNAME, INTERRUPT_VERSION);
    if (!library) {
        return NULL;
    }

    PciInterruptProvider* provider = (PciInterruptProvider*)exec->GetInterface(
        library, INTERRUPT_INTERFACE, INTERRUPT_VERSION, NULL);
    if (!provider) {
        exec->CloseLibrary(library);
    }

    return provider;
#else
    return OpenLibrary((CONST_STRPTR)INTERRUPTNAME, INTERRUPT_VERSION);
#endif
}

static struct PciHost* deviceHost(struct PciHosts* hosts, const struct PciDevice* device)
{
    for (struct PciHost* host = hosts->first; host; host = host->next) {
        if (&host->config == device->config) {
            return host;
        }
    }

    return NULL;
}

// A zero slot may implement a 32-bit memory BAR. Only inactive endpoints
// can receive new placements. For the others, check whether address zero
// is mappable before disturbing the device to measure such a BAR.
static BOOL planZeroBars(struct PciState* state, struct PciDevice* device, const struct PciResources* bounds)
{
    if (!canSkipZeroBars(device, bounds->count)) {
        return TRUE;
    }

    unsigned skip = zeroBarSlots(bounds);

    if (skip) {
        struct PciHost* host = deviceHost(&state->hosts, device);
        if (!host) {
            return FALSE;
        }

        ULONG logical;
        enum PciAddressResult result = lookupPciAddress(state->tree_base, host->key, PCI_MEMORY32, 0, 1, &logical);

        if (result == PCI_ADDRESS_INVALID) {
            return FALSE;
        }

        if (result == PCI_ADDRESS_OUTSIDE_WINDOW) {
            device->resources.skip_zero = skip;
        }
    }

    return TRUE;
}

// Check capability requirements even when the device's decode is off.
// Every assigned base must already be in the catalog.
static BOOL checkBarRequirements(struct PciState* state, struct PciDevice* device)
{
    struct PciMsix capability;
    ULONG slot = device->info.function.device;
    BOOL ahci = device->info.function.class_code == 0x010601;
    BOOL xhci = device->info.function.class_code == 0x0c0330;

    if (!readMsixCapability(device->config, slot, &capability)) {
        return FALSE;
    }

    // Firmware and completed probes supply actual lengths. Never extend
    // either one to accommodate a capability outside the reported resource.
    if (device->resources_prepared) {
        return (!capability.offset || checkMsixBars(&capability, &device->resources)) &&
            (!xhci || checkXhciBar(&device->resources, TRUE)) &&
            (!ahci || checkSataBar(device->config, slot, &device->resources, TRUE));
    }

    if (!capability.offset && !ahci && !xhci) {
        return planZeroBars(state, device, &device->resources);
    }

    struct PciResources bounds = device->resources;

    return boundRequiredBars(device, &capability, &bounds) &&
        checkCatalogAssignments(&state->hosts.catalog, device, &bounds) &&
        planZeroBars(state, device, &bounds);
}

static BOOL checkHostRoutes(const struct PciHosts* hosts)
{
    for (const struct PciHost* host = hosts->first; host; host = host->next) {
        if (!checkPciBarRoutes(&hosts->catalog, &host->config)) {
            return FALSE;
        }
    }

    return TRUE;
}

// A device on the last host may have changed state while we checked
// the intervening functions. Sample all pending probes before allowing
// the first write. Each actual probe also rediscovers the capabilities.
static BOOL pendingProbesIdle(const struct PciCatalog* catalog)
{
    for (const struct PciDevice* device = catalog->first; device; device = device->next) {
        const struct PciResources* saved = &device->resources;

        if (device->resources_prepared) {
            continue;
        }

        const struct PciProbe probe = {
            .config = device->config,
            .device = device->info.function.device,
            .device_status = saved->device_status,
            .power_control = saved->power_control,
            .power_state = saved->power_state,
            .msi = saved->msi,
            .msix = saved->msix
        };

        if (hasProbeChecks(&probe) && !probeRequestsIdle(&probe)) {
            return FALSE;
        }
    }

    return TRUE;
}

static BOOL probePendingDevices(struct PciState* state, BOOL candidates)
{
    struct PciCatalog* catalog = &state->hosts.catalog;
    BOOL first = TRUE;

    for (struct PciDevice* device = catalog->first; device; device = device->next) {
        if (device->resources_prepared || canAssignPciBars(device) != candidates) {
            continue;
        }

        // Check all reservations before each nonempty pass. A controller
        // can move or start a request while we size inactive endpoints.
        if (first) {
            if (!pendingProbesIdle(catalog) || !checkPciReservations(catalog)) {
                return FALSE;
            }

            first = FALSE;
        }

        struct PciHost* host = deviceHost(&state->hosts, device);

        if (!prepareAssignedDevice(state->tree_base, host->key, catalog, &device->board) ||
            !checkBarRequirements(state, device)) {
            return FALSE;
        }
    }

    return TRUE;
}

BOOL inspectPciCatalog(struct PciState* state, BOOL* needs_probe)
{
    if (!state || !needs_probe || !state->tree_base || !state->root ||
        !state->interrupt_base || !state->hosts.first) {
        return FALSE;
    }

    for (struct PciHost* host = state->hosts.first; host; host = host->next) {
        if (!readPciMemoryWindow(state->tree_base, host->key, &host->window)) {
            return FALSE;
        }
    }

    // Check every function and route first, so a later unsupported device
    // or missing firmware description cannot trigger earlier BAR probes.
    for (struct PciDevice* device = state->hosts.catalog.first; device; device = device->next) {
        struct PciHost* host = deviceHost(&state->hosts, device);

        if (!host || device->board.owner || !checkCatalogFunction(device) ||
            !prepareDeviceInterrupt(state->tree_base, state->root, host->key, state->interrupt_base,
                &state->hosts.catalog, &device->board)) {
            return FALSE;
        }
    }

    // Validate all hosts before any fallback sizing writes. An assignment
    // on a later bus can invalidate the entire pending catalog.
    for (struct PciHost* host = state->hosts.first; host; host = host->next) {
        if (!prepareFirmwareBars(state->tree_base, host->key, &host->config, &state->hosts.catalog)) {
            return FALSE;
        }
    }

    // A later function without firmware assignments may already report
    // outstanding requests. Check every host before the first sizing write.
    BOOL pending = FALSE;

    for (struct PciDevice* device = state->hosts.catalog.first; device; device = device->next) {
        if (!device->resources_prepared) {
            struct PciHost* host = deviceHost(&state->hosts, device);

            if (!prepareReadOnlyDevice(state->tree_base, host->key, &state->hosts.catalog, &device->board)) {
                return FALSE;
            }

            if (!device->resources_prepared) {
                pending = TRUE;
            }
        }
    }

    if (!checkHostRoutes(&state->hosts)) {
        return FALSE;
    }

    for (struct PciDevice* device = state->hosts.catalog.first; device; device = device->next) {
        if (!checkBarRequirements(state, device)) {
            return FALSE;
        }
    }

    *needs_probe = pending;
    return TRUE;
}

static BOOL prepareCatalog(struct PciState* state)
{
    BOOL needs_probe;

    if (!inspectPciCatalog(state, &needs_probe)) {
        return FALSE;
    }

    // Measure inactive endpoints first. Once their mappings are known,
    // an active device only needs its disabled ROM sized if a memory BAR
    // on the same host still needs placement. Keep the catalog in order.
    if (needs_probe && (!probePendingDevices(state, TRUE) || !probePendingDevices(state, FALSE))) {
        return FALSE;
    }

    for (struct PciDevice* device = state->hosts.catalog.first; device; device = device->next) {
        // The ABI's reserved pointer is opaque; public operations still check
        // catalog membership and never trust a writable caller-owned shadow.
        device->board.reserved = device;
    }

    // A base can fit while the full range crosses a forwarding limit.
    if (needs_probe && !checkHostRoutes(&state->hosts)) {
        return FALSE;
    }

    return assignUnmappedBars(state->exec_base, state->tree_base, &state->hosts);
}

BOOL releasePciState(struct PciState* state)
{
    if (!state || !state->exec_base) {
        return FALSE;
    }

    for (struct PciDevice* device = state->hosts.catalog.first; device; device = device->next) {
        if (device->board.owner) {
            return FALSE;
        }
    }

    struct ExecBase* SysBase = state->exec_base;

    if (!freePciHosts(SysBase, &state->hosts)) {
        return FALSE;
    }

#ifdef __amigaos4__
    struct ExecIFace* exec = (struct ExecIFace*)SysBase->MainInterface;
    if (state->interrupt_base) {
        struct Library* library = state->interrupt_base->Data.LibBase;

        exec->DropInterface((struct Interface*)state->interrupt_base);
        exec->CloseLibrary(library);
    }
#else
    if (state->interrupt_base) {
        CloseLibrary(state->interrupt_base);
    }
#endif

    APTR DeviceTreeBase = state->tree_base;

    if (state->root) {
        DT_CloseKey(state->root);
    }

#ifdef __amigaos4__
    if (DeviceTreeBase) {
        exec->DropInterface(DeviceTreeBase);
    }
#endif

    state->exec_base = NULL;
    state->tree_base = state->root = NULL;
    state->interrupt_base = NULL;

    return TRUE;
}

BOOL initializePciState(struct ExecBase* SysBase, struct PciState* result)
{
    if (!SysBase || !result || result->exec_base || result->tree_base || result->root || result->interrupt_base ||
        result->hosts.first || result->hosts.catalog.first || result->hosts.catalog.last || result->hosts.catalog.count ||
        result->hosts.shared_dma.ranges || result->hosts.shared_dma.count || result->hosts.shared_dma.alignment ||
        result->hosts.shared_dma.allocations) {
        return FALSE;
    }

    struct PciState pending = {.exec_base = SysBase};
    APTR DeviceTreeBase = pending.tree_base = openTree(SysBase);

    if (!DeviceTreeBase) {
        return FALSE;
    }

    pending.root = DT_OpenKey((CONST_STRPTR)"/");

    if (!pending.root) {
        goto failed;
    }

    pending.interrupt_base = openInterrupts(SysBase);
    if (!hasInterruptProvider(pending.interrupt_base)) {
        goto failed;
    }

    APTR cpus = DT_OpenKey((CONST_STRPTR)"/cpus");
    APTR ram = DT_OpenKey((CONST_STRPTR)"/memory");
    BOOL mapped = cpus && ram && discoverPciHosts(SysBase, DeviceTreeBase, pending.root, &pending.hosts) &&
        prepareHostDma(SysBase, DeviceTreeBase, cpus, ram, &pending.hosts);

    if (ram) {
        DT_CloseKey(ram);
    }

    if (cpus) {
        DT_CloseKey(cpus);
    }

    if (!mapped || !prepareCatalog(&pending)) {
        goto failed;
    }

    *result = pending;

    // InitSemaphore embeds pointers to itself. Initialize at its final address,
    // never copy an initialized semaphore from temporary startup storage.
#ifdef __amigaos4__
    struct ExecIFace* exec = (struct ExecIFace*)SysBase->MainInterface;
    exec->InitSemaphore(&result->semaphore);
#else
    InitSemaphore(&result->semaphore);
#endif

    return TRUE;
failed:
    releasePciState(&pending);

    return FALSE;
}
