/* SPDX-License-Identifier: MPL-2.0 */
#include "ivrs.h"
#include "host.h"
#include "capability.h"
#include "pci_memory.h"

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

// A start entry and its inclusive end form one item. Both the framing
// check and the requester lookup must advance past the same bytes.
static ULONG entrySize(UBYTE type, const UBYTE* p, ULONG remaining)
{
    if (*p == 0xf0 && type == 0x40 && remaining >= 22) {
        ULONG bytes = 22 + p[21];
        return bytes <= remaining ? bytes : 0;
    }

    ULONG bytes = *p < 0x40 ? 4 : 8;
    if (*p >= 0x80 || *p == 4 || remaining < bytes) {
        return 0;
    }
    if (*p == 3 || *p == 0x43 || *p == 0x47) {
        if (remaining < bytes + 4 || p[bytes] != 4 || word(p + bytes + 1) < word(p + 1)) {
            return 0;
        }
        bytes += 4;
    }
    return bytes;
}

static BOOL validEntries(UBYTE type, const UBYTE* p, ULONG remaining)
{
    BOOL hid = FALSE;
    while (remaining) {
        ULONG bytes = entrySize(type, p, remaining);
        if (!bytes || (hid && *p != 0xf0)) {
            return FALSE;
        }
        hid = *p == 0xf0;
        remaining -= bytes;
        p += bytes;
    }
    return TRUE;
}

