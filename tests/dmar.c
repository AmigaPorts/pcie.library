/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include <stddef.h>

#define CHECK(condition)       \
    do {                       \
        if (!(condition)) {    \
            return __LINE__;   \
        }                      \
    } while (0)

// Segment zero starts at bus 2. Bridge 02:03.0 leads to bus 5 and
// 05:04.1 leads to bus 7. Both children use the same local device number.
static const struct PciConfig config = {.first_bus = 2, .last_bus = 7};
static struct DmarTopology topology = {
    .parents = {[5] = 0x218, [7] = 0x521},
    .port = {[5] = 4, [7] = 7}
};
static UBYTE dmar[] = {
    [0] = 'D', 'M', 'A', 'R',
    [8] = 1,
    [36] = 47,
    // Another segment's catch-all still occupies a register pair.
    [48] = 0, 0, 16, 0, 1, 0, 1, 0, 0, 0, 1, 0xfe, 0, 0, 0, 0,
    // Reserved region above 4 GiB for 07:04.1 only.
    [64] = 1, 0, 36, 0, 0, 0, 0, 0, 0, 0x20, 0, 0, 1, 0, 0, 0,
    0xff, 0x4f, 0, 0, 1, 0, 0, 0,
    1, 12, 0, 0, 0, 2, 3, 0, 4, 1, 4, 1,
    // Explicit ownership of the subtree starting at 05:04.1.
    [100] = 0, 0, 26, 0, 0, 1, 0, 0, 0, 0, 2, 0xfe, 0, 0, 0, 0,
    2, 10, 0, 0, 0, 2, 3, 0, 4, 1,
    // Default owner for the remaining segment-zero devices.
    [126] = 0, 0, 16, 0, 1, 0, 0, 0, 0, 0, 3, 0xfe, 0, 0, 0, 0,
    // Alternative explicit scope for 07:04.1 when extending the final DRHD.
    [142] = 1, 12, 0, 0, 0, 2, 3, 0, 4, 1, 4, 1
};

static struct DmarRoute route;
static unsigned calls;

static BOOL reserve(APTR context, uint64_t first, uint64_t last)
{
    ++calls;
    return context && first == UINT64_C(0x100002000) && last == UINT64_C(0x100004fff);
}

static void checksum(ULONG size)
{
    dmar[4] = size;
    dmar[9] = 0;
    for (ULONG i = 0; i < size; ++i) {
        if (i != 9) {
            dmar[9] -= dmar[i];
        }
    }
}

static BOOL resolve(ULONG slot, UBYTE header, ULONG size)
{
    struct PciFunction function = {.device = slot, .header_type = header};
    return resolveDmarDevice(dmar, size, &config, &function, &topology, &route, reserve, &calls);
}

