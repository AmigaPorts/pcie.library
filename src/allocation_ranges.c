/* SPDX-License-Identifier: MPL-2.0 */
#include "allocation.h"

#include "devicetree_address.h"
#include "pci_memory.h"
#include "tree_client.h"

static uint64_t little(const UBYTE* data, unsigned width)
{
    uint64_t value = 0;

    while (width) {
        value = value << 8 | data[--width];
    }

    return value;
}

static BOOL addRange(struct PciAllocation* pool, BOOL producer, uint64_t first, uint64_t last, uint64_t offset)
{
    if (last < first || offset > UINT64_MAX - last) {
        return FALSE;
    }

    struct ExecBase* SysBase = pool->exec;
    struct PciExtent* range = allocatePciData(SysBase, sizeof(*range), FALSE);

    if (!range) {
        return FALSE;
    }

    struct PciExtent** list = producer ? &pool->producers : &pool->reserved;

    *range = (struct PciExtent){*list, first, last, offset};
    *list = range;

    return TRUE;
}

// Retain PCI addresses and the host translation for bridge windows. Consumer
// addresses belong to system memory. A nonzero translation on a non-root
// producer needs a separate address domain; skip allocation on that topology.
static BOOL memoryDescriptor(struct PciAllocation* pool, BOOL host, UBYTE tag, const UBYTE* p, ULONG length)
{
    uint64_t first, last, size, offset = 0;
    BOOL producer = FALSE;

    if (tag == 0x86) {
        if (length != 9) {
            return FALSE;
        }

        first = little(p + 1, 4);
        size = little(p + 5, 4);
        last = first;
    } else if (tag == 0x81 || tag == 0x85) {
        unsigned width = tag == 0x81 ? 2 : 4;
        unsigned shift = width == 2 ? 8 : 0;

        if (length != 1 + width * 4) {
            return FALSE;
        }

        first = little(p + 1, width) << shift;
        last = little(p + 1 + width, width) << shift;
        size = little(p + 1 + width * 3, width) << shift;
    } else {
        unsigned width = tag == 0x88 ? 2 : tag == 0x87 ? 4 : 8;
        unsigned fields = tag == 0x8b ? 5 : 3;

        if (length < fields + 5 * width) {
            return FALSE;
        }

        if (p[0] != 0) {
            return TRUE;
        }

        if (length != fields + (tag == 0x8b ? 6 : 5) * width ||
            (tag == 0x8b && (p[3] != 1 || p[4]))) {
            return FALSE;
        }

        first = little(p + fields + width, width);
        last = little(p + fields + 2 * width, width);
        offset = little(p + fields + 3 * width, width);
        size = little(p + fields + 4 * width, width);

        if (!size) {
            return TRUE;
        }

        if (last < first || offset > UINT64_MAX - last || (!host && offset)) {
            return FALSE;
        }

        if (host && !(p[1] & 1)) {
            // Fixed, positive-decoded, writable MMIO, excluding I/O translation,
            // ACPI/NVS/reserved memory, legacy ROM areas and subtractive windows.
            if (p[1] != 0x0c || (p[2] & 0x39) != 1 || size - 1 != last - first) {
                return TRUE;
            }

            producer = TRUE;
        }

        return addRange(pool, producer, first, last, offset);
    }

    return !size || (last >= first && size - 1 <= UINT64_MAX - last &&
        addRange(pool, FALSE, first, last + size - 1, 0));
}

static BOOL collectResources(struct PciAllocation* pool, APTR DeviceTreeBase, APTR key, BOOL host)
{
    if (DT_FindProperty(key, (CONST_STRPTR)"acpi,crs-error")) {
        return FALSE;
    }

    APTR property = DT_FindProperty(key, (CONST_STRPTR)"acpi,crs");

    if (!property) {
        return TRUE;
    }

    const UBYTE* data = DT_GetPropValue(property);
    ULONG length = DT_GetPropLen(property);

    if (!data) {
        return FALSE;
    }

    for (ULONG offset = 0; offset < length;) {
        UBYTE tag = data[offset++];
        ULONG size = tag & 7;

        if (tag & 0x80) {
            if (length - offset < 2) {
                return FALSE;
            }

            size = little(data + offset, 2);
            offset += 2;
        }

        if (size > length - offset) {
            return FALSE;
        }

        if (tag == 0x79) {
            if (length - offset != 1) {
                return FALSE;
            }

            if (data[offset]) {
                UBYTE sum = 0;

                for (ULONG i = 0; i < length; ++i) {
                    sum += data[i];
                }

                return !sum;
            }

            return TRUE;
        }

        if ((tag & 0xf8) == 0x30 || (tag & 0xf8) == 0x38) {
            return FALSE;
        }

        if ((tag == 0x81 || tag == 0x85 || tag == 0x86 || tag == 0x87 ||
            tag == 0x88 || tag == 0x8a || tag == 0x8b) &&
            !memoryDescriptor(pool, host, tag, data + offset, size)) {
            return FALSE;
        }

        offset += size;
    }

    return FALSE;
}

BOOL readAllocationRanges(struct PciAllocation* pool, APTR DeviceTreeBase, APTR bridge)
{
    APTR acpi, host = findAcpiPciRoot(DeviceTreeBase, bridge, &acpi);

    if (!host) {
        return FALSE;
    }

    APTR key = NULL;

    while ((key = dtFindCompatible(DeviceTreeBase, acpi, key, "acpi,device"))) {
        if (!DT_FindProperty(key, (CONST_STRPTR)"acpi,alias") &&
            !collectResources(pool, DeviceTreeBase, key, key == host)) {
            return FALSE;
        }
    }

    return pool->producers != NULL;
}

void freeAllocationRanges(struct PciAllocation* pool)
{
    struct ExecBase* SysBase = pool->exec;
    struct PciExtent** lists[] = {&pool->producers, &pool->reserved};

    for (unsigned i = 0; i < 2; ++i) {
        while (*lists[i]) {
            struct PciExtent* entry = *lists[i];

            *lists[i] = entry->next;
            freePciData(SysBase, entry, sizeof(*entry));
        }
    }
}
