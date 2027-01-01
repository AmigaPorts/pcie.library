/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar_restart.h"
#include "host.h"

#include <exec/execbase.h>
#include <proto/exec.h>

extern struct ExecBase* SysBase;

static struct PciHosts hosts;
static struct DmarWindow windows[2];
static APTR previous, tags;
static unsigned attempts;
static BOOL checked;

// Inspect the actual Exec reservation before any root can be published.
// Simulate an early refusal so that the test leaves no persistent state.
BOOL __wrap_enableDmarTranslation(struct ExecBase* exec, const struct PciHosts* catalog, struct DmarUnit* units,
    const struct DmarTimer* timers, ULONG count, const struct DmarWindow* owned, ULONG number, ULONG polls)
{
    ++attempts;
    struct MemList* list = SysBase->KickMemPtr;
    if (exec != SysBase || catalog != &hosts || timers || count || owned != windows || number != 2 || polls != 3 ||
        !list || list == previous || list->ml_Node.ln_Succ != previous || list->ml_NumEntries != 3 ||
        list->ml_ME[0].me_Addr != list || list->ml_ME[0].me_Length != dmarRestartSize(2) ||
        SysBase->KickTagPtr != tags || SysBase->KickCheckSum != (APTR)SumKickData()) {
        return FALSE;
    }

    struct MemList* current = NULL;
    Forbid();
    BOOL found = findDmarRestart(SysBase, &current);
    Permit();
    if (!found || current != list || ((struct DmarRestart*)list->ml_Node.ln_Name)->complete) {
        return FALSE;
    }

    for (unsigned i = 1; i <= 2; ++i, units = units->next) {
        struct MemEntry* entry = &list->ml_ME[i];
        if (!units || units->pinned || (UBYTE*)entry->me_Addr + sizeof(struct MemChunk) != units->tables.address ||
            entry->me_Length != units->tables.size + sizeof(struct MemChunk)) {
            return FALSE;
        }

        // Reproduces the write Exec can perform on the next free chunk
        // while restoring a preceding allocation during warm restart.
        struct MemChunk* chunk = entry->me_Addr;
        chunk->mc_Next = chunk;
        chunk->mc_Bytes = entry->me_Length;
        const volatile UBYTE* root = units->tables.address;
        for (ULONG j = 0; j < units->tables.size; ++j) {
            if (root[j]) {
                return FALSE;
            }
        }
    }

    checked = !units;
    return FALSE;
}

#define CHECK(condition)        \
    do {                        \
        if (!(condition)) {     \
            result = __LINE__;  \
            goto done;          \
        }                       \
    } while (0)

int main(void)
{
    struct DmarGroup group = {0};
    struct DmarPlan plan = {.groups = &group};
    struct DmarUnit second = {0};
    struct DmarUnit first = {.next = &second, .handoff = &plan};
    APTR tree = OpenResource("devicetree.resource");
    int result = 0;

    CHECK(tree && allocateDmarPages(SysBase, tree, &first, 1, &first.tables));
    CHECK(allocateDmarPages(SysBase, tree, &first, 5, &second.tables));

    previous = SysBase->KickMemPtr;
    tags = SysBase->KickTagPtr;
    APTR checksum = SysBase->KickCheckSum;
    CHECK(!enableDmarForRestart(SysBase, &hosts, &first, NULL, 0, windows, 1, 3));
    CHECK(!enableDmarForRestart(SysBase, &hosts, &first, NULL, 0, windows, 3, 3));

    struct DmarUnit duplicate = {.tables = first.tables};
    first.next = &duplicate;
    CHECK(!enableDmarForRestart(SysBase, &hosts, &first, NULL, 0, windows, 2, 3));
    first.next = &second;
    CHECK(!attempts);

    CHECK(!enableDmarForRestart(SysBase, &hosts, &first, NULL, 0, windows, 2, 3));
    CHECK(attempts == 1 && checked && !first.pinned && !second.pinned);
    CHECK(SysBase->KickMemPtr == previous && SysBase->KickTagPtr == tags);
    CHECK(SysBase->KickCheckSum == checksum && checksum == (APTR)SumKickData());
done:
    if (!first.pinned && !second.pinned) {
        freeDmarPages(SysBase, &second.tables);
        freeDmarPages(SysBase, &first.tables);
    }
    return result;
}