static int testInterrupts(void)
{
    // Collected after ACPI checksum validation. ID 31 is described in
    // both formats. ID 255 has only an I/O SAPIC record.
    UBYTE madt[88] = {
        'A', 'P', 'I', 'C', 88, [8] = 3,
        [44] = 1, 12, 31, [56] = 6, 16, 31, [72] = 6, 16, 255
    };
    UBYTE hpet[56] = {'H', 'P', 'E', 'T', 56, [8] = 1, [46] = 0xd0, 0xfe, [52] = 32};
    struct DmarSource timer = {.type = DMAR_HPET, .number = 32};
    struct DmarSource first = {.next = &timer, .type = DMAR_IOAPIC, .number = 31};
    struct DmarSource second = {.next = &first, .type = DMAR_IOAPIC, .number = 255};
    struct DmarPlan plan = {.sources = &second};
    struct DmarInterrupts ids = {0};

    CHECK(!checkDmarTimers(&plan, NULL, 0));
    CHECK(!matchDmarInterrupts(&ids, TRUE, &plan));
    CHECK(collectDmarInterrupts(&ids, hpet, sizeof(hpet)));
    hpet[52] = 0;
    CHECK(collectDmarInterrupts(&ids, hpet, sizeof(hpet)));
    CHECK(!matchDmarInterrupts(&ids, FALSE, &plan));
    CHECK(collectDmarInterrupts(&ids, madt, sizeof(madt)));
    CHECK(matchDmarInterrupts(&ids, TRUE, &plan));
    CHECK(plan.unscoped_hpet[0] == 1 && !plan.unscoped_hpet[1]);

    // HPET 32 is scoped. Its last comparator is capable but idle.
    // HPET 0 is unscoped. Require both observations, in either order.
    struct DmarTimer blocks[] = {{32, 0x80000000, 0}, {0, 0, 0}};
    CHECK(checkDmarTimers(&plan, blocks, 2));
    CHECK(!checkDmarTimers(&plan, NULL, 2));
    CHECK(!checkDmarTimers(&plan, blocks, 1));
    CHECK(!checkDmarTimers(&plan, blocks, 257));
    blocks[0].selected = 0x80000000;
    CHECK(!checkDmarTimers(&plan, blocks, 2));
    blocks[0].selected = 0;
    blocks[0].capable = 0;
    CHECK(!checkDmarTimers(&plan, blocks, 2));
    blocks[0].capable = 1;
    blocks[1].number = 33;
    CHECK(!checkDmarTimers(&plan, blocks, 2));
    blocks[1].number = 32;
    blocks[1].capable = 1;
    CHECK(!checkDmarTimers(&plan, blocks, 2));
    blocks[1].number = 0;
    CHECK(!checkDmarTimers(&plan, blocks, 2));

    // Without interrupt remapping, an unlisted I/O APIC is allowed.
    // Explicit scopes still have to match, regardless of INTR_REMAP.
    plan.sources = &first;
    CHECK(matchDmarInterrupts(&ids, FALSE, &plan));
    CHECK(checkDmarTimers(&plan, blocks, 2));
    CHECK(!matchDmarInterrupts(&ids, TRUE, &plan));
    timer.number = 31;
    CHECK(!matchDmarInterrupts(&ids, FALSE, &plan));
    CHECK(plan.unscoped_hpet[0] == 1 && !plan.unscoped_hpet[1]);
    first.number = 32;
    timer.number = 0;
    CHECK(!matchDmarInterrupts(&ids, FALSE, &plan));
    CHECK(!collectDmarInterrupts(&ids, madt, sizeof(madt)));
    CHECK(!collectDmarInterrupts(&ids, hpet, sizeof(hpet)));

    const UBYTE malformed[][2] = {
        {45, 0}, {45, 11}, {57, 15}, {73, 17}, {74, 31}, {56, 1}
    };
    for (unsigned i = 0; i < sizeof(malformed) / sizeof(*malformed); ++i) {
        UBYTE* field = madt + malformed[i][0];
        UBYTE saved = *field;
        *field = malformed[i][1];
        ids = (struct DmarInterrupts){0};
        CHECK(!collectDmarInterrupts(&ids, madt, sizeof(madt)));
        *field = saved;
    }

    ids = (struct DmarInterrupts){0};
    hpet[40] = 1;
    CHECK(!collectDmarInterrupts(&ids, hpet, sizeof(hpet)));
    hpet[40] = 0;
    hpet[44] = 1;
    CHECK(!collectDmarInterrupts(&ids, hpet, sizeof(hpet)));
    return 0;
}

