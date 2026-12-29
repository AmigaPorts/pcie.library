/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include "host.h"

extern struct ExecBase* SysBase;
int testDmarState(void);
int testDmarTables(const struct DmarPlan* plan);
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

static BOOL build(UBYTE* data, ULONG size, struct DmarPlan* result)
{
    data[9] = 0;
    for (ULONG i = 0; i < size; ++i) {
        if (i != 9) {
            data[9] -= data[i];
        }
    }

    return planDmarCatalog(SysBase, &hosts, data, size, result);
}

static BOOL plan(struct DmarPlan* result)
{
    return build(table, sizeof(table), result);
}

static int testSources(void)
{
    // The first DRHD has no PCI clients. The I/O APIC is behind the
    // bridge, the HPET uses a synthetic bus and two ANDDs share a DMA ID.
    static UBYTE data[] = {
        'D', 'M', 'A', 'R', 150, [8] = 1, [36] = 47,
        [48] = 4, 0, 14, 0, 0, 0, 0, 7, '\\', 'D', 'E', 'V', '0', 0,
        [62] = 0, 0, 50, 0, 0, 0, 0, 0, 0, 0, 8, 0xfe, 0, 0, 0, 0,
        [78] = 3, 10, 0, 0, 7, 0, 0, 0, 31, 1,
        [88] = 4, 8, 0, 0, 7, 0xf0, 31, 0,
        [96] = 5, 8, 0, 0, 7, 0xf1, 0, 0,
        [104] = 5, 8, 0, 0, 8, 0xf1, 0, 0,
        [112] = 4, 0, 14, 0, 0, 0, 0, 8, '\\', 'D', 'E', 'V', '1', 0,
        [126] = 0, 0, 24, 0, 1, 0, 0, 0, 0, 0, 9, 0xfe, 0, 0, 0, 0,
        [142] = 3, 8, 0, 0, 2, 0, 0, 0
    };
    int result = 0;
    struct DmarPlan inventory = {0};
    CHECK(build(data, sizeof(data), &inventory));
    CHECK(inventory.groups && inventory.groups->route.unit == 1);
    const struct DmarSource* source = inventory.sources;
    CHECK(source && source->type == DMAR_IOAPIC && source->number == 7 && source->requester == 0x1f9);
    CHECK(!source->unit && source->record == 1 && !source->name && !source->registers);
    source = source->next;
    CHECK(source && source->type == DMAR_HPET && source->number == 7 && source->requester == 0xf0f8);
    source = source->next;
    CHECK(source && source->type == DMAR_NAMESPACE && source->requester == 0xf100 && source->name == data + 56);
    source = source->next;
    CHECK(source && source->type == DMAR_NAMESPACE && source->requester == 0xf100 && source->name == data + 120);
    source = source->next;
    CHECK(source && !source->next && source->unit == 1 && source->record == 3 && !source->requester);
    CHECK(source->type == DMAR_IOAPIC && source->number == 2);
    freeDmarPlan(SysBase, &inventory);

    // Unreachable bridges, multi-hop HPET/namespace IDs, conflicting
    // ownership, duplicate identities and missing or malformed ANDDs.
    const UBYTE malformed[][2] = {
        {83, 3}, {84, 1}, {78, 4}, {78, 5}, {101, 0}, {146, 7}, {108, 7},
        {119, 7}, {119, 9}, {112, 6}, {56, 'A'}, {58, 0}, {125, 'X'}
    };
    for (unsigned i = 0; i < sizeof(malformed) / sizeof(*malformed); ++i) {
        UBYTE* field = data + malformed[i][0];
        UBYTE saved = *field;
        *field = malformed[i][1];
        CHECK(!build(data, sizeof(data), &inventory) && !inventory.groups && !inventory.sources);
        *field = saved;
    }

    // A non-PCI reservation must not disappear from a successful plan.
    table[88] = DMAR_NAMESPACE;
    CHECK(!plan(&inventory) && !inventory.groups && !inventory.sources);
    table[88] = 1;
done:
    freeDmarPlan(SysBase, &inventory);
    return result;
}

int main(void)
{
    int result = 0;
    struct DmarPlan inventory = {0};

    // Out of order, adjacent, overlapping and disjoint regions above 4 GiB.
    region(0, 1, 0x50, 0x5f);
    region(1, 1, 0x10, 0x1f);
    region(2, 1, 0x90, 0x9f);
    region(3, 2, 0x20, 0x4f);
    region(4, 2, 0x40, 0x6f);
    CHECK(plan(&inventory));
    CHECK(inventory.groups && inventory.groups->first == devices && !inventory.sources);
    CHECK(inventory.groups->members == 1 && !inventory.groups->reserved);

    struct DmarGroup* shared = inventory.groups->next;
    CHECK(shared && shared->first == &devices[1] && shared->members == 2);
    CHECK(shared->route.shared && shared->route.requester == 0x100);
    CHECK(shared->route.scopes.exact == 5 && shared->route.scopes.expected == 5);
    CHECK(shared->next && shared->next->first == &devices[3] && !shared->next->reserved && !shared->next->next);

    struct DmarReservation* range = shared->reserved;
    CHECK(range && range->first == UINT64_C(0x100001000) && range->last == UINT64_C(0x100006fff));
    range = range->next;
    CHECK(range && range->first == UINT64_C(0x100009000) && range->last == UINT64_C(0x100009fff) && !range->next);
    result = testDmarTables(&inventory);
    if (result) {
        goto done;
    }
    CHECK(!plan(&inventory) && inventory.groups->next == shared);
    freeDmarPlan(SysBase, &inventory);
    CHECK(!inventory.groups && !inventory.sources);

    // The synthetic requester cannot supply an exact match for a missing slot.
    region(4, 0, 0x40, 0x6f);
    CHECK(!plan(&inventory) && !inventory.groups && !inventory.sources);
    region(4, 2, 0x40, 0x6f);
    devices[2].info.function.device = 0x108;
    CHECK(!plan(&inventory) && !inventory.groups && !inventory.sources);
    devices[2].info.function.device = 0x110;
    devices[0].info.function.class_code = 0;
    CHECK(!plan(&inventory) && !inventory.groups && !inventory.sources);
    devices[0].info.function.class_code = 0x060400;
    --hosts.catalog.count;
    CHECK(!plan(&inventory) && !inventory.groups && !inventory.sources);
    ++hosts.catalog.count;
    bridge[66] = 0x82;
    CHECK(!plan(&inventory) && !inventory.groups && !inventory.sources);
    bridge[66] = 0x62;
    CHECK(plan(&inventory));
    CHECK(inventory.groups->next->members == 1 && inventory.groups->next->next->members == 1);
    CHECK(inventory.groups->next->route.scopes.exact == 3 && inventory.groups->next->next->route.scopes.exact == 2);
    CHECK(inventory.groups->next->reserved->last == UINT64_C(0x100001fff));
    CHECK(inventory.groups->next->next->reserved->first == UINT64_C(0x100002000));
done:
    freeDmarPlan(SysBase, &inventory);
    if (!result) {
        result = testSources();
    }
    if (!result) {
        result = testDmarState();
    }
    if (!result) {
        result = testPciHandoff();
    }
    return result ? result : testIvrs();
}
