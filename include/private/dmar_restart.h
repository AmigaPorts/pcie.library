/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "dmar.h"
#include <exec/memory.h>

// Exec may write a free-list header at the start of the next span while
// restoring adjacent KickMem allocations. Keep it outside the root table.
// Only use these helpers on storage returned by allocateDmarPages.
static inline APTR dmarAllocationBase(const struct DmarPages* pages)
{
    return (UBYTE*)pages->address - sizeof(struct MemChunk);
}

static inline ULONG dmarAllocationSize(const struct DmarPages* pages)
{
    return pages->size + sizeof(struct MemChunk);
}

// Classic PC, task context. Same exclusive ownership, stopped devices and
// semaphore as enableDmarTranslation. Use freshly prepared table allocations.
// A pinned list must be retained even on failure. The Exec reservation
// protects RAM only. It cannot authorize adoption of a live controller.
BOOL enableDmarForRestart(struct ExecBase* exec_base, const struct PciHosts* hosts, struct DmarUnit* units,
    const struct DmarTimer* timers, ULONG count, const struct DmarWindow* owned, ULONG windows, ULONG polls);

// Persist physical identities only. Register mappings belong to one boot.
struct DmarBinding {
    ULONG unit, record, extent, version;
    uint64_t registers, capability, extended;
    ULONG root, size;
};

struct DmarRestart {
    char name[24];
    ULONG complete;
    struct DmarBinding bindings[];
};

static inline ULONG dmarRestartSize(ULONG windows)
{
    return sizeof(struct MemList) + sizeof(struct DmarRestart) +
        windows * (sizeof(struct MemEntry) + sizeof(struct DmarBinding));
}

// Caller holds task exclusion. Fail on duplicate records or a bad checksum.
BOOL findDmarRestart(struct ExecBase* exec_base, struct MemList** result);

// Task context under the library semaphore with a fresh catalog, plan and
// timer observations. The owners must keep devices and timers stopped.
// Read-only evidence, never authority to resume DMA, release storage or
// adopt an inherited register window.
BOOL checkDmarRestart(struct ExecBase* exec_base, const struct PciHosts* hosts, const struct DmarPlan* plan,
    const struct DmarTimer* timers, ULONG count);
