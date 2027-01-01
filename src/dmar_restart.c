/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar_restart.h"

#include <exec/execbase.h>
#include <exec/memory.h>
#include <proto/exec.h>

// Exec rebuilds its free lists on a warm restart. The unit's pinned flag
// alone cannot stop the next Exec from reassigning these pages.
static BOOL validTables(struct ExecBase* SysBase, const struct DmarUnit* units, ULONG windows)
{
    const ULONG required = MEMF_PUBLIC | MEMF_FAST | MEMF_KICK;
    for (const struct DmarUnit* unit = units; unit; unit = unit->next) {
        const struct DmarPages* pages = &unit->tables;
        ULONG start = pages->physical;
        if (!windows || unit->pinned || !start || (uintptr_t)pages->address != start ||
            !pages->size || ((start | pages->size) & 4095) || pages->size - 1 > UINT32_MAX - start) {
            return FALSE;
        }

        ULONG last = start + (pages->size - 1);
        if ((TypeOfMem(dmarAllocationBase(pages)) & required) != required ||
            (TypeOfMem((APTR)(uintptr_t)last) & required) != required) {
            return FALSE;
        }

        for (const struct DmarUnit* prior = units; prior != unit; prior = prior->next) {
            ULONG base = prior->tables.physical;
            if (base - sizeof(struct MemChunk) <= last &&
                start - sizeof(struct MemChunk) <= base + (prior->tables.size - 1)) {
                return FALSE;
            }
        }
        --windows;
    }
    return !windows;
}

static BOOL validChain(struct ExecBase* SysBase)
{
    return SysBase->KickTagPtr && SysBase->KickCheckSum == (APTR)SumKickData();
}

static const char name[] = "pcie.library DMAR 1";

BOOL findDmarRestart(struct ExecBase* SysBase, struct MemList** result)
{
    if (!validChain(SysBase)) {
        return FALSE;
    }

    struct MemList* found = NULL;
    for (struct MemList* list = SysBase->KickMemPtr; list; list = (APTR)list->ml_Node.ln_Succ) {
        ULONG entries = list->ml_NumEntries;
        if (entries < 2 || list->ml_ME[0].me_Addr != list ||
            list->ml_ME[0].me_Length != dmarRestartSize(entries - 1)) {
            continue;
        }

        const struct DmarRestart* saved = (APTR)&list->ml_ME[entries];
        if (list->ml_Node.ln_Name != (APTR)saved) {
            continue;
        }
        for (ULONG i = 0; i < sizeof(name); ++i) {
            if (saved->name[i] != name[i]) {
                return FALSE;
            }
        }
        if (found) {
            return FALSE;
        }
        found = list;
    }
    *result = found;
    return TRUE;
}

static void setHead(struct ExecBase* SysBase, APTR head)
{
    SysBase->KickMemPtr = head;
    SysBase->KickCheckSum = (APTR)SumKickData();
    CacheClearU();
}

BOOL enableDmarForRestart(struct ExecBase* SysBase, const struct PciHosts* hosts, struct DmarUnit* units,
    const struct DmarTimer* timers, ULONG count, const struct DmarWindow* owned, ULONG windows, ULONG polls)
{
    if (!SysBase || !hosts || !units || !owned || !polls || !windows || windows >= UINT16_MAX ||
        !validTables(SysBase, units, windows)) {
        return FALSE;
    }

    // ml_ME already includes one entry. Reserve the list itself and one
    // span per unit. Never retain a pointer into this instance of the library.
    ULONG size = dmarRestartSize(windows);
    struct MemList* list = AllocMem(size, MEMF_KICK | MEMF_PUBLIC | MEMF_CLEAR | MEMF_REVERSE);
    if (!list) {
        return FALSE;
    }

    list->ml_NumEntries = windows + 1;
    list->ml_ME[0].me_Addr = list;
    list->ml_ME[0].me_Length = size;
    struct DmarRestart* saved = (APTR)&list->ml_ME[windows + 1];
    for (ULONG i = 0; i < sizeof(name); ++i) {
        saved->name[i] = name[i];
    }
    list->ml_Node.ln_Name = (APTR)saved;

    ULONG index = 1;
    for (const struct DmarUnit* unit = units; unit; unit = unit->next, ++index) {
        list->ml_ME[index].me_Addr = dmarAllocationBase(&unit->tables);
        list->ml_ME[index].me_Length = dmarAllocationSize(&unit->tables);
        saved->bindings[index - 1] = (struct DmarBinding){
            unit->unit, unit->window.record, unit->window.size, unit->state.version,
            unit->window.physical, unit->state.capability, unit->state.extended,
            unit->tables.physical, unit->tables.size
        };
    }

    // Keep the existing PC board's KickTags and reservations intact.
    // Never recompute a checksum over an already invalid chain.
    struct MemList* current = NULL;
    Forbid();
    if (!findDmarRestart(SysBase, &current) || current) {
        Permit();
        FreeMem(list, size);
        return FALSE;
    }
    list->ml_Node.ln_Succ = SysBase->KickMemPtr;
    setHead(SysBase, list);
    Permit();

    if (enableDmarTranslation(SysBase, hosts, units, timers, count, owned, windows, polls)) {
        // A late hardware completion after a timeout must never promote a
        // partial handoff into a confirmed one on the following boot.
        Forbid();
        BOOL linked = findDmarRestart(SysBase, &current) && current == list;
        if (linked) {
            saved->complete = 1;
            CacheClearU();
        }
        Permit();
        return linked;
    }
    if (units->pinned) {
        return FALSE;
    }

    // Failure before publication. Only unlink our own unchanged head.
    // Another resident may have joined the chain while we were polling.
    Forbid();
    BOOL remove = SysBase->KickMemPtr == list && validChain(SysBase);
    if (remove) {
        setHead(SysBase, list->ml_Node.ln_Succ);
    }
    Permit();

    if (remove) {
        FreeMem(list, size);
    } else {
        for (struct DmarUnit* unit = units; unit; unit = unit->next) {
            unit->pinned = TRUE;
        }
    }
    return FALSE;
}
