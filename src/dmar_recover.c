/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar_restart.h"
#include "host.h"
#include "io.h"

#include <exec/execbase.h>
#include <proto/exec.h>

// Task exclusion is held only while inspecting Exec lists. A KickMem
// entry must be backed by one bank and absent from its entire free list.
static BOOL reservedSpan(struct ExecBase* SysBase, const struct MemEntry* entry, ULONG required)
{
    uintptr_t start = (uintptr_t)entry->me_Addr;
    ULONG size = entry->me_Length;
    if (!start || !size || size > UINT32_MAX - start) {
        return FALSE;
    }

    for (struct MemHeader* bank = (APTR)SysBase->MemList.lh_Head; bank->mh_Node.ln_Succ;
         bank = (APTR)bank->mh_Node.ln_Succ) {
        if (start < (uintptr_t)bank->mh_Lower || start + size > (uintptr_t)bank->mh_Upper) {
            continue;
        }

        for (const struct MemChunk* chunk = bank->mh_First; chunk; chunk = chunk->mc_Next) {
            uintptr_t base = (uintptr_t)chunk;
            if (base < start + size && (base >= start || chunk->mc_Bytes > start - base)) {
                return FALSE;
            }
        }
        return (bank->mh_Attributes & required) == required;
    }
    return FALSE;
}

static BOOL matchesReservation(struct ExecBase* SysBase, const struct MemList* list, const struct DmarUnit* units)
{
    const struct DmarRestart* saved = (APTR)list->ml_Node.ln_Name;
    if (saved->complete != 1 || !reservedSpan(SysBase, &list->ml_ME[0], MEMF_PUBLIC | MEMF_KICK)) {
        return FALSE;
    }

    ULONG i = 1;
    for (const struct DmarUnit* unit = units; unit; unit = unit->next, ++i) {
        if (i >= list->ml_NumEntries) {
            return FALSE;
        }
        const struct DmarBinding* binding = &saved->bindings[i - 1];
        const struct MemEntry* entry = &list->ml_ME[i];
        if (unit->unit != binding->unit || unit->window.record != binding->record ||
            unit->window.physical != binding->registers || unit->window.size != binding->extent ||
            unit->state.version != binding->version || unit->state.capability != binding->capability ||
            unit->state.extended != binding->extended || unit->state.status != 0xc0000000 || unit->state.faults ||
            unit->endpoint_masters || unit->bridge_masters || unit->namespace_devices) {
            return FALSE;
        }

        ULONG root = binding->root;
        ULONG size = binding->size;
        if (!root || !size || ((root | size) & 4095) || size > UINT32_MAX - root ||
            (uintptr_t)entry->me_Addr != root - sizeof(struct MemChunk) ||
            entry->me_Length != size + sizeof(struct MemChunk) ||
            !reservedSpan(SysBase, entry, MEMF_FAST | MEMF_PUBLIC | MEMF_KICK)) {
            return FALSE;
        }
        for (ULONG j = 0; j < i; ++j) {
            const struct MemEntry* other = &list->ml_ME[j];
            uintptr_t base = (uintptr_t)other->me_Addr;
            if (base < root + size && (uintptr_t)entry->me_Addr < base + other->me_Length) {
                return FALSE;
            }
        }
    }
    return i == list->ml_NumEntries;
}

static const struct DmarRestart* sampleBindings(struct ExecBase* SysBase, const struct DmarPlan* plan,
    ULONG* count)
{
    struct DmarUnit* units = NULL;
    if (!sampleDmarUnits(SysBase, plan, &units)) {
        return NULL;
    }

    struct MemList* list = NULL;
    Forbid();
    BOOL match = findDmarRestart(SysBase, &list) && list && matchesReservation(SysBase, list, units);
    Permit();

    // Only use fresh discovery windows, never addresses saved by another
    // boot. The second sample brackets the complete table comparison.
    const struct DmarRestart* saved = match ? (APTR)list->ml_Node.ln_Name : NULL;
    ULONG i = 0;
    for (const struct DmarUnit* unit = units; match && unit; unit = unit->next, ++i) {
        const UBYTE* base = (const UBYTE*)(uintptr_t)unit->window.base;
        ULONG iotlb = ((unit->state.extended >> 8) & 0x3ff) * 16 + 12;
        match = readPciLong(base + 0x20) == saved->bindings[i].root && !readPciLong(base + 0x24) &&
            !(readPciLong(base + 0x2c) & 0x80000000) && !(readPciLong(base + iotlb) & 0x80000000) &&
            readPciLong(base + 0x1c) == unit->state.status && !readPciLong(base + 0x34);
    }

    freeDmarUnits(SysBase, units);
    *count = i;
    return match ? saved : NULL;
}

// Rebuild the reservation-only image from the fresh plan in scratch RAM.
// Generate pointers relative to the retained physical root. Never follow
// pointers from the live tables or attach them to a disposable unit.
static BOOL matchesTables(struct ExecBase* SysBase, const struct DmarPlan* plan, const struct DmarBinding* binding)
{
    struct DmarUnit layout = {
        .handoff = plan, .unit = binding->unit, .state.capability = binding->capability
    };
    struct DmarLayout expected;
    if (!planDmarTables(&layout, &layout, &expected) || expected.pages != binding->size / 4096) {
        return FALSE;
    }

    ULONG bytes = binding->size + 4095;
    APTR storage = AllocMem(bytes, MEMF_FAST | MEMF_PUBLIC | MEMF_CLEAR);
    if (!storage) {
        return FALSE;
    }

    UBYTE* aligned = (UBYTE*)(((uintptr_t)storage + 4095) & ~(uintptr_t)4095);
    struct DmarPages scratch = {aligned, binding->root, binding->size};
    BOOL match = buildDmarTables(&layout, &layout, &scratch);
    const UBYTE* active = (const UBYTE*)(uintptr_t)binding->root;
    for (ULONG i = 0; match && i < binding->size; i += 4) {
        match = readPciLong(active + i) == readPciLong(aligned + i);
    }
    FreeMem(storage, bytes);
    return match;
}

// A retained root says nothing about new functions, changed BARs or
// pending transactions. Replay discovery around the table comparison.
// sampleDmarUnits checks the remaining group links and counts masters.
static BOOL checkRestartCatalog(const struct PciHosts* hosts, const struct DmarPlan* plan,
    const struct DmarTimer* timers, ULONG count)
{
    return hosts && plan && plan->groups && plan->groups->first == hosts->catalog.first &&
        checkDmarTimers(plan, timers, count) && checkPciHandoffStart(hosts);
}

BOOL checkDmarRestart(struct ExecBase* SysBase, const struct PciHosts* hosts, const struct DmarPlan* plan,
    const struct DmarTimer* timers, ULONG timer_count)
{
    if (!SysBase || !checkRestartCatalog(hosts, plan, timers, timer_count)) {
        return FALSE;
    }

    ULONG count, final_count;
    const struct DmarRestart* saved = sampleBindings(SysBase, plan, &count);
    if (!saved) {
        return FALSE;
    }

    for (ULONG i = 0; i < count; ++i) {
        if (!matchesTables(SysBase, plan, &saved->bindings[i])) {
            return FALSE;
        }
    }
    return sampleBindings(SysBase, plan, &final_count) == saved && final_count == count &&
        checkRestartCatalog(hosts, plan, timers, timer_count);
}