static BOOL validMemory(const UBYTE* p, ULONG length)
{
    if (length != 32 || (p[0] == 0x22 && word(p + 4) > word(p + 6)) ||
        (p[1] & ~15U) || p[1] == IVRS_UNITY || address(p + 8)) {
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
            struct IvrsWindow* owner = windows + unit - 1;
            if (!owner->memory_count) {
                owner->memory = entry;
            }
            ++owner->memory_count;
            continue;
        }

        ULONG fixed = entry[0] == 0x10 ? 24 : 40;
        if ((entry[0] != 0x10 && entry[0] != 0x11 && entry[0] != 0x40) ||
            length < fixed || unit >= count ||
            !validEntries(entry[0], entry + fixed, length - fixed) ||
            !matchWindow(entry, windows, unit, record)) {
            return FALSE;
        }
        windows[unit].entries = entry + fixed;
        windows[unit].length = length - fixed;
        windows[unit].memory = NULL;
        windows[unit].memory_count = 0;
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

// AMD 48882, IVHD device entries. Special interrupt sources and named
// ACPI devices cannot supply a missing PCI function's coverage.
struct IvrsMatch {
    const struct IvrsWindow* window;
    UWORD requester;
    struct IvrsSetting setting;
    BOOL alias;
};

static BOOL matchFunction(const struct IvrsWindow* window, UWORD device, struct IvrsMatch* match)
{
    if (!window->entries) {
        return FALSE;
    }

    for (ULONG offset = 0; offset < window->length;) {
        const UBYTE* p = window->entries + offset;
        ULONG bytes = entrySize(window->type, p, window->length - offset);
        if (!bytes) {
            return FALSE;
        }
        offset += bytes;

        BOOL alias = FALSE, ats_disabled = FALSE;
        ULONG first = word(p + 1), last = first;
        switch (*p) {
            case 0:
            case 0x40:
            case 0x48:
            case 0xf0:
                continue;

            case 1:
                first = 0;
                last = UINT16_MAX;
                break;

            case 2:
            case 3:
                break;

            case 0x42:
            case 0x43:
                if (p[4] || p[7]) {
                    return FALSE;
                }
                alias = TRUE;
                break;

            case 0x46:
            case 0x47:
                if (dword(p + 4) & 0x7fffffff) {
                    return FALSE;
                }
                ats_disabled = p[7] != 0;
                break;

            default:
                return FALSE;
        }

        if (*p == 3 || *p == 0x43 || *p == 0x47) {
            last = word(p + bytes - 3);
        }
        if (device < first || device > last) {
            continue;
        }
        if (match->window) {
            return FALSE;
        }

        match->window = window;
        match->requester = alias ? word(p + 5) : device;
        match->alias = alias;
        match->setting = (struct IvrsSetting){p[3], ats_disabled};
    }
    return TRUE;
}

// Require one controller and identical PCI routing in all its descriptions.
// Do not fill holes in one IVHD with entries from another format.
static BOOL lookupFunction(const struct IvrsInventory* inventory, UWORD device, struct IvrsMatch* result)
{
    struct IvrsMatch found = {0};
    ULONG matches = 0;
    for (ULONG i = 0; i < inventory->count; ++i) {
        struct IvrsMatch item = {0};
        if (!matchFunction(inventory->windows + i, device, &item)) {
            return FALSE;
        }
        if (!item.window) {
            continue;
        }

        if (found.window && (item.window->device != found.window->device ||
            item.requester != found.requester || item.alias != found.alias ||
            item.setting.flags != found.setting.flags || item.setting.ats_disabled != found.setting.ats_disabled)) {
            return FALSE;
        }
        if (!found.window || item.window->type > found.window->type) {
            found = item;
        }
        ++matches;
    }

    if (!found.window) {
        return FALSE;
    }
    ULONG descriptions = 0;
    for (ULONG i = 0; i < inventory->count; ++i) {
        if (inventory->windows[i].device == found.window->device) {
            ++descriptions;
        }
    }
    if (matches != descriptions) {
        return FALSE;
    }

    *result = found;
    return TRUE;
}

// An IVMD may name the requester itself or any device issuing requests
// under its ID. Include holes in alias ranges even on a sparsely populated
// bus. Special and named sources already use their supplied requester ID.
static BOOL coversRequester(const struct IvrsWindow* window, UWORD requester, UWORD first, UWORD last)
{
    if (first <= requester && requester <= last) {
        return TRUE;
    }

    for (ULONG offset = 0; offset < window->length;) {
        const UBYTE* p = window->entries + offset;
        ULONG bytes = entrySize(window->type, p, window->length - offset);
        if (!bytes) {
            return FALSE;
        }
        offset += bytes;

        if ((*p == 0x42 || *p == 0x43) && word(p + 5) == requester) {
            ULONG start = word(p + 1);
            ULONG end = *p == 0x42 ? start : word(p + 9);
            if (start <= last && first <= end) {
                return TRUE;
            }
        }
    }
    return FALSE;
}

// Keep firmware scopes separate even when two devices share a requester.
// Incompatible requirements within one 4 KiB page cannot be implemented
// independently. Never combine permissions to make a conflict disappear.
static BOOL addMemory(struct ExecBase* SysBase, struct IvrsMemory** link, const struct IvrsMemory* rule)
{
    for (struct IvrsMemory* item = *link; item; item = item->next) {
        if ((item->first >> 12) > (rule->last >> 12)) {
            break;
        }
        if ((item->last >> 12) >= (rule->first >> 12) && item->flags != rule->flags) {
            return FALSE;
        }
        if (item->first == rule->first && item->last == rule->last &&
            item->first_device == rule->first_device && item->last_device == rule->last_device) {
            return TRUE;
        }
        if (item->first <= rule->first) {
            link = &item->next;
        }
    }

    struct IvrsMemory* item = allocatePciData(SysBase, sizeof(*item), FALSE);
    if (!item) {
        return FALSE;
    }
    *item = *rule;
    item->next = *link;
    *link = item;
    return TRUE;
}

static BOOL planMemory(struct ExecBase* SysBase, const struct IvrsInventory* inventory, struct IvrsPlan* plan)
{
    for (ULONG i = 0; i < inventory->count; ++i) {
        const struct IvrsWindow* window = inventory->windows + i;
        const UBYTE* p = window->memory;
        if (window->memory_count && !p) {
            return FALSE;
        }
        for (ULONG j = 0; j < window->memory_count; ++j, p += 32) {
            if (p[0] < 0x20 || p[0] > 0x22 || !validMemory(p, word(p + 2))) {
                return FALSE;
            }
            struct IvrsMemory rule = {0};
            rule.first = address(p + 16);
            rule.last = rule.first + (address(p + 24) - 1);
            rule.flags = (p[1] & IVRS_EXCLUSION) ? IVRS_EXCLUSION : p[1];
            rule.first_device = p[0] == 0x20 ? 0 : word(p + 4);
            rule.last_device = p[0] == 0x20 ? UINT16_MAX : p[0] == 0x21 ? rule.first_device : word(p + 6);

            for (ULONG k = 0; k < plan->count; ++k) {
                struct IvrsRoute* route = plan->routes + k;
                if (route != route->first || window->device != route->window->device) {
                    continue;
                }
                if (coversRequester(window, route->requester, rule.first_device, rule.last_device) &&
                    !addMemory(SysBase, &route->memory, &rule)) {
                    return FALSE;
                }
            }
        }
    }
    return TRUE;
}

void freeIvrsPlan(struct ExecBase* SysBase, struct IvrsPlan* plan)
{
    if (plan->routes) {
        for (ULONG i = 0; i < plan->count; ++i) {
            struct IvrsMemory* item = plan->routes[i].memory;
            while (item) {
                struct IvrsMemory* next = item->next;
                freePciData(SysBase, item, sizeof(*item));
                item = next;
            }
        }
        freePciData(SysBase, plan->routes, plan->count * sizeof(*plan->routes));
        *plan = (struct IvrsPlan){0};
    }
}

BOOL planIvrsCatalog(struct ExecBase* SysBase, const struct PciHosts* hosts,
    const struct IvrsInventory* inventory, struct IvrsPlan* result)
{
    if (!SysBase || !hosts || !hosts->first || !hosts->catalog.count ||
        hosts->catalog.count > UINT32_MAX / sizeof(struct IvrsRoute) ||
        !inventory || !inventory->windows || !inventory->count || !result || result->routes || result->count) {
        return FALSE;
    }

    struct IvrsPlan pending = {.count = hosts->catalog.count};
    pending.routes = allocatePciData(SysBase, pending.count * sizeof(*pending.routes), TRUE);
    if (!pending.routes) {
        return FALSE;
    }

    const struct PciDevice* device = hosts->catalog.first;
    ULONG count = 0;
    for (const struct PciHost* host = hosts->first; host; host = host->next) {
        ULONG cursor = (ULONG)host->config.first_bus << 8;
        while (device && device->config == &host->config) {
            ULONG slot = device->info.function.device;
            struct IvrsMatch function;
            if (count >= pending.count || slot < cursor || (slot >> 8) > host->config.last_bus ||
                !lookupFunction(inventory, slot, &function)) {
                goto failed;
            }
            cursor = slot + 1;

            // An alias target may be absent from the enumerated catalog.
            // It must have a direct entry on this same IOMMU.
            struct IvrsMatch source = function;
            if (function.alias && (!lookupFunction(inventory, function.requester, &source) ||
                source.alias || source.window != function.window)) {
                goto failed;
            }

            struct IvrsRoute* route = pending.routes + count;
            *route = (struct IvrsRoute){device, function.window, route, function.requester,
                function.setting, source.setting, NULL};

            for (ULONG i = 0; i < count; ++i) {
                const struct IvrsRoute* prior = pending.routes + i;
                if (prior->device->info.function.device == slot) {
                    goto failed;
                }
                if (prior->requester == route->requester) {
                    route->first = prior->first;
                }
            }

            ++count;
            device = device->next;
        }
    }

    if (device || count != pending.count || pending.routes[count - 1].device != hosts->catalog.last) {
        goto failed;
    }

    if (!planMemory(SysBase, inventory, &pending)) {
        goto failed;
    }

    *result = pending;
    return TRUE;
failed:
    freeIvrsPlan(SysBase, &pending);
    return FALSE;
}
