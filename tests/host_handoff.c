/* SPDX-License-Identifier: MPL-2.0 */
#include "host.h"
#include "dmar.h"
#include "capability.h"
#include "probe.h"
#include "pci_memory.h"

extern struct ExecBase* SysBase;
int testDmarDrain(const struct PciHosts* hosts, const struct DmarUnit* units,
    const struct DmarTimer* timer, UBYTE* page);

#define CHECK(condition)        \
    do {                        \
        if (!(condition)) {     \
            result = __LINE__;  \
            goto done;          \
        }                       \
    } while (0)

// The handoff fixture has no device tree. Substitute only page storage
// so the second allocation can fail after the first root is complete.
static UBYTE storage[7 * 4096];
static unsigned allocated, released, fail_at;
static UBYTE* change;

BOOL __wrap_allocateDmarPages(struct ExecBase* exec, APTR tree, const struct DmarUnit* units,
    ULONG count, struct DmarPages* result)
{
    if (exec != SysBase || tree != storage || !units->handoff || result->address ||
        allocated == fail_at || allocated >= 2 || !count || count > (allocated ? 5U : 1U)) {
        return FALSE;
    }

    UBYTE* root = (UBYTE*)(((uintptr_t)storage + 4095) & ~(uintptr_t)4095);
    UBYTE* address = root + allocated * 4096;
    for (ULONG i = 0; i < count * 4096; ++i) {
        address[i] = 0;
    }
    *result = (struct DmarPages){address, 0x1000000 + allocated * 4096, count * 4096};
    ++allocated;
    if (allocated == 2 && change) {
        *change = 2;
    }
    return TRUE;
}

void __wrap_freeDmarPages(struct ExecBase* exec, struct DmarPages* pages)
{
    if (exec == SysBase && pages->address) {
        ++released;
        *pages = (struct DmarPages){0};
    }
}

