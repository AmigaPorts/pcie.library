/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar.h"
#include "catalog.h"

extern struct ExecBase* SysBase;

#define CHECK(condition)        \
    do {                        \
        if (!(condition)) {     \
            result = __LINE__;  \
            goto done;          \
        }                       \
    } while (0)

// RAM fixtures only. The first page carries captured Q35 capability values
// and a simulated active controller. The second page has zero status.
static UBYTE storage[3 * 4096];
static _Alignas(4) UBYTE config[4096 + 256] = {
    [0] = 0x34, 0x12, [4] = 4, [10] = 4, 6, [14] = 1, [24] = 0, 1, 1,
    [4096] = 0x78, 0x56, [4100] = 4
};
static struct PciConfig ecam = {config, sizeof(config), 0, 1};
static struct PciDevice devices[2] = {
    {.next = &devices[1], .config = &ecam},
    {.config = &ecam}
};

int testDmarState(void)
{
    int result = 0;
    struct DmarUnit* units = NULL;
    struct PciFunction bridge = {.vendor_id = 0x1234, .class_code = 0x060400, .header_type = 1};
    struct PciFunction endpoint = {.device = 1, .vendor_id = 0x5678};
    UBYTE* page = (UBYTE*)(((uintptr_t)storage + 4095) & ~(uintptr_t)4095);
    struct DmarGroup second = {.first = &devices[1], .members = 1, .route.size = 4096};
    struct DmarGroup first = {.next = &second, .first = devices, .members = 1, .route.size = 4096};
    struct DmarPlan plan = {.groups = &first};

    CHECK(readDeviceInfo(&ecam, &bridge, &devices[0].info));
    CHECK(readDeviceInfo(&ecam, &endpoint, &devices[1].info));
    CHECK(!sampleDmarUnits(SysBase, &plan, &units) && !units);
    plan.interrupts_checked = TRUE;
    CHECK(!sampleDmarUnits(SysBase, &plan, &units) && !units);

    const UBYTE values[] = {
        0x10, [8] = 6, 6, 0x2f, 0x22, 0x8c, 0, 0xd2, 0x80,
        [16] = 0x42, 0x0f
    };
    for (unsigned i = 0; i < sizeof(values); ++i) {
        page[i] = page[4096 + i] = values[i];
    }
    page[0x1f] = 0xc0;
    page[0x34] = 2;
    first.registers = second.registers = (ULONG)(uintptr_t)page;

    CHECK(sampleDmarUnits(SysBase, &plan, &units));
    CHECK(units && !units->next && units->bridge_masters == 1 && units->endpoint_masters == 1);
    CHECK(units->state.version == 0x10 && units->state.status == 0xc0000000 && units->state.faults == 2);
    CHECK(units->state.capability == UINT64_C(0x80d2008c222f0606) && units->state.extended == 0xf42);
    CHECK(!sampleDmarUnits(SysBase, &plan, &units));
    freeDmarUnits(SysBase, units);
    units = NULL;

    second.registers += 4096;
    CHECK(!sampleDmarUnits(SysBase, &plan, &units) && !units);
    second.route.unit = 1;
    CHECK(sampleDmarUnits(SysBase, &plan, &units));
    CHECK(units && units->next && !units->next->next);
    for (struct DmarUnit* unit = units; unit; unit = unit->next) {
        if (unit->unit == 1) {
            CHECK(!unit->state.status && !unit->state.faults && !unit->bridge_masters && unit->endpoint_masters);
        } else {
            CHECK(unit->state.status == 0xc0000000 && unit->bridge_masters && !unit->endpoint_masters);
        }
    }
    freeDmarUnits(SysBase, units);
    units = NULL;

    // Both PCI functions use the idle unit. The active unit serves only
    // firmware sources. The HPET shares the PCI unit and must not cause
    // another sample or contribute to the PCI master count.
    struct DmarSource timer = {.type = DMAR_HPET, .unit = 1, .registers = second.registers, .size = 4096};
    struct DmarSource acpi = {.next = &timer, .type = DMAR_NAMESPACE, .size = 4096, .registers = first.registers};
    struct DmarSource apic = {.next = &acpi, .type = DMAR_IOAPIC, .size = 4096, .registers = first.registers};
    first.registers = second.registers;
    first.route.unit = 1;
    plan.sources = &apic;

    CHECK(sampleDmarUnits(SysBase, &plan, &units));
    CHECK(units && units->next && !units->next->next);
    for (struct DmarUnit* unit = units; unit; unit = unit->next) {
        if (unit->unit == 1) {
            CHECK(!unit->state.status && !unit->state.faults && unit->hpets == 1);
            CHECK(unit->bridge_masters == 1 && unit->endpoint_masters == 1);
            CHECK(!unit->ioapics && !unit->namespace_devices);
        } else {
            CHECK(!unit->unit && unit->state.status == 0xc0000000 && unit->state.faults == 2);
            CHECK(!unit->bridge_masters && !unit->endpoint_masters && !unit->hpets);
            CHECK(unit->ioapics == 1 && unit->namespace_devices == 1);
        }
    }
    freeDmarUnits(SysBase, units);
    units = NULL;

    acpi.size = 8192;
    CHECK(!sampleDmarUnits(SysBase, &plan, &units) && !units);
    acpi.size = 4096;
    timer.physical = 4096;
    CHECK(!sampleDmarUnits(SysBase, &plan, &units) && !units);
    timer.physical = 0;
    page[0] = 0xff;
    page[1] = 0xff;
    CHECK(!sampleDmarUnits(SysBase, &plan, &units) && !units);
    page[0] = 0x10;
    page[1] = 0;
    first.registers = apic.registers;
    first.route.unit = 0;
    plan.sources = NULL;

    // Stale command, changed bridge forwarding and invalid capability extents.
    config[4100] = 0;
    CHECK(!sampleDmarUnits(SysBase, &plan, &units) && !units);
    config[4100] = 4;
    config[25] = 2;
    CHECK(!sampleDmarUnits(SysBase, &plan, &units) && !units);
    config[25] = 1;
    page[17] = 0x22;
    CHECK(!sampleDmarUnits(SysBase, &plan, &units) && !units);
    page[17] = 0x0f;
    page[13] = 255;
    CHECK(!sampleDmarUnits(SysBase, &plan, &units) && !units);
    page[13] = 0;
    page[18] = 1;
    CHECK(!sampleDmarUnits(SysBase, &plan, &units) && !units);
    page[18] = 0;
    CHECK(sampleDmarUnits(SysBase, &plan, &units));
done:
    freeDmarUnits(SysBase, units);
    return result;
}