static int testTableRam(void)
{
    const ULONG base = 0x1000000, size = 0x3000;
    struct DmarReservation reservation = {.first = base + size, .last = base + size + 4095};
    struct DmarGroup group = {.reserved = &reservation};
    struct DmarPlan plan = {.groups = &group};
    struct DmarUnit unit = {.handoff = &plan, .window = {.base = 0xf0000000, .size = 4096,
        .physical = UINT64_C(0x101000000)}};

    // Two adjacent available records in reverse order. A one-byte extension
    // makes the following Multiboot record unaligned.
    UBYTE map[73] = {
        [0] = 21, [5] = 0x10, [7] = 1, [13] = 0x20, [20] = 1, [24] = 0xff,
        [25] = 20, [32] = 1, [38] = 0x10, [45] = 1,
        [49] = 20, [54] = 0x30, [56] = 1, [61] = 1, [69] = 2
    };
    CHECK(checkDmarRam(&unit, map, sizeof(map), base, size));
    CHECK(!checkDmarRam(&unit, map, sizeof(map), base, size - 1));
    CHECK(!checkDmarRam(&unit, map, sizeof(map), base + 1, 4096));
    CHECK(!checkDmarRam(&unit, map, sizeof(map), 0xfffff000, 8192));
    CHECK(!checkDmarRam(&unit, map, 48, base, size));
    for (ULONG bytes = 50; bytes < sizeof(map); ++bytes) {
        CHECK(!checkDmarRam(&unit, map, bytes, base, size));
    }

    map[54] = 0x20;
    CHECK(!checkDmarRam(&unit, map, sizeof(map), base, size));
    map[69] = 1;
    CHECK(checkDmarRam(&unit, map, sizeof(map), base, size));
    map[4] = 1;
    CHECK(!checkDmarRam(&unit, map, sizeof(map), base, size));
    map[4] = 0;
    map[49] = 19;
    CHECK(!checkDmarRam(&unit, map, sizeof(map), base, size));
    map[49] = 20;
    for (unsigned i = 53; i < 61; ++i) {
        map[i] = 0xff;
    }
    CHECK(!checkDmarRam(&unit, map, sizeof(map), base, size));

    reservation.first = base + size - 4096;
    CHECK(!checkDmarRam(&unit, map, 49, base, size));
    reservation.first = base + size;
    unit.window.base = base;
    CHECK(!checkDmarRam(&unit, map, 49, base, size));
    unit.window.base = 0xf0000000;
    unit.window.physical = base;
    CHECK(!checkDmarRam(&unit, map, 49, base, size));
    unit.window.physical = base - 4096;
    CHECK(checkDmarRam(&unit, map, 49, base, size));
    unit.handoff = NULL;
    CHECK(!checkDmarRam(&unit, map, 49, base, size));
    return 0;
}

