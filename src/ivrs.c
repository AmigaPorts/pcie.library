/* SPDX-License-Identifier: MPL-2.0 */
#include "ivrs.h"
#include "host.h"
#include "capability.h"

// AMD 48882. ACPI structures are little endian and can be unaligned.
static ULONG word(const UBYTE* p)
{
    return p[0] | (ULONG)p[1] << 8;
}

static ULONG dword(const UBYTE* p)
{
    return word(p) | word(p + 2) << 16;
}

static uint64_t address(const UBYTE* p)
{
    return dword(p) | (uint64_t)dword(p + 4) << 32;
}

// Validate the variable-length tail before trusting the next structure.
// This checks framing only. Routing and aliases require a separate pass.
static BOOL validEntries(UBYTE type, const UBYTE* p, ULONG remaining)
{
    BOOL hid = FALSE;
    while (remaining) {
        ULONG bytes;
        if (*p == 0xf0 && type == 0x40 && remaining >= 22) {
            hid = TRUE;
            bytes = 22 + p[21];
        } else {
            if (hid || *p >= 0x80 || *p == 4) {
                return FALSE;
            }
            bytes = *p < 0x40 ? 4 : 8;
            if (*p == 3 || *p == 0x43 || *p == 0x47) {
                if (remaining < bytes + 4 || p[bytes] != 4 || word(p + bytes + 1) < word(p + 1)) {
                    return FALSE;
                }
                bytes += 4;
            }
        }

        if (bytes > remaining) {
            return FALSE;
        }
        remaining -= bytes;
        p += bytes;
    }
    return TRUE;
}

static BOOL validMemory(const UBYTE* p, ULONG length)
{
    if (length != 32 || (p[0] == 0x22 && word(p + 4) > word(p + 6)) ||
        (p[1] & ~15U) || p[1] == 1) {
        return FALSE;
    }

    uint64_t first = address(p + 16);
    uint64_t bytes = address(p + 24);

    return bytes && bytes - 1 <= UINT64_MAX - first &&
        (!p[1] || first + (bytes - 1) < (UINT64_MAX & ~UINT64_C(4095)));
}

static BOOL matchesController(const struct PciHosts* hosts, const struct IvrsWindow* window)
{
    const struct PciDevice* device = hosts->catalog.first;
    while (device && device->info.function.device != window->device) {
        device = device->next;
    }
    if (!device || !checkCatalogFunction(device)) {
        return FALSE;
    }

    // Follow the conventional list. The IVHD offset must identify the
    // Secure Device capability, with room for both base register halves.
    const struct PciConfig* config = device->config;
    ULONG slot = window->device;
    ULONG offset, available, header, low, high;

    if (!readBarCapability(config, slot, 0x0f, &offset, &available) ||
        offset != window->capability || available < 12 ||
        !readConfig(config, slot, offset, 4, &header) || (header & 0x700ff) != 0x3000f ||
        !readConfig(config, slot, offset + 4, 4, &low) ||
        !readConfig(config, slot, offset + 8, 4, &high)) {
        return FALSE;
    }

    // Enable is independent of the address. Never change it or infer
    // translation state from it.
    return ((uint64_t)high << 32 | (low & ~1U)) == window->physical && checkCatalogFunction(device);
}

static BOOL matchWindow(const UBYTE* entry, struct IvrsWindow* windows, ULONG index, ULONG record)
{
    struct IvrsWindow* window = &windows[index];
    ULONG counters = entry[0] == 0x10 ? (dword(entry + 20) >> 13) & 0x3ff : dword(entry + 24) & (1U << 9);
    ULONG bytes = counters ? 512 * 1024 : 16 * 1024;
    uint64_t physical = address(entry + 8);

    if (word(entry + 16) || window->record != record || window->size != bytes ||
        !physical || (physical & (bytes - 1)) || physical > UINT64_MAX - bytes ||
        !window->base || (window->base & 4095) || bytes - 1 > UINT32_MAX - window->base) {
        return FALSE;
    }

    window->physical = physical;
    window->type = entry[0];
    window->device = word(entry + 4);
    window->capability = word(entry + 6);

    for (ULONG i = 0; i < index; ++i) {
        const struct IvrsWindow* other = windows + i;

        if (window->device == other->device) {
            // Different formats may advertise different extents.
            if (other->type == window->type || other->capability != window->capability ||
                other->physical != physical || other->base != window->base) {
                return FALSE;
            }
        } else if ((physical < other->physical + other->size && other->physical < physical + bytes) ||
            (window->base < (uint64_t)other->base + other->size &&
                other->base < (uint64_t)window->base + bytes)) {
            return FALSE;
        }
    }

    return TRUE;
}

BOOL matchIvrsWindows(const struct PciHosts* hosts, const UBYTE* data, ULONG size,
    struct IvrsWindow* windows, ULONG count)
{
    if (!hosts || !data || !windows || !count || size < 48 ||
        dword(data) != UINT32_C(0x53525649) || dword(data + 4) != size) {
        return FALSE;
    }

    UBYTE sum = 0;
    for (ULONG i = 0; i < size; ++i) {
        sum += data[i];
    }
    if (sum) {
        return FALSE;
    }

    ULONG unit = 0, record = 0;
    for (ULONG offset = 48; offset < size; ++record) {
        if (size - offset < 4) {
            return FALSE;
        }
        const UBYTE* entry = data + offset;
        ULONG length = word(entry + 2);
        if (length < 4 || length > size - offset) {
            return FALSE;
        }
        offset += length;

        if (entry[0] >= 0x20 && entry[0] <= 0x22) {
            if (!unit || !validMemory(entry, length)) {
                return FALSE;
            }
            continue;
        }

        ULONG fixed = entry[0] == 0x10 ? 24 : 40;
        if ((entry[0] != 0x10 && entry[0] != 0x11 && entry[0] != 0x40) ||
            length < fixed || unit >= count ||
            !validEntries(entry[0], entry + fixed, length - fixed) ||
            !matchWindow(entry, windows, unit, record)) {
            return FALSE;
        }
        ++unit;
    }

    if (unit != count) {
        return FALSE;
    }

    for (ULONG i = 0; i < count; ++i) {
        if (!matchesController(hosts, windows + i)) {
            return FALSE;
        }
    }
    return TRUE;
}
