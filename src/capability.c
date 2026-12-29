/* SPDX-License-Identifier: MPL-2.0 */
#include "capability.h"
#include "probe.h"

static BOOL present(const struct PciConfig* config, ULONG device)
{
    ULONG id;

    return readConfig(config, device, 0, 4, &id) && (id & 65535) != 65535 && (id & 65535) != 1;
}

static BOOL seenHeader(const ULONG* visited, ULONG offset)
{
    unsigned index = offset >> 2;
    return (visited[index >> 5] & (1UL << (index & 31))) != 0;
}

struct Capability {
    UBYTE id, offset, available;
};

enum CapabilityLookup { FIRST_MATCH, UNIQUE_MATCH, CHECK_HANDOFF };

// The public lookup stops at its first match. For sizing, collect all
// requested headers in one walk and reject ambiguous register locations.
static BOOL walkConventional(const struct PciConfig* config, ULONG device,
    struct Capability* wanted, unsigned count, enum CapabilityLookup mode)
{
    ULONG status, header, offset;

    if (!present(config, device) || !readConfig(config, device, 6, 2, &status)) {
        return FALSE;
    }

    if (!(status & 16)) {
        return TRUE;
    }

    if (!readConfig(config, device, 14, 1, &header)) {
        return FALSE;
    }

    header &= 0x7f;

    if (header > 2 || !readConfig(config, device, header == 2 ? 0x14 : 0x34, 1, &offset)) {
        return FALSE;
    }

    unsigned first = header == 2 ? 0x48 : 0x40;
    ULONG visited[2] = {0};

    // Conventional capability pointers reserve their low two bits.
    while ((offset &= 0xfc)) {
        if (offset < first) {
            return FALSE;
        }

        unsigned index = offset >> 2;
        ULONG bit = 1UL << (index & 31);

        if (visited[index >> 5] & bit) {
            return FALSE;
        }

        visited[index >> 5] |= bit;

        ULONG value;

        if (!readConfig(config, device, offset, 2, &value) || (value & 255) == 255) {
            return FALSE;
        }

        for (unsigned i = 0; i < count; ++i) {
            if ((value & 255) != wanted[i].id) {
                continue;
            }

            // The read-only handoff needs every MSI enable bit, never an
            // address to program. A controller can expose multiple headers
            // (e.g. QEMU AMD-Vi). Check each before following its link.
            if (mode == CHECK_HANDOFF && wanted[i].id == 0x05) {
                ULONG message;

                if (!readConfig(config, device, offset, 4, &message) ||
                    (message & 0xffff) != value || (message & 0x10000)) {
                    return FALSE;
                }

                break;
            }

            if (wanted[i].offset) {
                return FALSE;
            }

            wanted[i].offset = offset;
            if (mode == FIRST_MATCH) {
                return TRUE;
            }

            break;
        }

        offset = value >> 8;
    }

    for (unsigned i = 0; i < count; ++i) {
        // The next link can point backwards. Check every visited header
        // before treating configuration bytes as a BAR descriptor.
        ULONG found = wanted[i].offset;
        ULONG end = found;
        if (found) {
            do {
                end += 4;
            } while (end < 256 && !seenHeader(visited, end));
        }

        wanted[i].available = end - found;
    }

    return TRUE;
}

BOOL readCapability(const struct PciConfig* config, ULONG device, UBYTE capability, ULONG* result)
{
    struct Capability entry = {.id = capability};
    if (!result || !walkConventional(config, device, &entry, 1, FIRST_MATCH)) {
        return FALSE;
    }

    *result = entry.offset;
    return TRUE;
}

BOOL readBarCapability(const struct PciConfig* config, ULONG device, UBYTE capability,
    ULONG* result, ULONG* available)
{
    struct Capability entry = {.id = capability};
    if (!result || !available || !walkConventional(config, device, &entry, 1, UNIQUE_MATCH)) {
        return FALSE;
    }

    *result = entry.offset;
    *available = entry.available;
    return TRUE;
}

