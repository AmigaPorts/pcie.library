/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "dma.h"

APTR claimDmaPages(struct ExecBase* sys, const struct PciDmaMemory* memory, ULONG size, ULONG* physical);

// Translate only live allocations, including interior pointers but excluding
// cache-line padding. The caller holds the PCI library semaphore.
BOOL dmaPhysicalAddress(const struct PciDmaMemory* memory, ULONG logical, ULONG* physical);
BOOL dmaVirtualAddress(const struct PciDmaMemory* memory, ULONG physical, ULONG* logical);
