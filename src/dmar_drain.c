/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include "io.h"

// Intel VT-d 6.5.1, 6.5.4 and 11.4.6. Register-based global
// invalidation works before translation is enabled, in legacy mode.
// The command, busy and actual granularity fields are in the high dword.
enum {
    STATUS = 0x1c, ROOT = 0x20, CONTEXT = 0x28, FAULTS = 0x34,
    BUSY = 1U << 31, GLOBAL_CONTEXT = 1U << 29, GLOBAL_IOTLB = 1U << 28,
    DRAIN_READ = 1U << 17, DRAIN_WRITE = 1U << 16,
    CONTEXT_DONE = 1U << 27, IOTLB_DONE = 1U << 25
};

static ULONG iotlbOffset(const struct DmarUnit* unit)
{
    return ((unit->state.extended >> 8) & 0x3ff) * 16 + 8;
}

static BOOL canDrain(const struct DmarUnit* unit, const struct DmarWindow* window)
{
    const struct DmarState* state = &unit->state;
    const uint64_t drains = UINT64_C(3) << 54;
    ULONG offset = iotlbOffset(unit);

    // Both DRD and DWD are required. Version 6 and later require queued
    // invalidation. The state reader already checked the fault array.
    if (state->version < 0x10 || state->version >= 0x60 || (state->capability & drains) != drains ||
        state->status || state->faults || !unit->tables.address ||
        window->record != unit->window.record || window->physical != unit->window.physical ||
        window->base != unit->window.base || window->size != unit->window.size ||
        offset < 0xf8 || offset + 8 > window->size) {
        return FALSE;
    }

    // Exclude the other register banks in VT-d table 11-1, including
    // memory-type registers when implemented and virtual commands.
    if ((offset >= 0x100 && offset < 0x220 && (state->extended & (1UL << 25))) ||
        (offset >= 0x300 && offset < 0x450) || (offset >= 0xdc0 && offset < 0xe50)) {
        return FALSE;
    }
    return TRUE;
}

static BOOL idle(const UBYTE* base, ULONG offset)
{
    // Reject firmware tables even when translation has not been enabled.
    return !readPciLong(base + STATUS) && !readPciLong(base + FAULTS) &&
        !readPciLong(base + ROOT) && !readPciLong(base + ROOT + 4) &&
        !(readPciLong(base + CONTEXT + 4) & BUSY) && !(readPciLong(base + offset + 4) & BUSY);
}

static BOOL completed(const UBYTE* command, ULONG global, ULONG polls)
{
    while (polls--) {
        ULONG value = readPciLong(command + 4);
        if (!(value & BUSY)) {
            return (value & (3 * global)) == global;
        }
    }
    return FALSE;
}

BOOL drainDmarHandoff(const struct PciHosts* hosts, const struct DmarUnit* units,
    const struct DmarTimer* timers, ULONG count, const struct DmarWindow* owned, ULONG windows, ULONG polls)
{
    if (!owned || !polls || !checkDmarHandoff(hosts, units, timers, count)) {
        return FALSE;
    }

    // Check every binding and pending command before the first write.
    ULONG index = 0;
    for (const struct DmarUnit* unit = units; unit; unit = unit->next, ++index) {
        if (index >= windows || !canDrain(unit, &owned[index]) ||
            !idle((const UBYTE*)(uintptr_t)owned[index].base, iotlbOffset(unit))) {
            return FALSE;
        }
    }
    if (index != windows) {
        return FALSE;
    }

    for (const struct DmarUnit* unit = units; unit; unit = unit->next, ++owned) {
        UBYTE* base = (UBYTE*)(uintptr_t)owned->base;
        ULONG offset = iotlbOffset(unit);
        if (!idle(base, offset)) {
            return FALSE;
        }

        writePciLong(base + CONTEXT, 0);
        writePciLong(base + CONTEXT + 4, BUSY | GLOBAL_CONTEXT);
        if (!completed(base + CONTEXT, CONTEXT_DONE, polls) || !idle(base, offset)) {
            return FALSE;
        }

        // The entire low dword of IOTLB_REG is reserved and preserved.
        // Submit only the high dword, after context invalidation completed.
        writePciLong(base + offset + 4, BUSY | GLOBAL_IOTLB | DRAIN_READ | DRAIN_WRITE);
        if (!completed(base + offset, IOTLB_DONE, polls) || !idle(base, offset)) {
            return FALSE;
        }
    }
    return checkDmarHandoff(hosts, units, timers, count);
}
