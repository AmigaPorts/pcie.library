/* SPDX-License-Identifier: MPL-2.0 */
#include "dma_mapping.h"
#include "host.h"

#include <exec/exec.h>
#include <interfaces/exec.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef __amigaos4__
#error Build with the AmigaOS 4 SDK
#endif

// A process exit code may be truncated to eight bits.
#define CHECK(test) do { if (!(test)) { return (__LINE__ & 255) ? __LINE__ : 255; } } while (0)

static struct MMUIFace mmu;
static struct ExecBase sys;
static ULONG page_size = 4096;
static ULONG alignment = 64;
static ULONG physical_start = 0x02000000;
static ULONG active, interfaces, skipped, denied;
static ULONG denied_attrs = MEMATTRF_NOT_MAPPED;
enum { ARENA_SIZE = 80 * 1024, ARENA_ALIGN = 8192 };
static UBYTE* arena;
static UBYTE* buffer;
static BOOL fail_data, fail_record, fail_mmu;

static APTR allocate(struct ExecIFace* self, uint32 size, const struct TagItem* tags)
{
    (void)self;
    if (tags[0].ti_Tag != AVT_Type || tags[0].ti_Data != MEMF_SHARED) {
        abort();
    }

    if (tags[1].ti_Tag == TAG_DONE) {
        if (fail_record) {
            return NULL;
        }

        ++active;
        return malloc(size);
    }

    if (tags[1].ti_Tag != AVT_Lock || !tags[1].ti_Data ||
        tags[2].ti_Tag != AVT_Contiguous || !tags[2].ti_Data ||
        tags[3].ti_Tag != AVT_Alignment || tags[3].ti_Data != alignment ||
        tags[4].ti_Tag != AVT_PhysicalAlignment || tags[4].ti_Data != alignment ||
        tags[5].ti_Tag != AVT_ClearWithValue || tags[5].ti_Data ||
        tags[6].ti_Tag != TAG_DONE || size % alignment || size > ARENA_SIZE - alignment || buffer) {
        abort();
    }

    if (fail_data) {
        return NULL;
    }

    ++active;
    buffer = arena + alignment;
    memset(buffer, 0, size);
    return buffer;
}

static void release(struct ExecIFace* self, APTR address)
{
    (void)self;
    if (!active || !address) {
        abort();
    }
    --active;

    if (address == buffer) {
        buffer = NULL;
    } else {
        free(address);
    }
}

static void cpuInfo(struct ExecIFace* self, const struct TagItem* tags)
{
    (void)self;
    if (tags[0].ti_Tag != GCIT_CPUPageSize || tags[1].ti_Tag != TAG_DONE) {
        abort();
    }

    *(ULONG*)tags[0].ti_Data = page_size;
}

static struct Interface* obtain(struct ExecIFace* self, struct Library* library, CONST_STRPTR name,
    ULONG version, const struct TagItem* tags)
{
    (void)self;
    if (fail_mmu || library != &sys.LibNode || strcmp(name, "MMU") || version != 1 || tags) {
        return NULL;
    }

    ++interfaces;
    return (struct Interface*)&mmu;
}

static void drop(struct ExecIFace* self, struct Interface* interface)
{
    (void)self;
    if (interface != (struct Interface*)&mmu || !interfaces) {
        abort();
    }
    --interfaces;
}

static ULONG attributes(struct MMUIFace* self, APTR page, ULONG flags)
{
    if (self != &mmu || flags || !interfaces || !buffer || ((ULONG)page & (page_size - 1))) {
        abort();
    }

    return (ULONG)page == denied ? denied_attrs : MEMATTRF_READ_WRITE | MEMATTRF_CHANGED;
}

static BOOL supervisor;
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
    ULONG offset = (ULONG)page - (ULONG)arena;

    return (APTR)(physical_start + offset + ((ULONG)page == skipped ? page_size : 0));
}

