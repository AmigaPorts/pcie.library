/* SPDX-License-Identifier: MPL-2.0 */
#include "ivrs.h"
#include "host.h"

#define CHECK(condition)        \
    do {                        \
        if (!(condition)) {     \
            return __LINE__;    \
        }                       \
    } while (0)

extern struct ExecBase* SysBase;

// The first and last functions share a requester absent from the catalog.
// Two formats agree despite describing the direct entries differently.
static int testRequesters(void)
{
    static const UBYTE entries[] = {
        0x42, 8, 0, 1, 0, 0, 1, 0,
        0x46, 9, 0, 2, 0, 0, 0, 0x80,
        0x43, 10, 0, 4, 0, 0, 1, 0, 4, 15, 0, 0,
        3, 0, 1, 8, 4, 0xff, 1, 0,
        0x48, 0, 0, 0, 0, 9, 0, 1
    };
    UBYTE other[] = {
        0x42, 8, 0, 1, 0, 0, 1, 0,
        0x47, 9, 0, 2, 0, 0, 0, 0x80, 4, 9, 0, 0,
        0x43, 10, 0, 4, 0, 0, 1, 0, 4, 15, 0, 0,
        2, 0, 1, 8
    };
    struct IvrsWindow windows[] = {
        {.device = 16, .type = 0x10, .entries = entries, .length = sizeof(entries)},
        {.device = 16, .type = 0x11, .entries = other, .length = sizeof(other)}
    };
    struct IvrsInventory inventory = {windows, 2};
    static struct PciHost host = {.config.last_bus = 1};
    static struct PciDevice devices[] = {
        {.next = &devices[1], .config = &host.config, .info.function.device = 8},
        {.next = &devices[2], .config = &host.config, .info.function.device = 9},
        {.next = &devices[3], .config = &host.config, .info.function.device = 10},
        {.config = &host.config, .info.function.device = 15}
    };
    struct PciHosts hosts = {.first = &host, .catalog = {devices, &devices[3], 4}};
    struct IvrsPlan plan = {0};

    CHECK(planIvrsCatalog(SysBase, &hosts, &inventory, &plan));
    CHECK(plan.count == 4 && !planIvrsCatalog(SysBase, &hosts, &inventory, &plan));
    CHECK(plan.routes[0].window == &windows[1] && plan.routes[0].requester == 0x100);
    CHECK(plan.routes[0].function_setting.flags == 1 && plan.routes[0].requester_setting.flags == 8);
    CHECK(plan.routes[1].requester == 9 && plan.routes[1].first == &plan.routes[1]);
    CHECK(plan.routes[1].function_setting.ats_disabled && plan.routes[1].requester_setting.ats_disabled);
    CHECK(plan.routes[2].first == plan.routes && plan.routes[3].first == plan.routes);
    CHECK(plan.routes[3].function_setting.flags == 4 && plan.routes[3].device == &devices[3]);
    freeIvrsPlan(SysBase, &plan);
    CHECK(!plan.count && !plan.routes);

    // Incomplete or ambiguous coverage, malformed extended entries, different
    // aliases and disagreement about settings all invalidate the entire plan.
    static const UBYTE bad[][2] = {
        {0, 0x41}, {1, 9}, {4, 1}, {5, 1}, {11, 0}, {12, 1}, {15, 0},
        {16, 3}, {17, 10}, {21, 11}, {29, 14}, {33, 1}, {35, 0}
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        UBYTE* p = other + bad[i][0];
        UBYTE saved = *p;
        *p = bad[i][1];
        CHECK(!planIvrsCatalog(SysBase, &hosts, &inventory, &plan) && !plan.routes && !plan.count);
        *p = saved;
    }

    windows[1].device = 24;
    CHECK(!planIvrsCatalog(SysBase, &hosts, &inventory, &plan));
    static const UBYTE split[] = {3, 8, 0, 0, 4, 9, 0, 0, 3, 10, 0, 0, 4, 15, 0, 0};
    windows[0].entries = split;
    windows[0].length = 8;
    windows[1].entries = split + 8;
    windows[1].length = 8;
    CHECK(planIvrsCatalog(SysBase, &hosts, &inventory, &plan));
    CHECK(plan.routes[1].window == windows && plan.routes[2].window == windows + 1);
    freeIvrsPlan(SysBase, &plan);

    // Both aliases and their direct target must belong to one controller.
    windows[0].entries = entries;
    windows[0].length = 28;
    windows[1].entries = other + 32;
    windows[1].length = 4;
    CHECK(!planIvrsCatalog(SysBase, &hosts, &inventory, &plan));
    inventory.count = 1;
    CHECK(!planIvrsCatalog(SysBase, &hosts, &inventory, &plan));
    windows[0].entries = other;
    windows[0].length = sizeof(other);
    other[5] = 10;
    other[6] = 0;
    CHECK(!planIvrsCatalog(SysBase, &hosts, &inventory, &plan));
    other[5] = 8;
    CHECK(!planIvrsCatalog(SysBase, &hosts, &inventory, &plan));

    static const UBYTE all[] = {1, 0, 0, 2, 2, 15, 0, 2};
    windows[0].entries = all;
    windows[0].length = sizeof(all);
    CHECK(!planIvrsCatalog(SysBase, &hosts, &inventory, &plan));
    windows[0].length = 4;
    CHECK(planIvrsCatalog(SysBase, &hosts, &inventory, &plan));
    CHECK(plan.routes[3].requester == 15 && plan.routes[3].first == &plan.routes[3]);
    freeIvrsPlan(SysBase, &plan);

    devices[3].info.function.device = 10;
    CHECK(!planIvrsCatalog(SysBase, &hosts, &inventory, &plan));
    devices[3].info.function.device = 0x200;
    CHECK(!planIvrsCatalog(SysBase, &hosts, &inventory, &plan));
    devices[3].info.function.device = 15;
    --hosts.catalog.count;
    CHECK(!planIvrsCatalog(SysBase, &hosts, &inventory, &plan));
    return 0;
}

