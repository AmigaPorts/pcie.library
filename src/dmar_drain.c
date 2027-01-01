/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include "host.h"
#include "io.h"
#include "pci_memory.h"

// Intel VT-d 6.5.1, 6.5.4 and 11.4.6. Register-based global
// invalidation works before translation is enabled, in legacy mode.
// The command, busy and actual granularity fields are in the high dword.
enum {
    COMMAND = 0x18, STATUS = 0x1c, ROOT = 0x20, CONTEXT = 0x28, FAULTS = 0x34,
    SET_ROOT = 1U << 30, TRANSLATE = 1U << 31,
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
        state->status || state->faults || unit->pinned || !unit->tables.address ||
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

static BOOL ready(const UBYTE* base, ULONG offset, ULONG root, ULONG status)
{
    return readPciLong(base + STATUS) == status && !readPciLong(base + FAULTS) &&
        readPciLong(base + ROOT) == root && !readPciLong(base + ROOT + 4) &&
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

static BOOL invalidate(UBYTE* base, ULONG offset, ULONG root, ULONG status, ULONG polls)
{
    if (!ready(base, offset, root, status)) {
        return FALSE;
    }

    writePciLong(base + CONTEXT, 0);
    writePciLong(base + CONTEXT + 4, BUSY | GLOBAL_CONTEXT);
    if (!completed(base + CONTEXT, CONTEXT_DONE, polls) || !ready(base, offset, root, status)) {
        return FALSE;
    }

    // The entire low dword of IOTLB_REG is reserved and preserved.
    writePciLong(base + offset + 4, BUSY | GLOBAL_IOTLB | DRAIN_READ | DRAIN_WRITE);
    return completed(base + offset, IOTLB_DONE, polls) && ready(base, offset, root, status);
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
            !ready((const UBYTE*)(uintptr_t)owned[index].base, iotlbOffset(unit), 0, 0)) {
            return FALSE;
        }
    }
    if (index != windows) {
        return FALSE;
    }

    for (const struct DmarUnit* unit = units; unit; unit = unit->next, ++owned) {
        UBYTE* base = (UBYTE*)(uintptr_t)owned->base;
        if (!invalidate(base, iotlbOffset(unit), 0, 0, polls)) {
            return FALSE;
        }
    }
    return checkDmarHandoff(hosts, units, timers, count);
}

// GCMD is write-only. Require the exact transition in GSTS and leave
// unrelated facilities, including interrupt remapping, disabled.
static BOOL issueCommand(UBYTE* base, ULONG before, ULONG command, ULONG polls)
{
    writePciLong(base + COMMAND, command);
    while (polls--) {
        ULONG status = readPciLong(base + STATUS);
        if (status == (before | command)) {
            return TRUE;
        }
        if (status != before || readPciLong(base + FAULTS)) {
            return FALSE;
        }
    }
    return FALSE;
}

static BOOL checkRoots(const struct DmarUnit* units, ULONG status)
{
    for (const struct DmarUnit* unit = units; unit; unit = unit->next) {
        const UBYTE* base = (const UBYTE*)(uintptr_t)unit->window.base;
        if (!ready(base, iotlbOffset(unit), unit->tables.physical, status)) {
            return FALSE;
        }
    }
    return TRUE;
}

BOOL enableDmarTranslation(struct ExecBase* SysBase, const struct PciHosts* hosts, struct DmarUnit* units,
    const struct DmarTimer* timers, ULONG count, const struct DmarWindow* owned, ULONG windows, ULONG polls)
{
    if (!SysBase || !owned || !polls || !checkDmarHandoff(hosts, units, timers, count)) {
        return FALSE;
    }

    // The root and every pointer below it already contain CPU physical
    // addresses. Reject a shortened span or a different DMA translation.
    struct DmarUnit* unit = units;
    for (; unit; unit = unit->next) {
        const struct DmarPages* pages = &unit->tables;
        struct DmarLayout layout;
        if (unit->pinned || !pages->address || !pages->physical ||
            (((uintptr_t)pages->address | pages->physical) & 4095) ||
            !planDmarTables(units, unit, &layout) || pages->size != layout.pages * 4096 ||
            pages->size - 1 > UINT32_MAX - pages->physical) {
            goto failed;
        }

        ULONG size = pages->size;
        APTR physical = CachePreDMA(pages->address, &size, DMA_ReadFromRAM);
        if ((uintptr_t)physical != pages->physical || size != pages->size) {
            CachePostDMA(pages->address, &size, DMA_ReadFromRAM);
            goto failed;
        }
    }

    // The global invalidations also flush required write buffers (6.8).
    if (!drainDmarHandoff(hosts, units, timers, count, owned, windows, polls)) {
        goto failed;
    }

    // Never roll back an uncertain hardware transition by freeing RAM.
    // Keep the entire set together, including on partial multi-unit failure.
    for (unit = units; unit; unit = unit->next) {
        unit->pinned = TRUE;
    }
    const struct DmarWindow* window = owned;
    for (unit = units; unit; unit = unit->next, ++window) {
        UBYTE* base = (UBYTE*)(uintptr_t)window->base;
        ULONG root = unit->tables.physical;
        ULONG offset = iotlbOffset(unit);
        if (!ready(base, offset, 0, 0)) {
            return FALSE;
        }

        // Legacy RTADDR, then SRTP and the global invalidations in 6.6.
        writePciLong(base + ROOT, root);
        writePciLong(base + ROOT + 4, 0);
        if (!ready(base, offset, root, 0) || !issueCommand(base, 0, SET_ROOT, polls) ||
            !invalidate(base, offset, root, SET_ROOT, polls)) {
            return FALSE;
        }
    }

    if (!checkPciHandoff(hosts) || !checkRoots(units, SET_ROOT)) {
        return FALSE;
    }
    window = owned;
    for (unit = units; unit; unit = unit->next, ++window) {
        UBYTE* base = (UBYTE*)(uintptr_t)window->base;
        ULONG offset = iotlbOffset(unit);
        if (!ready(base, offset, unit->tables.physical, SET_ROOT) ||
            !issueCommand(base, SET_ROOT, TRANSLATE, polls) ||
            !ready(base, offset, unit->tables.physical, SET_ROOT | TRANSLATE)) {
            return FALSE;
        }
    }
    return checkPciHandoff(hosts) && checkRoots(units, SET_ROOT | TRANSLATE);

failed:
    for (struct DmarUnit* previous = units; previous != unit; previous = previous->next) {
        ULONG size = previous->tables.size;
        CachePostDMA(previous->tables.address, &size, DMA_ReadFromRAM);
    }
    return FALSE;
}
