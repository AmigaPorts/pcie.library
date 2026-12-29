/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/types.h>
#include <stdint.h>

struct DmaInventory {
    APTR acpi;
    APTR dmar, ivrs;
};

// Inspect the whole namespace. DMAR and IVRS require separate validation
// and never permit direct DMA. Mixed or unsupported remappers fail.
BOOL readDmaInventory(APTR tree_base, APTR bridge, struct DmaInventory* result);

// Check for remapping before interpreting either source of fixed DMA windows.
// An explicit dma-ranges property can be used without an ACPI namespace.
BOOL checkDirectDma(APTR tree_base, APTR bridge, APTR* namespace_key);

// Enumerate fixed bus-to-CPU windows from the checked ACPI namespace.
// The sink receives inclusive CPU endpoints and the corresponding PCI start.
// No MMIO, AML execution, allocation, tree edits or IOMMU programming. Failure
// may follow sink calls: callers must keep their output private until success.
BOOL collectAcpiDma(APTR tree_base, APTR bridge, APTR acpi,
    BOOL (*sink)(APTR, uint64_t, uint64_t, uint64_t), APTR context);