// Two IVHD formats describe the same controller. An intervening IVMD
// counts in the firmware record index but has no register window.
static UBYTE table[48 + 32 + 32 + 44] = {
    'I', 'V', 'R', 'S', sizeof(table),
    [48] = 0x10, 0, 32, 0, 0, 0, 64, 0, 0, 0, 0xd8, 0xfe,
    [72] = 3, 8, 0, 0, 4, 15, 0, 0,
    [80] = 0x22, 3, 32, 0, 8, 0, 15, 0,
    [96] = 0, 0, 1, 0, [104] = 0, 16,
    [112] = 0x11, 0, 44, 0, 0, 0, 64, 0, 0, 0, 0xd8, 0xfe,
    [137] = 2, [152] = 2, 8
};
static _Alignas(4) UBYTE config[256] = {
    0x22, 0x10, 0x19, 0x14, 3, 1, 16, 0, 0, 0, 6, 8,
    [52] = 0x60, [64] = 15, 0, 3, 0x1f, 0, 0, 0xd8, 0xfe,
    [0x58] = 5, 0x40, [0x5c] = 8, 0x58, [0x60] = 5, 0x5c, 0x80
};

static void checksum(void)
{
    table[9] = 0;
    UBYTE sum = 0;
    for (unsigned i = 0; i < sizeof(table); ++i) {
        sum += table[i];
    }
    table[9] = -sum;
}

int testIvrs(void)
{
    static struct PciHost host = {.config = {config, sizeof(config), 0, 0}};
    static struct PciDevice device = {.config = &host.config,
        .info = {.command = 0x103, .function = {
            .vendor_id = 0x1022, .device_id = 0x1419, .class_code = 0x080600}}};
    struct PciHosts hosts = {.first = &host, .catalog = {&device, &device, 1}};
    struct IvrsWindow windows[] = {
        {.base = 0xf0000000, .size = 16384},
        {.record = 2, .base = 0xf0000000, .size = 524288}
    };

    checksum();
    CHECK(matchIvrsWindows(&hosts, table, sizeof(table), windows, 2));
    CHECK(windows[0].physical == 0xfed80000 && windows[1].physical == windows[0].physical);
    CHECK(windows[0].type == 0x10 && windows[1].type == 0x11 && windows[1].capability == 64);
    CHECK(!matchIvrsWindows(&hosts, table, sizeof(table), windows, 1));
    table[9]++;
    CHECK(!matchIvrsWindows(&hosts, table, sizeof(table), windows, 2));
    checksum();

    // Change one field at a time and repair the checksum so each failure
    // exercises the corresponding record or PCI check.
    static const UBYTE bad[][2] = {
        {48, 0x15}, {50, 23}, {52, 1}, {54, 68}, {56, 1}, {64, 1},
        {76, 2}, {77, 7}, {81, 1}, {86, 7}, {105, 0},
        {112, 0x10}, {114, 45}, {118, 68}, {122, 0xe0}, {137, 0}, {152, 0x48}
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        UBYTE* p = table + bad[i][0];
        UBYTE saved = *p;
        *p = bad[i][1];
        checksum();
        CHECK(!matchIvrsWindows(&hosts, table, sizeof(table), windows, 2));
        *p = saved;
    }
    checksum();

    windows[1].record = 1;
    CHECK(!matchIvrsWindows(&hosts, table, sizeof(table), windows, 2));
    windows[1].record = 2;
    windows[1].base += 4096;
    CHECK(!matchIvrsWindows(&hosts, table, sizeof(table), windows, 2));
    windows[1].base -= 4096;
    config[68] = 1;
    CHECK(matchIvrsWindows(&hosts, table, sizeof(table), windows, 2));
    config[72] = 1;
    CHECK(!matchIvrsWindows(&hosts, table, sizeof(table), windows, 2));
    config[72] = 0;
    config[66] = 2;
    CHECK(!matchIvrsWindows(&hosts, table, sizeof(table), windows, 2));
    config[66] = 3;
    config[0x59] = 0x60;
    CHECK(!matchIvrsWindows(&hosts, table, sizeof(table), windows, 2));
    config[0x59] = 0x40;
    config[68] = 0;
    CHECK(matchIvrsWindows(&hosts, table, sizeof(table), windows, 2));
    return testRequesters();
}
