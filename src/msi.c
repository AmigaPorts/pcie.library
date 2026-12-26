/* SPDX-License-Identifier: MPL-2.0 */
#include "msi.h"

BOOL readMsiCapability(const struct PciConfig* config, ULONG device, struct PciMsi* result)
{
    struct PciMsi value = {0};

    if (!result || !readCapability(config, device, 5, &value.offset)) {
        return FALSE;
    }

    if (value.offset) {
        ULONG control, low, high = 0, data;

        if (!readConfig(config, device, value.offset + 2, 2, &control)) {
            return FALSE;
        }

        unsigned supported = (control >> 1) & 7;
        unsigned enabled = (control >> 4) & 7;

        if (supported > 5 || enabled > supported) {
            return FALSE;
        }

        BOOL wide = (control & 0x80) != 0;
        BOOL masking = (control & 0x100) != 0;
        unsigned length = masking ? (wide ? 24 : 20) : (wide ? 14 : 10);

        if (value.offset > 256 - length) {
            return FALSE;
        }

        value.control = control;
        value.vectors = 1UL << supported;
        value.data_offset = value.offset + (wide ? 12 : 8);

        if (!readConfig(config, device, value.offset + 4, 4, &low) ||
            (wide && !readConfig(config, device, value.offset + 8, 4, &high)) ||
            !readConfig(config, device, value.data_offset, 2, &data)) {
            return FALSE;
        }

        value.address = ((uint64_t)high << 32) | low;
        value.data = data;

        if (masking) {
            value.mask_offset = value.data_offset + 4;
            value.pending_offset = value.mask_offset + 4;

            if (!readConfig(config, device, value.mask_offset, 4, &value.mask) ||
                !readConfig(config, device, value.pending_offset, 4, &value.pending)) {
                return FALSE;
            }
        }
    }

    *result = value;

    return TRUE;
}

BOOL readMsixCapability(const struct PciConfig* config, ULONG device, struct PciMsix* result)
{
    struct PciMsix value = {0};
    ULONG available;

    if (!result || !readBarCapability(config, device, 0x11, &value.offset, &available)) {
        return FALSE;
    }

    if (value.offset) {
        ULONG control, table, pending;

        if (available < 12 || !readConfig(config, device, value.offset + 2, 2, &control) ||
            !readConfig(config, device, value.offset + 4, 4, &table) ||
            !readConfig(config, device, value.offset + 8, 4, &pending)) {
            return FALSE;
        }

        value.control = control;
        value.vectors = (control & 0x7ff) + 1;
        value.table_bar = table & 7;
        value.pending_bar = pending & 7;

        if (value.table_bar > 5 || value.pending_bar > 5) {
            return FALSE;
        }

        value.table_offset = table & ~7UL;
        value.pending_offset = pending & ~7UL;
    }

    *result = value;

    return TRUE;
}

static BOOL tableBar(const struct PciResources* resources, unsigned index)
{
    if (index >= resources->count || (resources->bars[index].config & 1)) {
        return FALSE;
    }

    // Walk complete BARs so a BIR cannot select the upper DWORD of a 64-bit BAR.
    for (unsigned i = 0; i < index; ++i) {
        if (!(resources->bars[i].config & 1) && (resources->bars[i].config & 6) == 4) {
            if (++i == index) {
                return FALSE;
            }
        }
    }

    return TRUE;
}

static BOOL msixLayout(const struct PciMsix* capability, const struct PciResources* resources,
    BOOL complete, struct PciMsixTables* layout)
{
    if (!resources || !capability || (resources->count != 2 && resources->count != 6) ||
        !capability->vectors || capability->vectors > 2048 ||
        (capability->table_offset & 7) || (capability->pending_offset & 7) ||
        !tableBar(resources, capability->table_bar) || !tableBar(resources, capability->pending_bar)) {
        return FALSE;
    }

    layout->table_size = capability->vectors * 16;
    layout->pending_size = ((capability->vectors + 63) / 64) * 8;

    uint64_t table_end = (uint64_t)capability->table_offset + layout->table_size;
    uint64_t pending_end = (uint64_t)capability->pending_offset + layout->pending_size;

    // Compare offsets only within one BAR. Separate BARs can have the
    // same offsets, even before either resource has a CPU mapping.
    if (capability->table_bar == capability->pending_bar &&
        table_end > capability->pending_offset && pending_end > capability->table_offset) {
        return FALSE;
    }

    return !complete || (table_end <= resources->bars[capability->table_bar].size &&
        pending_end <= resources->bars[capability->pending_bar].size);
}

static BOOL boundTable(struct PciResources* bounds, unsigned index, ULONG offset, ULONG bytes)
{
    struct PciBar* bar = &bounds->bars[index];
    uint64_t end = (uint64_t)offset + bytes;

    // Both arrays can select the same BAR. Extend only the lower bound,
    // never a size already reported by a live Resizable BAR capability.
    if (bounds->resizable & (1U << index)) {
        return end <= bar->size;
    }

    uint64_t minimum = 16;
    while (minimum < end) {
        minimum += minimum;
    }

    if ((bar->address & (minimum - 1)) ||
        ((bar->config & 6) == 2 && minimum > 0x100000) ||
        ((bar->config & 6) == 0 && minimum > UINT64_C(0x100000000))) {
        return FALSE;
    }

    if (bar->size < minimum) {
        bar->size = minimum;
    }

    return TRUE;
}

BOOL boundMsixBars(const struct PciMsix* capability, struct PciResources* bounds)
{
    struct PciMsixTables layout;

    return msixLayout(capability, bounds, FALSE, &layout) &&
        boundTable(bounds, capability->table_bar, capability->table_offset, layout.table_size) &&
        boundTable(bounds, capability->pending_bar, capability->pending_offset, layout.pending_size);
}

BOOL checkMsixBars(const struct PciMsix* capability, const struct PciResources* resources)
{
    struct PciMsixTables layout;

    return msixLayout(capability, resources, TRUE, &layout);
}

static BOOL tableAddress(const struct PciMappings* mappings, unsigned index, ULONG offset, ULONG size, ULONG* result)
{
    if (!mappings->bars[index]) {
        return FALSE;
    }

    uint64_t address = (uint64_t)mappings->bars[index] + offset;

    if (address + size > UINT64_C(0x100000000)) {
        return FALSE;
    }

    *result = address;

    return TRUE;
}

BOOL resolveMsixTables(const struct PciResources* resources, const struct PciMappings* mappings,
    const struct PciMsix* capability, struct PciMsixTables* result)
{
    struct PciMsixTables value;

    if (!mappings || !result || !msixLayout(capability, resources, TRUE, &value) ||
        capability->offset < 0x40 || capability->offset > 244 || (capability->offset & 3)) {
        return FALSE;
    }

    if (!tableAddress(mappings, capability->table_bar, capability->table_offset,
            value.table_size, &value.table) ||
        !tableAddress(mappings, capability->pending_bar, capability->pending_offset,
            value.pending_size, &value.pending)) {
        return FALSE;
    }

    if ((uint64_t)value.table < (uint64_t)value.pending + value.pending_size &&
        (uint64_t)value.pending < (uint64_t)value.table + value.table_size) {
        return FALSE;
    }

    *result = value;

    return TRUE;
}
