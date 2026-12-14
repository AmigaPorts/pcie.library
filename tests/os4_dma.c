/* SPDX-License-Identifier: MPL-2.0 */
#include "host.h"

#include <exec/exec.h>
#include <interfaces/exec.h>
#include <stdlib.h>
#include <string.h>

#ifndef __amigaos4__
#error Build with the AmigaOS 4 SDK
#endif

#define CHECK(test) do { if (!(test)) { return __LINE__; } } while (0)

static struct MMUIFace mmu;
static struct ExecBase sys;
static ULONG page_size = 4096;
static ULONG physical_start = 0x02000000;
static ULONG active, interfaces, skipped, denied;
static UBYTE arena[80 * 1024] __attribute__((aligned(8192)));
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
        tags[3].ti_Tag != AVT_Alignment || tags[3].ti_Data != 64 ||
        tags[4].ti_Tag != AVT_PhysicalAlignment || tags[4].ti_Data != 64 ||
        tags[5].ti_Tag != AVT_ClearWithValue || tags[5].ti_Data ||
        tags[6].ti_Tag != TAG_DONE || size % 64 || size > sizeof(arena) - 64 || buffer) {
        abort();
    }

    if (fail_data) {
        return NULL;
    }

    ++active;
    buffer = arena + 64;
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

    return (ULONG)page == denied ? MEMATTRF_NOT_MAPPED : MEMATTRF_READ_WRITE | MEMATTRF_CHANGED;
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

    struct PciDmaRange range = {physical_start, sizeof(arena), 0x90000000};
    struct PciDmaRange other = {physical_start, sizeof(arena), 0x70000000};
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

    memset(arena, 0x5a, sizeof(arena));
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
    CHECK(lookups && !supervisor);
    return 0;
}
