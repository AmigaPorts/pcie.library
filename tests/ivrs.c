/* SPDX-License-Identifier: MPL-2.0 */
#include "ivrs.h"
#include "host.h"

#define CHECK(condition)        \
    do {                        \
        if (!(condition)) {     \
            return __LINE__;    \
        }                       \
    } while (0)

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
    struct PciHost host = {.config = {config, sizeof(config), 0, 0}};
    struct PciDevice device = {.config = &host.config,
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
    return 0;
}
