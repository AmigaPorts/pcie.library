/* SPDX-License-Identifier: MPL-2.0 */
#include "config_mapping.h"
#include "host.h"
#include "region.h"
#include "attributes.h"

#include <exec/exec.h>
#include <interfaces/exec.h>
#include <libraries/pcitags.h>
#include <string.h>
#include <stdlib.h>

#ifndef __amigaos4__
#error Build with the AmigaOS 4 SDK
#endif

// A process exit code may be truncated to eight bits.
#define CHECK(test) do { if (!(test)) { return (__LINE__ & 255) ? __LINE__ : 255; } } while (0)

static struct MMUIFace mmu;
static struct ExecBase sys;
static ULONG page_size, acquired, released, queries, maps, unmaps;
static APTR pages[4];
static APTR borrowed;
static ULONG borrowed_flags;
static BOOL missing, wrong_physical, fail_map, fail_allocate;
static BOOL supervisor;

static APTR allocate(struct ExecIFace* self, uint32 bytes, const struct TagItem* tags)
{
    (void)self;
    if (fail_allocate || tags[0].ti_Tag != AVT_Type || tags[0].ti_Data != MEMF_SHARED ||
        tags[1].ti_Tag != AVT_ClearWithValue || tags[1].ti_Data != 0) {
        return NULL;
    }

    return calloc(1, bytes);
}

static void release(struct ExecIFace* self, APTR memory)
{
    (void)self;
    free(memory);
}

static void cpuInfo(struct ExecIFace* self, const struct TagItem* tags)
{
    (void)self;
    if (tags[0].ti_Tag == GCIT_CPUPageSize && tags[1].ti_Tag == TAG_DONE) {
        *(ULONG*)tags[0].ti_Data = page_size;
    }
}

static struct Interface* obtain(struct ExecIFace* self, struct Library* library, CONST_STRPTR name,
    ULONG version, const struct TagItem* tags)
{
    (void)self;
    if (missing || library != &sys.LibNode || strcmp(name, "MMU") || version != 1 || tags) {
        return NULL;
    }

    ++acquired;
    return (struct Interface*)&mmu;
}

static void drop(struct ExecIFace* self, struct Interface* interface)
{
    (void)self;
    if (interface == (struct Interface*)&mmu) {
        ++released;
    }
}

static ULONG attributes(struct MMUIFace* self, APTR page, ULONG flags)
{
    ++queries;
    if (self != &mmu || flags || ((uintptr_t)page & (page_size - 1))) {
        return MEMATTRF_NOT_MAPPED;
    }

    if (page == borrowed) {
        return borrowed_flags;
    }

    for (unsigned i = 0; i < 4; ++i) {
        if (pages[i] == page) {
            return MEMATTRF_CACHEINHIBIT | MEMATTRF_GUARDED | MEMATTRF_READ_WRITE | MEMATTRF_REFERENCED;
        }
    }

    return MEMATTRF_NOT_MAPPED;
}

static BOOL map(struct MMUIFace* self, APTR address, APTR target, ULONG size, ULONG flags)
{
    if (!supervisor) {
        abort();
    }

    if (fail_map || self != &mmu || address != target || address == borrowed || size != page_size ||
        flags != (MEMATTRF_GUARDED | MEMATTRF_CACHEINHIBIT | MEMATTRF_READ_WRITE)) {
        return FALSE;
    }

    for (unsigned i = 0; i < 4; ++i) {
        if (!pages[i]) {
            pages[i] = address;
            ++maps;
            return TRUE;
        }
    }

    return FALSE;
}

static void unmap(struct MMUIFace* self, APTR address, ULONG size)
{
    if (!supervisor || self != &mmu || size != page_size || address == borrowed) {
        abort();
    }

    for (unsigned i = 0; i < 4; ++i) {
        if (pages[i] == address) {
            pages[i] = NULL;
            ++unmaps;
            return;
        }
    }
    abort();
}

static unsigned lookups;

static APTR superState(struct ExecIFace* self)
{
    if (supervisor) {
        return NULL;
    }

    supervisor = TRUE;
    return self;
}

static void userState(struct ExecIFace* self, APTR stack)
{
    if (!supervisor || stack != self) {
        abort();
    }

    supervisor = FALSE;
}

static APTR physical(struct MMUIFace* self, APTR page)
{
    if (!supervisor) {
        abort();
    }

    ++lookups;
    (void)self;
    return wrong_physical ? (APTR)((uintptr_t)page ^ page_size) : page;
}

