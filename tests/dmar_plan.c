/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include "host.h"

extern struct ExecBase* SysBase;
int testDmarState(void);
int testPciHandoff(void);
int testIvrs(void);

#define CHECK(condition)        \
    do {                        \
        if (!(condition)) {     \
            result = __LINE__;  \
            goto done;          \
        }                       \
    } while (0)

// Only the bridge configuration is read. Both children of 00:00.0 issue
// requests as 01:00.0, which is absent. A second host starts at bus 2.
static _Alignas(4) UBYTE bridge[256] = {
    [0] = 0x34, 0x12, [6] = 16, [14] = 1, [24] = 0, 1, 1,
    [52] = 64, [64] = 0x10, 0, 0x72, 0
};
static struct PciHost second = {.config = {.first_bus = 2, .last_bus = 2}};
static struct PciHost first = {.next = &second, .config = {bridge, sizeof(bridge), 0, 1}};
static struct PciDevice devices[] = {
    {.next = &devices[1], .config = &first.config, .info.function = {.class_code = 0x060400, .header_type = 1}},
    {.next = &devices[2], .config = &first.config, .info.function.device = 0x108},
    {.next = &devices[3], .config = &first.config, .info.function.device = 0x110},
    {.config = &second.config, .info.function.device = 0x200}
};
static struct PciHosts hosts = {.first = &first, .catalog = {devices, &devices[3], 4}};
static UBYTE table[64 + 5 * 34] = {
    'D', 'M', 'A', 'R', [4] = sizeof(table), [8] = 1, [36] = 47,
    [48] = 0, 0, 16, 0, 1, 0, 0, 0, 0, 0, 9, 0xfe
};

static void region(unsigned index, UBYTE slot, UBYTE start, UBYTE end)
{
    UBYTE* entry = table + 64 + 34 * index;
    entry[0] = 1;
    entry[2] = 34;
    entry[9] = start;
    entry[12] = 1;
    entry[16] = 0xff;
    entry[17] = end;
    entry[20] = 1;
    entry[24] = 1;
    entry[25] = 10;
    entry[32] = slot;
}

static BOOL plan(struct DmarGroup** groups)
{
    table[9] = 0;
    for (unsigned i = 0; i < sizeof(table); ++i) {
        if (i != 9) {
            table[9] -= table[i];
        }
    }

    return planDmarCatalog(SysBase, &hosts, table, sizeof(table), groups);
}

int main(void)
{
    int result = 0;
    struct DmarGroup* groups = NULL;

    // Out of order, adjacent, overlapping and disjoint regions above 4 GiB.
    region(0, 1, 0x50, 0x5f);
    region(1, 1, 0x10, 0x1f);
    region(2, 1, 0x90, 0x9f);
    region(3, 2, 0x20, 0x4f);
    region(4, 2, 0x40, 0x6f);
    CHECK(plan(&groups));
    CHECK(groups && groups->first == devices && groups->members == 1 && !groups->reserved);

    struct DmarGroup* shared = groups->next;
    CHECK(shared && shared->first == &devices[1] && shared->members == 2);
    CHECK(shared->route.shared && shared->route.requester == 0x100);
    CHECK(shared->route.scopes.exact == 5 && shared->route.scopes.expected == 5);
    CHECK(shared->next && shared->next->first == &devices[3] && !shared->next->reserved && !shared->next->next);

    struct DmarReservation* range = shared->reserved;
    CHECK(range && range->first == UINT64_C(0x100001000) && range->last == UINT64_C(0x100006fff));
    range = range->next;
    CHECK(range && range->first == UINT64_C(0x100009000) && range->last == UINT64_C(0x100009fff) && !range->next);
    CHECK(!plan(&groups) && groups->next == shared);
    freeDmarGroups(SysBase, groups);
    groups = NULL;

    // The synthetic requester cannot supply an exact match for a missing slot.
    region(4, 0, 0x40, 0x6f);
    CHECK(!plan(&groups) && !groups);
    region(4, 2, 0x40, 0x6f);
    devices[2].info.function.device = 0x108;
    CHECK(!plan(&groups) && !groups);
    devices[2].info.function.device = 0x110;
    devices[0].info.function.class_code = 0;
    CHECK(!plan(&groups) && !groups);
    devices[0].info.function.class_code = 0x060400;
    --hosts.catalog.count;
    CHECK(!plan(&groups) && !groups);
    ++hosts.catalog.count;
    bridge[66] = 0x82;
    CHECK(!plan(&groups) && !groups);
    bridge[66] = 0x62;
    CHECK(plan(&groups));
    CHECK(groups->next->members == 1 && groups->next->next->members == 1);
    CHECK(groups->next->route.scopes.exact == 3 && groups->next->next->route.scopes.exact == 2);
    CHECK(groups->next->reserved->last == UINT64_C(0x100001fff));
    CHECK(groups->next->next->reserved->first == UINT64_C(0x100002000));
done:
    freeDmarGroups(SysBase, groups);
    if (!result) {
        result = testDmarState();
    }
    if (!result) {
        result = testPciHandoff();
    }
    return result ? result : testIvrs();
}
