/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "host.h"
#include <exec/semaphores.h>

// One state object for the primary library and its compatibility alias.
// The Resident owns publication/open counts; no library is registered here.
struct PciState {
    struct ExecBase* exec_base;
    APTR tree_base, root;
    PciInterruptProvider* interrupt_base;
    struct SignalSemaphore semaphore;
    struct PciHosts hosts;
};

// Inspect a fresh, unpublished discoverPciHosts catalog once. Resolve routes
// and firmware mappings without sizing writes, BAR placement or DMA setup.
// Only resources_prepared devices have complete BAR data. Recheck live
// reservations before using it. Success does not grant ownership or DMA.
// Discard the private state on failure. needs_probe is set only on success.
BOOL inspectPciCatalog(struct PciState* state, BOOL* needs_probe);

// Initialize unpublished state before PCI clients run. Firmware-assigned
// BAR consumers must be excluded; bus mastering is preserved throughout.
// Resolve dependencies, ranges and IRQ descriptions before any BAR probes.
// Publish only after every function is prepared. Failure releases software
// ownership and preserves the caller's zeroed result; failed BAR restoration
// can leave that device's decoding disabled, as documented by its probe.
BOOL initializePciState(struct ExecBase* exec_base, struct PciState* result);

// The caller excludes all vector calls and holds the shared library lock.
// Refuse before releasing any dependency if board ownership, DMA buffers or
// interrupt ownership remain. Open counts/alias removal belong to the Resident.
// Preserve the semaphore so a successful caller can release its lock normally.
BOOL releasePciState(struct PciState* state);