static int checkHighBar(struct PciConfig* config)
{
    struct PciDevice device = {
        .config = config,
        .resources_prepared = TRUE,
        .resources.count = 6,
        .resources.bars[4] = { .config = 0x180000004ULL, .address = 0x180000000ULL, .size = 16384 },
        .mappings.bars[4] = 0xf3000000
    };
    struct PciCatalog catalog = { .first = &device, .last = &device, .count = 1 };
    struct PciMemoryWindow window = {0};
    ULONG address = 1;
    const struct TagItem tags[] = {
        { PRM_MemoryAddr4, (ULONG)&address },
        { TAG_DONE, 0 }
    };
    ULONG before = queries;
    uint64_t bus;

    device.board.base_address[4] = 0x10000000;
    CHECK(getCatalogAttrs(&catalog, &device.board, &window, tags) == 1);
    CHECK(!address && queries == before);

    device.board.base_address[4] = device.mappings.bars[4];
    fail_map = TRUE;
    CHECK(getCatalogAttrs(&catalog, &device.board, &window, tags) == 1);
    CHECK(!address && maps == unmaps);
    fail_map = FALSE;

    CHECK(getCatalogAttrs(&catalog, &device.board, &window, tags) == 1);
    CHECK(address == 0xf3000000 && maps == unmaps + 4);
    CHECK(deviceBarToBus(&catalog, &device.board, address, &bus) && bus == 0x180000000ULL);
    CHECK(getCatalogAttrs(&catalog, &device.board, &window, tags) == 1);
    CHECK(address == 0xf3000000 && maps == unmaps + 4);
    return 0;
}

static int checkBarRegions(struct PciConfig* config)
{
    struct PciDevice device = {
        .config = config,
        .resources_prepared = TRUE,
        .resources.count = 6,
        .resources.bars[4] = { .config = 1, .address = 0xc040, .size = 32 },
        .resources.bars[5] = { .address = 0x80000000, .size = 0x10000 },
        .mappings.bars[4] = 0xfe00c040,
        .mappings.bars[5] = 0xa0000000
    };
    struct PciCatalog catalog = { .first = &device, .last = &device, .count = 1 };
    struct pci_dev* board = &device.board;
    struct pci_dev foreign = {0};
    ULONG before = queries;

    struct Node owner = { .ln_Name = "sata.device" };

    CHECK(setCatalogOwner(&catalog, board, &owner));
    CHECK(!freeCatalog(&sys, &catalog));
    CHECK(catalog.first == &device && catalog.count == 1);
    CHECK(setCatalogOwner(&catalog, board, NULL));

    CHECK(!obtainDeviceRegion(&catalog, &foreign, 0x80000000, 4));
    CHECK(!obtainDeviceRegion(&catalog, board, 0xc040, 4));
    CHECK(!obtainDeviceRegion(&catalog, board, 0x8000ffff, 2));
    CHECK(obtainDeviceRegion(&catalog, board, 0x80010000, 0) == (APTR)0xa0010000);
    CHECK(!mapBarRegion(config, 0xfffffffe, 4));
    CHECK(!mapBarRegion(config, (ULONG)config->address - 1, 2));
    CHECK(!mapBarRegion(config, 1, 1));
    CHECK(queries == before);

    fail_allocate = TRUE;
    CHECK(!obtainDeviceRegion(&catalog, board, 0x80000000, 4));
    CHECK(maps == unmaps);
    fail_allocate = FALSE;

    // A conflicting second page must unwind the first, even for an
    // unaligned request spanning just two bytes.
    borrowed = (APTR)0xa0001000;
    borrowed_flags = MEMATTRF_READ_WRITE;
    CHECK(!obtainDeviceRegion(&catalog, board, 0x80000fff, 2));
    CHECK(maps == unmaps);

    borrowed_flags |= MEMATTRF_GUARDED | MEMATTRF_CACHEINHIBIT;
    CHECK(obtainDeviceRegion(&catalog, board, 0x80000fff, 0x1002) == (APTR)0xa0000fff);
    CHECK(maps == unmaps + 2);
    before = maps;
    CHECK(obtainDeviceRegion(&catalog, board, 0x80000010, 0x2000) == (APTR)0xa0000010);
    CHECK(maps == before);

    // The mock has room for only four owned pages. A later failed extension
    // must keep both previous runs intact and release all newly mapped pages.
    CHECK(!obtainDeviceRegion(&catalog, board, 0x80002000, 0x4000));
    CHECK(maps == unmaps + 2);
    before = maps;
    CHECK(obtainDeviceRegion(&catalog, board, 0x80000000, 0x3000) == (APTR)0xa0000000);
    CHECK(maps == before);
    return 0;
}