int main(void)
{
    const ULONG size = 142;
    checksum(size);

    // The first DRHD belongs to another segment. The RMRR has no window.
    struct DmarWindow windows[4] = {
        {0, 0x1000, 4096, 0},
        {2, 0x3000, 8192, 0},
        {3, 0x5000, 4096, 0}
    };
    CHECK(matchDmarWindows(dmar, size, windows, 3));
    CHECK(windows[0].physical == 0xfe010000 && windows[1].physical == 0xfe020000);
    CHECK(!matchDmarWindows(dmar, size, windows, 2));
    CHECK(!matchDmarWindows(dmar, size, windows, 4));
    windows[0].record = 1;
    CHECK(!matchDmarWindows(dmar, size, windows, 3));
    windows[0].record = 0;
    windows[1].size = 4096;
    CHECK(!matchDmarWindows(dmar, size, windows, 3));
    windows[1].size = 8192;
    windows[1].base = 0xfffff000;
    CHECK(!matchDmarWindows(dmar, size, windows, 3));
    windows[1].base = 0x4000;
    CHECK(!matchDmarWindows(dmar, size, windows, 3));
    windows[1].base = 0x3000;
    dmar[58] = 2;
    checksum(size);
    CHECK(!matchDmarWindows(dmar, size, windows, 3));
    dmar[60] = 1;
    checksum(size);
    CHECK(matchDmarWindows(dmar, size, windows, 3) && windows[0].physical == UINT64_C(0x1fe020000));
    dmar[58] = 1;
    dmar[60] = 0;
    checksum(size);

    CHECK(resolve(0x721, 0x80, size) && calls == 1);
    CHECK(route.unit == 1 && route.record == 2 && route.size == 8192 && route.physical == 0xfe020000);
    CHECK(route.shared && route.requester == 0x700 && route.scopes.expected == 2 && route.scopes.exact == 1);
    CHECK(resolve(0x521, 1, size) && route.unit == 1 && calls == 1);
    CHECK(!route.shared && route.requester == 0x521 && route.scopes.exact == 1);
    CHECK(resolve(0x720, 0, size) && route.unit == 1 && calls == 1);
    CHECK(route.shared && route.requester == 0x700 && !route.scopes.exact);
    CHECK(resolve(0x218, 1, size) && route.unit == 2 && route.record == 3 && calls == 1);
    CHECK(resolve(0x520, 0, size) && route.unit == 2 && route.physical == 0xfe030000 && calls == 1);

    // Checksum, unreachable buses, cycles, and unsupported header layouts.
    ++dmar[9];
    CHECK(!resolve(0x721, 0, size));
    checksum(size);
    CHECK(!resolve(0x721, 2, size) && !resolve(0x1721, 0, size));
    topology.parents[7] = 0xffff;
    CHECK(!resolve(0x721, 0, size));
    topology.parents[7] = 0x721;
    CHECK(!resolve(0x721, 0, size));
    topology.parents[7] = 0x521;
    topology.port[7] = 8;
    CHECK(!resolve(0x721, 0, size));
    topology.port[7] = 7;
    topology.port[5] = 7;
    CHECK(!resolve(0x721, 0, size) && !resolve(0x521, 1, size));
    topology.port[5] = 4;

    // A conflicting final record must fail before any reservation is emitted.
    dmar[54] = 0;
    checksum(size);
    CHECK(!resolve(0x721, 0, size));
    dmar[54] = 1;
    dmar[116] = 1;
    checksum(size);
    CHECK(!resolve(0x721, 0, size));
    dmar[116] = 2;

    // The final unit cannot explicitly own a member of the previous subtree.
    dmar[128] = 28;
    dmar[130] = 0;
    checksum(sizeof(dmar));
    CHECK(!resolve(0x721, 0, sizeof(dmar)));
    dmar[128] = 16;
    dmar[130] = 1;

    const UBYTE malformed[][2] = {
        {66, 31}, {72, 1}, {80, 0}, {88, 6}, {89, 11}, {93, 5}, {98, 32}, {99, 8},
        {102, 27}, {104, 1}, {109, 0x10}, {117, 12}, {128, 0}, {130, 0}
    };
    for (unsigned i = 0; i < sizeof(malformed) / sizeof(*malformed); ++i) {
        UBYTE* field = dmar + malformed[i][0];
        UBYTE saved = *field;
        *field = malformed[i][1];
        checksum(size);
        CHECK(!resolve(0x721, 0, size));
        *field = saved;
    }

    CHECK(calls == 1 && route.unit == 2 && route.record == 3);
    for (ULONG n = 48; n < size; ++n) {
        checksum(n);
        CHECK(!resolve(0x520, 0, n));
    }
    checksum(size);
    struct PciFunction function = {.device = 0x721};
    CHECK(!resolveDmarDevice(dmar, size, &config, &function, &topology, &route, reserve, NULL));
    CHECK(calls == 2 && route.unit == 2);

    // Move the subtree to a different root. The RMRR still applies when
    // the default unit owns the endpoint, or an explicit endpoint takes it.
    dmar[121] = 8;
    checksum(size);
    CHECK(resolve(0x721, 0, size) && route.unit == 2 && calls == 3);
    dmar[128] = 28;
    dmar[130] = 0;
    checksum(sizeof(dmar));
    // The endpoint's new explicit owner omits its shared requester.
    CHECK(!resolve(0x721, 0, sizeof(dmar)) && calls == 3);
    topology.port[7] = 6;
    CHECK(resolve(0x721, 0, sizeof(dmar)) && route.unit == 2 && calls == 4);
    CHECK(!route.shared && route.requester == 0x721);
    CHECK(!resolve(0x720, 0, sizeof(dmar)) && calls == 4);
    int result = testInterrupts();
    return result ? result : testTableRam();
}