BOOL readProbeCapabilities(struct PciProbe* function, BOOL handoff)
{
    enum { POWER, EXPRESS, MSI, MSIX, COUNT };
    struct Capability entries[COUNT] = {
        [POWER] = {.id = 0x01}, [EXPRESS] = {.id = 0x10},
        [MSI] = {.id = 0x05}, [MSIX] = {.id = 0x11}
    };

    // Message Control is in the header dword. PMCSR and Device Status
    // must fit before the nearest higher capability header.
    if (!walkConventional(function->config, function->device, entries, COUNT,
            handoff ? CHECK_HANDOFF : UNIQUE_MATCH) ||
        (entries[POWER].offset && entries[POWER].available < 8) ||
        (entries[EXPRESS].offset && entries[EXPRESS].available < 12)) {
        return FALSE;
    }

    function->power_control = entries[POWER].offset ? entries[POWER].offset + 4 : 0;
    function->device_status = entries[EXPRESS].offset ? entries[EXPRESS].offset + 10 : 0;
    function->msi = entries[MSI].offset;
    function->msix = entries[MSIX].offset;
    return TRUE;
}

ULONG findCapability(const struct PciConfig* config, ULONG device, UBYTE capability)
{
    ULONG offset = 0;

    readCapability(config, device, capability, &offset);

    return offset;
}

static BOOL checkBarRange(struct PciResources* resources, unsigned index, ULONG end, BOOL complete)
{
    // A register range cannot start in the upper half of a wide BAR.
    for (unsigned i = 0; i < index; ++i) {
        if ((resources->bars[i].config & 7) == 4) {
            ++i;
            if (i == index) {
                return FALSE;
            }
        }
    }

    struct PciBar* bar = &resources->bars[index];

    if (complete || bar->mask || (resources->resizable & (1U << index))) {
        return end <= bar->size;
    }

    // Only the minimum naturally aligned extent is known. In particular,
    // a port offset says nothing about the I/O decoder's address width.
    ULONG minimum = bar->config & 1 ? 4 : 16;
    while (minimum < end) {
        minimum += minimum;
    }

    if ((bar->address & (minimum - 1)) || ((bar->config & 7) == 2 && minimum > 0x100000)) {
        return FALSE;
    }

    if (bar->size < minimum) {
        bar->size = minimum;
    }

    return TRUE;
}

BOOL checkXhciBar(struct PciResources* resources, BOOL complete)
{
    // xHCI 1.2 sections 5.2.1, 5.3.3 and 5.4.8. The first port starts
    // at BAR0 + CAPLENGTH + 0x400. Even without reading CAPLENGTH this
    // requires at least a 2 KiB BAR, independent of MSI-X support.
    if (!resources || resources->count != 6 || (resources->bars[0].config & 3)) {
        return FALSE;
    }

    return checkBarRange(resources, 0, 0x800, complete);
}

// AHCI 1.3.1 sections 2.4 and 10.14. Both the BAR selector and the
// offset are in dwords. Never access the index or data register here.
BOOL checkSataBar(const struct PciConfig* config, ULONG device, struct PciResources* resources, BOOL complete)
{
    ULONG offset, available, revision, location;

    // AHCI 1.3.1 sections 2.1.11 and 3. BAR5 is non-prefetchable
    // 32-bit memory. Allow space for the global registers and at least
    // one port. Only the driver can check the implemented port bitmap.
    if (!resources || resources->count != 6 || (resources->bars[5].config & 15) ||
        !checkBarRange(resources, 5, 0x180, complete)) {
        return FALSE;
    }

    if (!readBarCapability(config, device, 0x12, &offset, &available)) {
        return FALSE;
    }

    if (!offset) {
        return TRUE;
    }

    if (available < 8 || !readConfig(config, device, offset + 2, 1, &revision) || revision != 0x10 ||
        !readConfig(config, device, offset + 4, 4, &location) || location == 0xffffffff) {
        return FALSE;
    }

    unsigned selector = location & 15;

    if (selector == 15) {
        // The pair follows the capability in configuration space.
        return available >= 16;
    }

    if (selector < 4 || selector > 9) {
        return FALSE;
    }

    ULONG end = ((location >> 4) & 0xfffff) * 4 + 8;

    return checkBarRange(resources, selector - 4, end, complete);
}

struct ExtendedCapability {
    UWORD id, offset;
};

// Public lookups stop at the first match. For sizing and handoff, check
// the whole chain before interpreting any capability-specific registers.
static BOOL walkExtended(const struct PciConfig* config, ULONG device,
    struct ExtendedCapability* wanted, unsigned count, ULONG* visited, BOOL unique)
{
    if (!present(config, device)) {
        return FALSE;
    }

    ULONG offset = 0x100;

