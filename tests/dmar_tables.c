/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"

#define CHECK(condition)       \
    do {                       \
        if (!(condition)) {    \
            return __LINE__;   \
        }                      \
    } while (0)

// Decode bytes independently of the driver's little-endian accessors.
static uint64_t value(const UBYTE* entry)
{
    uint64_t result = 0;
    for (unsigned i = 8; i; --i) {
        result = (result << 8) | entry[i - 1];
    }
    return result;
}

static UBYTE storage[12 * 4096];

int testDmarTables(const struct DmarPlan* plan)
{
    // The catalog fixture has three buses and four functions. Only
    // the two functions sharing requester 01:00.0 have reservations.
    struct DmarUnit spare = {.unit = 1, .ioapics = 1, .state.capability = 0x2f0600};
    struct DmarUnit unit = {.next = &spare, .handoff = plan, .state.capability = 0x2f0600};
    struct DmarLayout layout;
    UBYTE* root = (UBYTE*)(((uintptr_t)storage + 4095) & ~(uintptr_t)4095);
    struct DmarPages pages = {root, 0x1000000, 4096};
    CHECK(plan->host_width == 48);
    CHECK(planDmarTables(&unit, &spare, &layout) && layout.pages == 1 && !layout.domains);
    CHECK(buildDmarTables(&unit, &spare, &pages));
    CHECK(!planDmarTables(&spare, &unit, &layout));
    CHECK(!buildDmarTables(&unit, &unit, &pages));

    for (unsigned levels = 3; levels <= 5; ++levels) {
        unit.state.capability = 0x2f0000 | (1UL << (levels + 6));
        CHECK(planDmarTables(&unit, &unit, &layout));
        CHECK(layout.levels == levels && layout.pages == 6 + levels && layout.domains == 3);
        pages.size = layout.pages * 4096;
        CHECK(buildDmarTables(&unit, &unit, &pages));
        CHECK(!buildDmarTables(&unit, &unit, &pages));

        for (unsigned bus = 0; bus < 256; ++bus) {
            uint64_t pointer = value(root + 16 * bus);
            CHECK(!value(root + 16 * bus + 8));
            if (bus >= 3) {
                CHECK(!pointer);
                continue;
            }

            CHECK((pointer & 4095) == 1 && pointer > pages.physical && pointer < pages.physical + pages.size);
            UBYTE* context = root + (ULONG)(pointer - pages.physical - 1);
            // No entries for the real slots behind the aliasing bridge.
            for (unsigned i = 16; i < 4096; ++i) {
                CHECK(!context[i]);
            }
            CHECK(value(context + 8) == (bus + 1) * 256 + levels - 2);
            pointer = value(context);
            CHECK((pointer & 4095) == 1 && pointer > pages.physical && pointer < pages.physical + pages.size);
            UBYTE* table = root + (ULONG)(pointer - pages.physical - 1);
            if (bus != 1) {
                for (unsigned i = 0; i < 4096; ++i) {
                    CHECK(!table[i]);
                }
                continue;
            }

            for (unsigned level = levels; level > 1; --level) {
                unsigned index = level == 3 ? 4 : 0;
                pointer = value(table + 8 * index);
                CHECK((pointer & 4095) == 3 && pointer > pages.physical && pointer < pages.physical + pages.size);
                for (unsigned i = 0; i < 512; ++i) {
                    CHECK(i == index || !value(table + 8 * i));
                }
                table = root + (ULONG)(pointer - pages.physical - 3);
            }
            for (unsigned i = 0; i < 512; ++i) {
                uint64_t expected = ((i >= 1 && i <= 6) || i == 9) ? UINT64_C(0x100000003) + 4096 * i : 0;
                CHECK(value(table + 8 * i) == expected);
            }
        }
        for (ULONG i = 0; i < pages.size; ++i) {
            root[i] = 0;
        }
    }

    unit.state.capability = 0x2f0000;
    CHECK(!planDmarTables(&unit, &unit, &layout));
    unit.state.capability = 0x1f0600;
    CHECK(!planDmarTables(&unit, &unit, &layout));
    unit.state.capability = 0x2f0607;
    CHECK(!planDmarTables(&unit, &unit, &layout));
    return 0;
}