int main(void)
{
    // The loaded data segment may not retain the ELF section alignment.
    static UBYTE storage[ARENA_SIZE + ARENA_ALIGN - 1];
    arena = (UBYTE*)(((uintptr_t)storage + ARENA_ALIGN - 1) & ~(uintptr_t)(ARENA_ALIGN - 1));

    static struct ExecIFace exec = {
        .SuperState = superState, .UserState = userState,
        .GetCPUInfo = cpuInfo,
        .GetInterface = obtain,
        .DropInterface = drop,
        .AllocVecTagList = allocate,
        .FreeVec = release
    };
    sys.MainInterface = (struct Interface*)&exec;
    mmu.GetMemoryAttrs = attributes;
    mmu.GetPhysicalAddress = physical;

    struct PciDmaRange range = {physical_start, ARENA_SIZE, 0x90000000};
    struct PciDmaRange other = {physical_start, ARENA_SIZE, 0x70000000};
    struct PciHost second = { .dma = {&other, 1, 64, NULL} };
    struct PciHost first = { .dma = {&range, 1, 64, NULL}, .next = &second };
    struct PciDevice b = { .config = &second.config };
    struct PciDevice a = { .config = &first.config, .next = &b };
    struct PciHosts hosts = { .first = &first, .catalog = {&a, &b, 2}, .shared_dma = {&range, 1, 64, NULL} };
    const ULONG size = 65536 + 4096;

    CHECK(!allocateBoardDma(&sys, &hosts, NULL, 0, 0));
    CHECK(!allocateBoardDma(&sys, &hosts, NULL, UINT32_MAX, 0));
    fail_record = TRUE;
    CHECK(!allocateBoardDma(&sys, &hosts, NULL, size, 0));
    fail_record = FALSE;
    fail_data = TRUE;
    CHECK(!allocateBoardDma(&sys, &hosts, NULL, size, 0));
    fail_data = FALSE;
    fail_mmu = TRUE;
    CHECK(!allocateBoardDma(&sys, &hosts, NULL, size, 0));
    fail_mmu = FALSE;
    page_size = 6000;
    CHECK(!allocateBoardDma(&sys, &hosts, NULL, size, 0));
    page_size = 4096;
    skipped = (ULONG)arena + 4096;
    CHECK(!allocateBoardDma(&sys, &hosts, NULL, size, 0));
    skipped = 0;
    denied = (ULONG)arena + size;
    CHECK(!allocateBoardDma(&sys, &hosts, NULL, size, 0));
    denied = 0;
    other.bus = UINT64_C(0x100000000);
    CHECK(!allocateBoardDma(&sys, &hosts, NULL, size, 0));
    other.bus = 0x70000000;
    physical_start = 0xfffff000;
    CHECK(!allocateBoardDma(&sys, &hosts, NULL, size, 0));
    physical_start = 0x04000000;
    CHECK(!allocateBoardDma(&sys, &hosts, NULL, size, 0));
    physical_start = range.logical;
    CHECK(!active && !interfaces && !buffer && dmaMemoryIdle(&hosts.shared_dma));

    // Both endpoints translate correctly even when an interior page of
    // the second host's DMA window resolves to its BAR instead of RAM.
    b.resources_prepared = TRUE;
    b.resources.count = 6;
    b.resources.bars[0] = (struct PciBar){.address = other.bus + 4096, .size = 4096};
    b.mappings.bars[0] = 0xe0000000;
    CHECK(!allocateBoardDma(&sys, &hosts, &a.board, size, 0));
    CHECK(!active && !interfaces && !buffer && dmaMemoryIdle(&hosts.shared_dma));
    b.resources.bars[0].address = other.bus + 0x20000;
    b.mappings.bars[0] = (ULONG)arena + 4096;
    CHECK(!allocateBoardDma(&sys, &hosts, NULL, size, 0));
    CHECK(!active && !interfaces && !buffer && dmaMemoryIdle(&hosts.shared_dma));
    b.mappings.bars[0] = 0xe0000000;
    b.resources.bars[0].address = other.bus + size;
    CHECK(!allocateBoardDma(&sys, &hosts, NULL, size - 63, 0));
    CHECK(!active && !interfaces && !buffer && dmaMemoryIdle(&hosts.shared_dma));
    // Immediately adjacent to the requested bytes is safe.
    APTR adjacent = allocateBoardDma(&sys, &hosts, NULL, size - 64, 0);
    CHECK(adjacent == arena + 64);
    CHECK(releaseBoardDma(&sys, &hosts, NULL, adjacent, 0));
    b.resources_prepared = FALSE;

    memset(arena, 0x5a, ARENA_SIZE);
    UBYTE* ptr = allocateBoardDma(&sys, &hosts, &a.board, size - 1, 0);
    CHECK(ptr == arena + 64 && active == 2 && !interfaces);
    CHECK(!ptr[0] && !ptr[size - 1] && ptr[size] == 0x5a);
    CHECK(!freePciHosts(&sys, &hosts));
    CHECK(boardLogicalToPhysical(&hosts, &a.board, ptr) == (APTR)0x90000040);
    CHECK(boardLogicalToPhysical(&hosts, &b.board, ptr) == (APTR)0x70000040);
    CHECK(boardPhysicalToLogical(&hosts, &b.board, (APTR)0x70000400) == ptr + 960);
    CHECK(!boardPhysicalToLogical(&hosts, &a.board, (APTR)0x70000400));
    CHECK(!boardLogicalToPhysical(&hosts, &a.board, ptr - 1));
    CHECK(!boardLogicalToPhysical(&hosts, &a.board, ptr + size - 1));
    CHECK(!boardPhysicalToLogical(&hosts, &a.board, (APTR)(0x90000040 + size - 1)));
    CHECK(!releaseDmaMemory(&sys, &hosts.shared_dma, ptr, size));
    CHECK(!releaseBoardDma(&sys, &hosts, &a.board, ptr + 1, size));
    CHECK(releaseBoardDma(&sys, &hosts, NULL, ptr, 0));
    CHECK(!releaseBoardDma(&sys, &hosts, NULL, ptr, 0));
    CHECK(!boardLogicalToPhysical(&hosts, &a.board, ptr));
    CHECK(!boardPhysicalToLogical(&hosts, &a.board, (APTR)0x90000040));
    CHECK(!active && !interfaces && !buffer && dmaMemoryIdle(&hosts.shared_dma));

    alignment = page_size;
    first.dma.alignment = second.dma.alignment = hosts.shared_dma.alignment = alignment;

    // The same buffer crosses a 2 MiB boundary on one bus and a 1 GiB
    // boundary on the other. The mock Exec skips one page before the block.
    const ULONG first_boundary = 0x7f400000, second_boundary = 0x80000000;
    range.bus = first_boundary - 3 * page_size;
    other.bus = second_boundary - 3 * page_size;

    // Fail on each page in turn, including the short last page. No part of
    // the rejected block may remain locked or visible to either board.
    const ULONG span = 4 * page_size - 257;
    const ULONG rejected[] = {MEMATTRF_NOT_MAPPED, MEMATTRF_READ_ONLY};
    for (ULONG offset = 0; offset < span; offset += page_size) {
        ULONG page = (ULONG)arena + alignment + offset;

        denied = page;
        for (unsigned i = 0; i < sizeof(rejected) / sizeof(*rejected); ++i) {
            unsigned previous = lookups;
            denied_attrs = rejected[i];
            CHECK(!allocateBoardDma(&sys, &hosts, &a.board, span, 0));
            CHECK(lookups - previous == offset / page_size);
            CHECK(!active && !interfaces && !buffer && !supervisor && dmaMemoryIdle(&hosts.shared_dma));
        }
        denied = 0;

        skipped = page;
        CHECK(!allocateBoardDma(&sys, &hosts, &b.board, span, 0));
        CHECK(!active && !interfaces && !buffer && !supervisor && dmaMemoryIdle(&hosts.shared_dma));
        skipped = 0;

        CHECK(!boardLogicalToPhysical(&hosts, &a.board, arena + alignment));
        CHECK(!boardPhysicalToLogical(&hosts, &b.board, (APTR)((ULONG)other.bus + alignment)));
    }

    // A page-sized reservation must expose only the requested bytes through
    // both address vectors, even when the last page is almost empty.
    const ULONG requests[] = {span, 1, 256, 4095, 4096, 4097, 8192, 8193};
    for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        ULONG bytes = requests[i];
        ULONG reserved = (bytes + alignment - 1) & ~(alignment - 1);
        ULONG bus = (ULONG)other.bus + alignment;

        memset(arena, 0x5a, ARENA_SIZE);
        ptr = allocateBoardDma(&sys, &hosts, NULL, bytes, 0);
        CHECK(ptr == arena + alignment && !interfaces);
        CHECK(ptr[-1] == 0x5a && !ptr[reserved - 1] && ptr[reserved] == 0x5a);

        // The locked CPU page is shared even though the boards see different
        // bus addresses. Only the requested span belongs to this allocation.
        ULONG cpu = physical_start + alignment;
        ULONG mapped = 0;
        CHECK(dmaPhysicalAddress(&hosts.shared_dma, (ULONG)ptr, &mapped));
        CHECK(mapped == cpu && mapped != (ULONG)ptr);
        CHECK(dmaPhysicalAddress(&hosts.shared_dma, (ULONG)ptr + bytes - 1, &mapped));
        CHECK(mapped == cpu + bytes - 1);
        CHECK(!dmaPhysicalAddress(&hosts.shared_dma, (ULONG)ptr + bytes, &mapped));
        CHECK(dmaVirtualAddress(&hosts.shared_dma, cpu + bytes - 1, &mapped));
        CHECK(mapped == (ULONG)ptr + bytes - 1);
        CHECK(!dmaVirtualAddress(&hosts.shared_dma, cpu + bytes, &mapped));

        if (bytes > 2 * page_size) {
            UBYTE* boundary = ptr + 2 * page_size;
            CHECK(dmaPhysicalAddress(&hosts.shared_dma, (ULONG)boundary, &mapped));
            CHECK(mapped == cpu + 2 * page_size);
            CHECK(!dmaVirtualAddress(&hosts.shared_dma, first_boundary, &mapped));
            CHECK(!dmaVirtualAddress(&hosts.shared_dma, second_boundary, &mapped));
            CHECK(!boardPhysicalToLogical(&hosts, &a.board, (APTR)(cpu + 2 * page_size)));
            CHECK(!boardPhysicalToLogical(&hosts, &b.board, (APTR)(cpu + 2 * page_size)));
            CHECK(boardLogicalToPhysical(&hosts, &a.board, boundary) == (APTR)first_boundary);
            CHECK(boardLogicalToPhysical(&hosts, &b.board, boundary) == (APTR)second_boundary);
            CHECK(boardPhysicalToLogical(&hosts, &a.board, (APTR)first_boundary) == boundary);
            CHECK(boardPhysicalToLogical(&hosts, &b.board, (APTR)second_boundary) == boundary);
            CHECK(!boardPhysicalToLogical(&hosts, &a.board, (APTR)second_boundary));
            CHECK(!boardPhysicalToLogical(&hosts, &b.board, (APTR)first_boundary));
        }

        CHECK(boardLogicalToPhysical(&hosts, &b.board, ptr + bytes - 1) == (APTR)(bus + bytes - 1));
        CHECK(boardPhysicalToLogical(&hosts, &b.board, (APTR)(bus + bytes - 1)) == ptr + bytes - 1);
        CHECK(!boardLogicalToPhysical(&hosts, &b.board, ptr + bytes));
        CHECK(!boardPhysicalToLogical(&hosts, &b.board, (APTR)(bus + bytes)));
        CHECK(releaseBoardDma(&sys, &hosts, &a.board, ptr, 0));
        CHECK(!dmaPhysicalAddress(&hosts.shared_dma, (ULONG)ptr, &mapped));
        CHECK(!dmaVirtualAddress(&hosts.shared_dma, cpu, &mapped));
        CHECK(!active && !interfaces && !buffer && dmaMemoryIdle(&hosts.shared_dma));
    }

    CHECK(lookups && !supervisor);
    return 0;
}
