/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include "io.h"
#include "pci_memory.h"

extern struct ExecBase* SysBase;

#define CHECK(condition)       \
    do {                       \
        if (!(condition)) {    \
            return __LINE__;   \
        }                      \
    } while (0)

static UBYTE* registers;
static const unsigned offsets[] = {0x1028, 0x102c, 0x10fc, 0x28, 0x2c, 0x24c};
static unsigned writes, stall, wrong;
static BOOL mismatch;
static const struct DmarUnit* installing;

void __real_writePciLong(APTR address, ULONG value);

// Six initial drain writes, six per root (including invalidations), then
// two translation enables. Never accept an early enable on either unit.
static void installWrite(APTR address, ULONG value)
{
    unsigned step = writes - 6;
    BOOL enable = step >= 12;
    BOOL first = enable ? step == 12 : step < 6;
    unsigned field = enable ? 6 : step % 6;
    UBYTE* base = registers + (first ? 4096 : 0);
    const struct DmarUnit* unit = first ? installing : installing->next;
    const unsigned ports[] = {0x20, 0x24, 0x18, 0x28, 0x2c, first ? 0xfc : 0x24c, 0x18};
    const ULONG values[] = {unit->tables.physical, 0, 0x40000000, 0, 0xa0000000, 0x90030000, 0x80000000};

    if (step > 13 || !installing->pinned || !installing->next->pinned ||
        address != base + ports[field] || value != values[field]) {
        mismatch = TRUE;
        return;
    }

    if (++writes == stall) {
        if (field == 4 || field == 5) {
            __real_writePciLong(address, value);
        }
        return;
    }
    if (field == 2 || enable) {
        __real_writePciLong(base + 0x1c, enable ? 0xc0000000 : 0x40000000);
    } else if (field == 4 || field == 5) {
        __real_writePciLong(address, field == 4 ? 0x08000000 : 0x02000000);
    } else {
        __real_writePciLong(address, value);
    }
}

// Only the two synthetic register pages have command semantics. Check
// the address and data of every store, including the low CCMD dword.
void __wrap_writePciLong(APTR address, ULONG value)
{
    if (!registers || (uintptr_t)address - (uintptr_t)registers >= 8192) {
        __real_writePciLong(address, value);
        return;
    }
    if (installing && writes >= 6) {
        installWrite(address, value);
        return;
    }

    static const ULONG request[] = {0, 0xa0000000, 0x90030000};
    static const ULONG reply[] = {0, 0x08000000, 0x02000000};
    unsigned field = writes % 3;
    if (writes >= 6 || address != registers + offsets[writes] || value != request[field]) {
        mismatch = TRUE;
        return;
    }

    ++writes;
    if (writes != stall) {
        value = writes == wrong ? reply[field] * 2 : reply[field];
    }
    __real_writePciLong(address, value);
}

int testDmarDrain(const struct PciHosts* hosts, struct DmarUnit* units,
    const struct DmarTimer* timer, UBYTE* page)
{
    struct DmarWindow windows[] = {units->window, units->next->window};
    registers = page;
    page[0xf8 + 4096] = 0x57;
    page[0x248] = 0xa5;

    CHECK(!drainDmarHandoff(hosts, units, timer, 1, windows, 2, 0));
    CHECK(!drainDmarHandoff(hosts, units, timer, 1, windows, 1, 3));
    ++windows[1].record;
    CHECK(!drainDmarHandoff(hosts, units, timer, 1, windows, 2, 3));
    --windows[1].record;

    // A busy or firmware-configured second unit must stop the first.
    const unsigned busy[] = {0x20, 0x24, 0x2f, 0x24f};
    for (unsigned i = 0; i < 4; ++i) {
        page[busy[i]] = 0x80;
        CHECK(!drainDmarHandoff(hosts, units, timer, 1, windows, 2, 3));
        page[busy[i]] = 0;
    }
    CHECK(!writes && !mismatch);

    // Stalled commands and non-global completions must stop the sequence
    // immediately. Reset the RAM fixture between independent attempts.
    const unsigned commands[] = {2, 3, 5, 6};
    for (unsigned i = 0; i < 4; ++i) {
        stall = commands[i];
        writes = 0;
        CHECK(!drainDmarHandoff(hosts, units, timer, 1, windows, 2, 3));
        CHECK(writes == stall && !mismatch);
        __real_writePciLong(page + offsets[stall - 1], 0);
        stall = 0;
        wrong = commands[i];
        writes = 0;
        CHECK(!drainDmarHandoff(hosts, units, timer, 1, windows, 2, 3));
        CHECK(writes == wrong && !mismatch);
        wrong = 0;
    }

    writes = 0;
    CHECK(drainDmarHandoff(hosts, units, timer, 1, windows, 2, 3));
    CHECK(writes == 6 && !mismatch && page[0xf8 + 4096] == 0x57 && page[0x248] == 0xa5);

    // Fail before publication if the second span has changed.
    writes = 0;
    units->next->tables.physical ^= 4096;
    CHECK(!enableDmarTranslation(SysBase, hosts, units, timer, 1, windows, 2, 3));
    units->next->tables.physical ^= 4096;
    CHECK(!writes && !units->pinned && !units->next->pinned);

    // Drop a root write, stall each SRTP, invalidation and TE, then
    // complete both transitions. Even a timeout retains both allocations.
    installing = units;
    const unsigned stops[] = {7, 9, 11, 12, 15, 17, 18, 19, 20, 0};
    for (unsigned i = 0; i < sizeof(stops) / sizeof(stops[0]); ++i) {
        writes = 0;
        stall = stops[i];
        BOOL enabled = enableDmarTranslation(SysBase, hosts, units, timer, 1, windows, 2, 3);
        CHECK(!!enabled == !stall && !mismatch);
        unsigned expected = stall ? stall : 20;
        CHECK(writes == (stall == 7 ? 8 : expected));
        CHECK(units->pinned && units->next->pinned && !freeDmarUnits(SysBase, units));
        CHECK(!enableDmarTranslation(SysBase, hosts, units, timer, 1, windows, 2, 3));

        // Reset only the synthetic RAM controllers between tests.
        for (struct DmarUnit* unit = units; unit; unit = unit->next) {
            UBYTE* base = (UBYTE*)(uintptr_t)unit->window.base;
            __real_writePciLong(base + 0x1c, 0);
            __real_writePciLong(base + 0x20, 0);
            __real_writePciLong(base + 0x2c, 0);
            __real_writePciLong(base + (unit == units ? 0xfc : 0x24c), 0);
            ULONG size = unit->tables.size;
            CachePostDMA(unit->tables.address, &size, DMA_ReadFromRAM);
            unit->pinned = FALSE;
        }
    }
    installing = NULL;
    registers = NULL;
    return 0;
}