    while (offset) {
        if (offset < 0x100 || offset > 0xffc || (offset & 3) || seenHeader(visited, offset)) {
            return FALSE;
        }

        unsigned index = offset >> 2;
        visited[index >> 5] |= 1UL << (index & 31);

        ULONG value;

        if (!readConfig(config, device, offset, 4, &value)) {
            return FALSE;
        }

        if (!value || value == 0xffffffff) {
            if (unique && (value || offset != 0x100)) {
                return FALSE;
            }

            break;
        }

        for (unsigned i = 0; i < count; ++i) {
            if ((value & 65535) != wanted[i].id) {
                continue;
            }
            if (unique && (wanted[i].offset || ((value >> 16) & 15) != 1)) {
                return FALSE;
            }

            wanted[i].offset = offset;
            if (!unique) {
                return TRUE;
            }
            break;
        }

        offset = value >> 20;
    }

    return TRUE;
}

BOOL readExtCapability(const struct PciConfig* config, ULONG device, UWORD capability, ULONG* result)
{
    ULONG visited[32] = {0};
    struct ExtendedCapability entry = {.id = capability};
    if (!result || !walkExtended(config, device, &entry, 1, visited, FALSE)) {
        return FALSE;
    }

    *result = entry.offset;
    return TRUE;
}

// PCI Express 4.0 sections 7.8.8 and 10.5.1-2. Leave any translation
// services inherited from firmware untouched. A disabled PRI can still
// have outstanding page requests until its Stopped bit is set.
BOOL checkTranslationServices(const struct PciConfig* config, ULONG device)
{
    enum { ATS, PRI, PASID, COUNT };
    struct ExtendedCapability entries[COUNT] = {
        [ATS] = {.id = 0x0f}, [PRI] = {.id = 0x13}, [PASID] = {.id = 0x1b}
    };
    ULONG visited[32] = {0};
    if (!walkExtended(config, device, entries, COUNT, visited, TRUE)) {
        return FALSE;
    }

    for (unsigned i = 0; i < COUNT; ++i) {
        ULONG offset = entries[i].offset;
        if (!offset) {
            continue;
        }

        unsigned bytes = i == PRI ? 16 : 8;
        if (offset > 4096 - bytes) {
            return FALSE;
        }
        for (unsigned j = 4; j < bytes; j += 4) {
            if (seenHeader(visited, offset + j)) {
                return FALSE;
            }
        }

        ULONG value;
        if (!readConfig(config, device, offset + 4, 4, &value)) {
            return FALSE;
        }
        if (i == PRI) {
            ULONG status = value >> 16;
            if ((value & 3) || status == 0xffff || !(status & 0x100)) {
                return FALSE;
            }
        } else {
            ULONG control = value >> 16;
            if (control & (i == ATS ? 0x8000 : 1)) {
                return FALSE;
            }
        }
    }
    return TRUE;
}

BOOL readBarSizes(const struct PciConfig* config, ULONG device, UBYTE shifts[6])
{
    for (unsigned i = 0; i < 6; ++i) {
        shifts[i] = 0;
    }

    // Conventional PCI devices can mirror the first 256 bytes at 0x100.
    ULONG express;
    if (!readCapability(config, device, 0x10, &express)) {
        return FALSE;
    }
    if (!express) {
        return TRUE;
    }

    ULONG visited[32] = {0};
    struct ExtendedCapability entry = {.id = 0x15};
    if (!walkExtended(config, device, &entry, 1, visited, TRUE)) {
        return FALSE;
    }
    ULONG offset = entry.offset;
    if (!offset) {
        return TRUE;
    }

    // PCI Express Resizable BAR capability. Only the first control word
    // gives the entry count. Use the selected size, never the maximum.
    unsigned count = 0;
    offset += 4;
    do {
        ULONG supported, control;

        if (offset > 0xff8 || seenHeader(visited, offset) || seenHeader(visited, offset + 4) ||
            !readConfig(config, device, offset, 4, &supported) ||
            !readConfig(config, device, offset + 4, 4, &control)) {
            return FALSE;
        }

        if (!count) {
            count = (control >> 5) & 7;
            if (!count || count > 6) {
                return FALSE;
            }
        }

        unsigned index = control & 7;
        unsigned size = (control >> 8) & 63;
        if (index >= 6 || shifts[index] || size >= 28 || !(supported & (1UL << (size + 4)))) {
            return FALSE;
        }

        shifts[index] = 20 + size;
        offset += 8;
    } while (--count);

    return TRUE;
}

ULONG findExtCapability(const struct PciConfig* config, ULONG device, UWORD capability)
{
    ULONG offset = 0;

    readExtCapability(config, device, capability, &offset);

    return offset;
}