int testPciHandoff(void)
{
    const ULONG size = 1UL << 20;
    UBYTE* bridge = allocatePciData(SysBase, 2 * size, TRUE);
    if (!bridge) {
        return __LINE__;
    }

    // One type 1 header and a second host with a multifunction endpoint.
    // Mark unused slots and functions absent in the two ECAM windows.
    UBYTE* endpoint = bridge + size;
    for (ULONG offset = 0; offset < 2 * size; offset += 4096) {
        bridge[offset] = 0xff;
        bridge[offset + 1] = 0xff;
    }

    bridge[0] = endpoint[0] = 0x34;
    bridge[1] = endpoint[1] = 0x12;
    bridge[14] = 1;
    endpoint[4] = 6;
    endpoint[6] = 16;
    endpoint[14] = 0x80;
    endpoint[16] = 4;
    endpoint[19] = 0x80;
    endpoint[20] = 1;
    endpoint[52] = 64;
    endpoint[64] = 0x10;
    endpoint[65] = 80;
    endpoint[80] = 5;

    struct PciHost second = {.config = {endpoint, size, 2, 2}};
    struct PciHost first = {.next = &second, .config = {bridge, size, 0, 0}};
    struct PciDevice child = {.config = &second.config, .info = {
        .function = {.device = 0x200, .vendor_id = 0x1234, .header_type = 0x80}, .command = 6}};
    struct PciDevice parent = {.next = &child, .config = &first.config,
        .info.function = {.vendor_id = 0x1234, .header_type = 1}};
    struct PciHosts hosts = {.first = &first, .catalog = {&parent, &child, 2}};
    struct DmarUnit* units = NULL;
    struct DmarUnit* diagnostic = NULL;
    int result = 0;

    parent.resources.count = 2;
    child.resources.count = 6;
    child.resources.bars[0].config = UINT64_C(0x180000004);
    CHECK(!checkPciHandoffStart(&hosts));
    child.resources_prepared = TRUE;
    CHECK(checkPciHandoffStart(&hosts));

    // Two idle remappers. Only the second serves the I/O APIC.
    static UBYTE registers[3 * 4096];
    UBYTE* page = (UBYTE*)(((uintptr_t)registers + 4095) & ~(uintptr_t)4095);
    for (unsigned i = 0; i < 8192; i += 4096) {
        page[i] = 0x10;
        page[i + 9] = 2; // Three-level translation
        page[i + 10] = 47;
        page[i + 11] = 0x22; // One fault record at 0x220
        page[i + 14] = 0xc0; // Read and write draining
        page[i + 17] = i ? 0x0f : 0x24;
    }

    struct DmarGroup last = {.first = &child, .members = 1, .route.size = 4096, .route.requester = 0x200,
        .registers = (ULONG)(uintptr_t)page};
    struct DmarGroup group = {.next = &last, .first = &parent, .members = 1, .route.size = 4096,
        .registers = last.registers};
    struct DmarSource apic = {.type = DMAR_IOAPIC, .unit = 1, .size = 4096,
        .registers = last.registers + 4096};
    struct DmarPlan plan = {.groups = &group, .sources = &apic, .interrupts_checked = TRUE,
        .interrupt_remapping = TRUE, .unscoped_hpet = {1}, .host_width = 48};
    struct DmarTimer timer = {0};
    CHECK(!beginDmarHandoff(SysBase, &hosts, &plan, NULL, 0, &units) && !units);
    timer.capable = 1;
    CHECK(!beginDmarHandoff(SysBase, &hosts, &plan, &timer, 1, &units) && !units);
    timer.capable = 0;
    plan.groups = &last;
    CHECK(!beginDmarHandoff(SysBase, &hosts, &plan, &timer, 1, &units) && !units);
    plan.groups = &group;
    apic.type = DMAR_NAMESPACE;
    CHECK(!beginDmarHandoff(SysBase, &hosts, &plan, &timer, 1, &units) && !units);
    apic.type = DMAR_IOAPIC;
    page[4096 + 0x34] = 2;
    CHECK(!beginDmarHandoff(SysBase, &hosts, &plan, &timer, 1, &units) && !units);
    page[4096 + 0x34] = 0;
    page[0x1f] = 0x80;
    CHECK(!beginDmarHandoff(SysBase, &hosts, &plan, &timer, 1, &units) && !units);
    page[0x1f] = 0;
    CHECK(endpoint[4] == 6);

    // ATS -> PRI -> PASID, with a backward link. A disabled page
    // request interface can still have outstanding requests.
    endpoint[0x100] = 0x0f;
    endpoint[0x102] = 1;
    endpoint[0x103] = 0x14;
    endpoint[0x140] = 0x13;
    endpoint[0x142] = 1;
    endpoint[0x143] = 0x12;
    endpoint[0x120] = 0x1b;
    endpoint[0x122] = 1;
    CHECK(!checkPciHandoffStart(&hosts));
    CHECK(!beginDmarHandoff(SysBase, &hosts, &plan, &timer, 1, &units) && !units);
    endpoint[0x147] = 1;
    CHECK(checkPciHandoffStart(&hosts));
    endpoint[0x107] = 0x80;
    CHECK(!checkPciHandoffStart(&hosts));
    endpoint[0x107] = 0;
    endpoint[0x144] = 1;
    CHECK(!checkPciHandoffStart(&hosts));
    endpoint[0x144] = 2;
    CHECK(!checkPciHandoffStart(&hosts));
    endpoint[0x144] = 0;
    endpoint[0x126] = 1;
    CHECK(!checkPciHandoffStart(&hosts));
    endpoint[0x126] = 0;
    endpoint[0x146] = endpoint[0x147] = 0xff;
    CHECK(!checkPciHandoffStart(&hosts));
    endpoint[0x146] = 0;
    endpoint[0x147] = 1;

    // Check bounds against all headers, including ones encountered later.
    endpoint[0x122] = 0x81;
    endpoint[0x123] = 0x14;
    endpoint[0x148] = 1;
    CHECK(!checkPciHandoffStart(&hosts));
    endpoint[0x148] = 0;
    endpoint[0x122] = 1;
    endpoint[0x123] = 0;

    // Only the first eight bytes of a 16-byte PRI fit at 0xff8.
    // The control and Stopped fields alone would look valid there.
    endpoint[0x102] = 0x81;
    endpoint[0x103] = 0xff;
    endpoint[0xff8] = 0x13;
    endpoint[0xffa] = endpoint[0xfff] = 1;
    CHECK(!checkPciHandoffStart(&hosts));
    endpoint[0xff8] = endpoint[0xffa] = endpoint[0xfff] = 0;
    endpoint[0x102] = 1;
    endpoint[0xff0] = 0x13;
    endpoint[0xff2] = endpoint[0xff7] = 1;
    CHECK(checkPciHandoffStart(&hosts));
    endpoint[0xff0] = endpoint[0xff2] = endpoint[0xff7] = 0;
    endpoint[0x103] = 0x14;

    endpoint[0x120] = 0x0f;
    CHECK(!checkPciHandoffStart(&hosts));
    CHECK(findExtCapability(&second.config, 0x200, 0x0f) == 0x100);
    endpoint[0x120] = 0x1b;
    endpoint[0x122] = 2;
    CHECK(!checkPciHandoffStart(&hosts));
    endpoint[0x122] = 1;
    CHECK(checkPciHandoffStart(&hosts));
    child.board.owner = (struct Node*)&child;
    CHECK(!checkPciHandoffStart(&hosts));
    child.board.owner = NULL;
    endpoint[20] = 2;
    CHECK(!checkPciHandoffStart(&hosts));
    endpoint[20] = 1;

    CHECK(sampleDmarUnits(SysBase, &plan, &diagnostic));
    CHECK(beginDmarHandoff(SysBase, &hosts, &plan, &timer, 1, &units) && units && units->next);
    CHECK(!beginDmarHandoff(SysBase, &hosts, &plan, &timer, 1, &units));
    CHECK(!checkDmarHandoff(&hosts, units, &timer, 1));
    CHECK(!checkPciHandoff(&hosts));
    CHECK(!clearHandoffMaster(&child, 2) && endpoint[4] == 6);
    endpoint[4] = 2;
    CHECK(!checkPciHandoffStart(&hosts));
    CHECK(!checkPciHandoff(&hosts));
    struct Node* owner = (struct Node*)&child;
    CHECK(setCatalogOwner(&hosts.catalog, &child.board, owner));
    CHECK(!checkPciHandoff(&hosts));
    CHECK(!clearHandoffMaster(&child, 2) && !child.handoff_owner);

    endpoint[4] = 6;
    CHECK(!clearHandoffMaster(&child, 6));
    CHECK(!clearHandoffMaster(&child, 0));
    CHECK(!clearHandoffMaster(&child, 0x10002));
    endpoint[20] = 2;
    CHECK(!clearHandoffMaster(&child, 2));
    endpoint[20] = 1;
    endpoint[74] = 0x20;
    CHECK(!clearHandoffMaster(&child, 2) && endpoint[4] == 6 && !child.handoff_owner);
    endpoint[74] = 0;
    endpoint[0x126] = 1;
    CHECK(!clearHandoffMaster(&child, 2) && endpoint[4] == 6 && !child.handoff_owner);
    endpoint[0x126] = 0;
    CHECK(clearHandoffMaster(&child, 2) && child.handoff_owner == owner);
    endpoint[0x147] = 0;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[0x147] = 1;
    endpoint[0x100] = endpoint[0x102] = endpoint[0x103] = 0;
    endpoint[0x120] = endpoint[0x122] = 0;
    endpoint[0x140] = endpoint[0x142] = endpoint[0x143] = endpoint[0x147] = 0;
    CHECK(!clearHandoffMaster(&child, 2));
    CHECK(!setCatalogOwner(&hosts.catalog, &child.board, owner));
    CHECK(checkPciHandoff(&hosts));
    CHECK(checkDmarHandoff(&hosts, units, &timer, 1));
    CHECK(!checkDmarHandoff(&hosts, diagnostic, &timer, 1));
    CHECK(!checkDmarHandoff(&hosts, units->next, &timer, 1));
    CHECK(!checkDmarHandoff(&hosts, units, NULL, 0));
    timer.selected = 1;
    CHECK(!checkDmarHandoff(&hosts, units, &timer, 1));
    timer.selected = 0;
    struct DmarUnit* repeated = NULL;
    CHECK(!sampleDmarUnits(SysBase, &plan, &repeated) && !repeated);
    page[0x1f] = 0x80;
    CHECK(!checkDmarHandoff(&hosts, units, &timer, 1));
    page[0x1f] = 0;
    page[4096 + 0x34] = 2;
    CHECK(!checkDmarHandoff(&hosts, units, &timer, 1));
    page[4096 + 0x34] = 0;
    CHECK(checkDmarHandoff(&hosts, units, &timer, 1));

    // Interrupt-only root first, then the PCI unit with two buses.
    // Never release pre-existing storage or keep a partial set.
    fail_at = 2;
    units->next->tables.size = 4096;
    CHECK(!prepareDmarRoots(SysBase, storage, &hosts, units, &timer, 1));
    CHECK(units->next->tables.size == 4096 && !allocated && !released);
    units->next->tables.size = 0;
    timer.selected = 1;
    CHECK(!prepareDmarRoots(SysBase, storage, &hosts, units, &timer, 1));
    CHECK(!allocated && !released);
    timer.selected = 0;

    fail_at = 1;
    CHECK(!prepareDmarRoots(SysBase, storage, &hosts, units, &timer, 1));
    CHECK(allocated == 1 && released == 1 && !units->tables.address && !units->next->tables.address);

    // A new fault on the first unit during the second allocation must
    // discard both tables, including the otherwise valid PCI root.
    allocated = released = 0;
    fail_at = 2;
    change = page + 4096 + 0x34;
    CHECK(!prepareDmarRoots(SysBase, storage, &hosts, units, &timer, 1));
    CHECK(allocated == 2 && released == 2 && !units->tables.address && !units->next->tables.address);
    *change = 0;
    change = NULL;

    // Both allocations succeeded, but the second root cannot be built
    // if two groups claim the same requester.
    allocated = released = 0;
    last.route.requester = 0;
    CHECK(!prepareDmarRoots(SysBase, storage, &hosts, units, &timer, 1));
    CHECK(allocated == 2 && released == 2 && !units->tables.address && !units->next->tables.address);
    last.route.requester = 0x200;

    allocated = released = 0;
    CHECK(prepareDmarRoots(SysBase, storage, &hosts, units, &timer, 1));
    CHECK(units->tables.size == 4096 && units->next->tables.size == 5 * 4096);
    CHECK(!prepareDmarRoots(SysBase, storage, &hosts, units, &timer, 1));
    CHECK(allocated == 2 && !released && units->tables.address && units->next->tables.address);
    result = testDmarDrain(&hosts, units, &timer, page);
    if (result) {
        goto done;
    }

    // Reusing the owner pointer must not revive the old driver's stop.
    CHECK(setCatalogOwner(&hosts.catalog, &child.board, NULL));
    CHECK(setCatalogOwner(&hosts.catalog, &child.board, owner));
    CHECK(!checkPciHandoff(&hosts) && !child.handoff_owner);
    CHECK(!checkDmarHandoff(&hosts, units, &timer, 1));
    CHECK(setCatalogOwner(&hosts.catalog, &child.board, NULL));
    CHECK(obtainCatalogCard(SysBase, &hosts.catalog, &child.board));
    endpoint[4] = 6;
    CHECK(clearHandoffMaster(&child, 2) && checkPciHandoff(&hosts));
    releaseCatalogCard(SysBase, &hosts.catalog, &child.board);
    CHECK(obtainCatalogCard(SysBase, &hosts.catalog, &child.board));
    CHECK(!checkPciHandoff(&hosts) && !child.handoff_owner);
    endpoint[4] = 6;
    CHECK(clearHandoffMaster(&child, 2));
    CHECK(checkPciHandoff(&hosts));
    CHECK(child.info.command == 6 && endpoint[4] == 2);
    endpoint[4] = 6;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[4] = 0;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[4] = 2;
    endpoint[74] = 0x20;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[74] = 0;
    endpoint[82] = 1;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[82] = 0;
    endpoint[81] = 64;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[81] = 0;

    // A wide resizable BAR can keep the same address while shrinking.
    endpoint[19] = 0;
    child.resources.bars[0].config = UINT64_C(0x100000004);
    endpoint[0x100] = 0x15;
    endpoint[0x102] = 1;
    endpoint[0x104] = 0x10;
    endpoint[0x106] = 1;
    endpoint[0x108] = 0x20;
    endpoint[0x109] = 12;
    CHECK(!checkPciHandoff(&hosts));
    child.resources.resizable = 1;
    child.resources.bars[0].size = UINT64_C(1) << 32;
    CHECK(checkPciHandoff(&hosts));
    endpoint[0x109] = 0;
    CHECK(!checkPciHandoff(&hosts));
    child.resources.bars[0].size = 1U << 20;
    CHECK(checkPciHandoff(&hosts));
    endpoint[0x100] = endpoint[0x102] = 0;
    CHECK(!checkPciHandoff(&hosts));
    child.resources.resizable = 0;
    endpoint[19] = 0x80;
    child.resources.bars[0].config = UINT64_C(0x180000004);

    // Q35 AMD-Vi links MSI -> HT -> MSI -> Secure Device. Both MSI
    // controls must be disabled. Never select one of them for programming.
    endpoint[52] = 0x60;
    endpoint[0x60] = 5;
    endpoint[0x61] = 0x5c;
    endpoint[0x62] = 0x80;
    endpoint[0x5c] = 8;
    endpoint[0x5d] = 0x58;
    endpoint[0x58] = 5;
    endpoint[0x59] = 0x40;
    endpoint[0x40] = 0x0f;
    endpoint[0x41] = 0;

    struct PciProbe probe = {.config = &second.config, .device = 0x200};
    ULONG offset, available;

    CHECK(!prepareProbe(&probe));
    CHECK(!readBarCapability(&second.config, 0x200, 5, &offset, &available));
    CHECK(findCapability(&second.config, 0x200, 5) == 0x60);
    CHECK(checkPciHandoff(&hosts));
    endpoint[0x62] |= 1;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[0x62] &= ~1;
    endpoint[0x5a] = 1;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[0x5a] = 0;
    endpoint[0x41] = 0x60;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[0x41] = 0;
    endpoint[0x58] = 0x11;
    endpoint[0x5b] = 0x80;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[0x5b] = 0;
    CHECK(checkPciHandoff(&hosts));

    // The old mappings cannot be reused if either half moved during
    // shutdown. An unrelated decoder could overlap them as well.
    endpoint[20] = 2;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[20] = 1;
    endpoint[19] = 0x90;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[19] = 0x80;
    bridge[19] = 0x80;
    CHECK(!checkPciHandoff(&hosts));
    bridge[19] = 0;
    endpoint[0x33] = 0x40;
    CHECK(!checkPciHandoff(&hosts));
    child.resources.disabled_rom = 0x40000000;
    CHECK(checkPciHandoff(&hosts));
    child.resources.sata_layout = 0x80;
    endpoint[0x9c] = 1;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[0x9c] = 0;
    CHECK(checkPciHandoff(&hosts));

    // New function, configuration retry, removal and replacement.
    endpoint[4096] = 0x34;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[4096] = 1;
    endpoint[4097] = 0;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[4096] = endpoint[4097] = 0xff;
    endpoint[0] = endpoint[1] = 0xff;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[0] = 0x34;
    endpoint[1] = 0x12;
    endpoint[8] = 1;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[8] = 0;
    endpoint[14] = 0;
    CHECK(!checkPciHandoff(&hosts));
    endpoint[14] = 0x80;

    bridge[4] = 4;
    CHECK(!checkPciHandoff(&hosts));
    bridge[4] = 0;
    bridge[25] = 1;
    CHECK(!checkPciHandoff(&hosts));
    bridge[25] = 0;
    --second.config.size;
    CHECK(!checkPciHandoff(&hosts));
    ++second.config.size;
    --hosts.catalog.count;
    CHECK(!checkPciHandoff(&hosts));
    ++hosts.catalog.count;
    child.interrupt_type = 1;
    CHECK(!checkPciHandoff(&hosts));
    child.interrupt_type = 0;
    hosts.shared_dma.allocations = (struct PciDmaAllocation*)&hosts;
    CHECK(!checkPciHandoff(&hosts));
    hosts.shared_dma.allocations = NULL;
    CHECK(checkPciHandoff(&hosts));
    freeDmarUnits(SysBase, units);
    units = NULL;
    CHECK(released == 2);
done:
    freeDmarUnits(SysBase, diagnostic);
    freeDmarUnits(SysBase, units);
    freePciData(SysBase, bridge, 2 * size);
    return result;
}
