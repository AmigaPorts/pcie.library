/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include "io.h"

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

void __real_writePciLong(APTR address, ULONG value);

// Only the two synthetic register pages have command semantics. Check
// the address and data of every store, including the low CCMD dword.
void __wrap_writePciLong(APTR address, ULONG value)
{
    if (!registers || (uintptr_t)address - (uintptr_t)registers >= 8192) {
        __real_writePciLong(address, value);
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

int testDmarDrain(const struct PciHosts* hosts, const struct DmarUnit* units,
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
    registers = NULL;
    return 0;
}