int main(void)
{
    static struct ExecIFace exec = {
        .SuperState = superState, .UserState = userState,
        .GetCPUInfo = cpuInfo,
        .GetInterface = obtain,
        .DropInterface = drop,
        .AllocVecTagList = allocate,
        .FreeVec = release
    };
    struct PciConfig config = { .address = (APTR)0xfff00000, .size = 0x100000, .first_bus = 255, .last_bus = 255 };

    sys.MainInterface = (struct Interface*)&exec;
    mmu.GetMemoryAttrs = attributes;
    mmu.GetPhysicalAddress = physical;
    mmu.MapMemory = map;
    mmu.UnmapMemory = unmap;

    CHECK(!openConfigMapping(&sys, &config));
    page_size = 6000;
    CHECK(!openConfigMapping(&sys, &config));
    page_size = 4096;
    missing = TRUE;
    CHECK(!openConfigMapping(&sys, &config));
    CHECK(!acquired && !released && !queries);

    missing = FALSE;
    fail_allocate = TRUE;
    CHECK(!openConfigMapping(&sys, &config));
    CHECK(acquired == released && !config.mapping);
    fail_allocate = FALSE;
    config.first_bus = 254;
    CHECK(!openConfigMapping(&sys, &config));
    config.size = 0x200000;
    CHECK(!openConfigMapping(&sys, &config));
    config.address = (APTR)0xffe00000;
    CHECK(openConfigMapping(&sys, &config));
    CHECK(!openConfigMapping(&sys, &config));
    CHECK(!mapConfigPage(&config, config.size));
    CHECK(!queries);

    borrowed = (APTR)config.address;
    borrowed_flags = MEMATTRF_GUARDED | MEMATTRF_READ_WRITE;
    CHECK(!mapConfigPage(&config, 0));
    borrowed_flags = MEMATTRF_CACHEINHIBIT | MEMATTRF_READ_WRITE;
    CHECK(!mapConfigPage(&config, 0));
    borrowed_flags = MEMATTRF_CACHEINHIBIT | MEMATTRF_GUARDED | MEMATTRF_READ_ONLY;
    CHECK(!mapConfigPage(&config, 0));
    borrowed_flags = MEMATTRF_CACHEINHIBIT | MEMATTRF_GUARDED | MEMATTRF_READ_WRITE;
    CHECK(mapConfigPage(&config, 0));
    discardConfigPage(&config, 0xfe00, 8);
    wrong_physical = TRUE;
    CHECK(!mapConfigPage(&config, 0));
    CHECK(!maps && !unmaps);

    CHECK(!mapConfigPage(&config, 4096));
    CHECK(maps == 1 && unmaps == 1);
    wrong_physical = FALSE;
    fail_map = TRUE;
    CHECK(!mapConfigPage(&config, 4096));
    CHECK(maps == unmaps && !supervisor);
    fail_map = FALSE;
    supervisor = TRUE;
    CHECK(mapConfigPage(&config, config.size - 1));
    CHECK(mapConfigPage(&config, config.size - 4));
    CHECK(maps == 2);
    discardConfigPage(&config, 0xffff, 1);
    CHECK(maps == unmaps && supervisor);
    supervisor = FALSE;

    int result = checkBarRegions(&config);
    if (result) {
        return result;
    }

    closeConfigMapping(&config);
    closeConfigMapping(&config);
    CHECK(!config.mapping && maps == unmaps && acquired == released);

    CHECK(openConfigMapping(&sys, &config));
    result = checkHighBar(&config);
    if (result) {
        return result;
    }

    closeConfigMapping(&config);
    CHECK(maps == unmaps && acquired == released);

    page_size = 8192;
    CHECK(openConfigMapping(&sys, &config));
    CHECK(mapConfigPage(&config, 8192));
    discardConfigPage(&config, 0xfe02, 1);
    CHECK(maps == unmaps + 1);
    CHECK(mapConfigPage(&config, 12288));
    CHECK(mapConfigPage(&config, 16384));
    CHECK(mapConfigPage(&config, config.size - 1));
    CHECK(maps == unmaps + 3);

    struct PciDevice last = { .config = &config, .info.function.device = 0xffff };
    struct PciDevice first = { .config = &config, .info.function.device = 0xfe03, .next = &last };
    struct PciCatalog catalog = { .first = &first, .last = &last, .count = 2 };

    trimConfigMapping(&config, &catalog);
    CHECK(maps == unmaps + 2);
    CHECK(mapConfigPage(&config, 12288));
    CHECK(mapConfigPage(&config, config.size - 1));
    CHECK(maps == unmaps + 2);

    // Both halves of an 8 KiB page can belong to distinct small BARs.
    CHECK(mapBarRegion(&config, 0x90000000, 4096));
    CHECK(mapBarRegion(&config, 0x90001000, 4096));
    CHECK(maps == unmaps + 3);
    trimConfigMapping(&config, NULL);
    CHECK(maps == unmaps + 1);
    closeConfigMapping(&config);
    CHECK(maps == unmaps && acquired == released);

    config.address = (APTR)0xb0000000;
    CHECK(openConfigMapping(&sys, &config));
    CHECK(mapBarRegion(&config, 0xffffe000, 8192));
    CHECK(maps == unmaps + 1);
    closeConfigMapping(&config);
    CHECK(maps == unmaps && acquired == released);
    CHECK(lookups && !supervisor);
    return 0;
}
