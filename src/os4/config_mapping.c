/* SPDX-License-Identifier: MPL-2.0 */
#include "config_mapping.h"
#include "catalog.h"
#include "pci_memory.h"
#include <interrupt/mmio.h>

struct BarPages {
    struct BarPages* next;
    ULONG start;
    ULONG count;
};

struct ConfigMapping {
    struct BarPages* bars;
    struct ExecBase* sys;
    struct MMUIFace* mmu;
    ULONG page_size;
    ULONG page_count;
    UBYTE owned[];
};

static ULONG mappingSize(ULONG pages)
{
    return sizeof(struct ConfigMapping) + (pages + 7) / 8;
}

BOOL openConfigMapping(struct ExecBase* sys, struct PciConfig* config)
{
    if (!sys || !sys->MainInterface || !config || config->mapping || !config->address ||
        config->last_bus < config->first_bus) {
        return FALSE;
    }

    uintptr_t start = (uintptr_t)config->address;
    ULONG length = ((ULONG)config->last_bus - config->first_bus + 1) << 20;

    if (length > config->size || length - 1 > (uintptr_t)-1 - start) {
        return FALSE;
    }

    struct ExecIFace* exec = (struct ExecIFace*)sys->MainInterface;
    ULONG page_size = 0;
    const struct TagItem tags[] = {
        { GCIT_CPUPageSize, (ULONG)&page_size },
        { TAG_DONE, 0 }
    };

    // An ECAM function spans 4 KiB. Never map beyond the described buses.
    exec->GetCPUInfo(tags);
    if (page_size < 4096 || (page_size & (page_size - 1)) || ((start | length) & (page_size - 1))) {
        return FALSE;
    }

    struct MMUIFace* mmu = (struct MMUIFace*)exec->GetInterface(&sys->LibNode, "MMU", 1, NULL);
    if (!mmu) {
        return FALSE;
    }

    ULONG pages = length / page_size;
    struct ConfigMapping* mapping = allocatePciData(sys, mappingSize(pages), TRUE);

    if (!mapping) {
        exec->DropInterface((struct Interface*)mmu);
        return FALSE;
    }

    mapping->sys = sys;
    mapping->mmu = mmu;
    mapping->page_size = page_size;
    mapping->page_count = pages;
    config->mapping = mapping;
    return TRUE;
}

// Classic Exec needs supervisor access when changing page table entries.
// Calls from disk-loaded monitor drivers can arrive in user mode.
static BOOL mapPage(struct ConfigMapping* mapping, APTR page, ULONG attributes)
{
    struct ExecIFace* exec = (struct ExecIFace*)mapping->sys->MainInterface;
    APTR stack = exec->SuperState();
    BOOL mapped = mapping->mmu->MapMemory(page, page, mapping->page_size, attributes);

    if (stack) {
        exec->UserState(stack);
    }

    return mapped;
}

static void unmapPage(struct ConfigMapping* mapping, APTR page)
{
    struct ExecIFace* exec = (struct ExecIFace*)mapping->sys->MainInterface;
    APTR stack = exec->SuperState();

    mapping->mmu->UnmapMemory(page, mapping->page_size);

    if (stack) {
        exec->UserState(stack);
    }
}

static BOOL acquirePage(struct ConfigMapping* mapping, APTR page, BOOL* acquired)
{
    // Borrow compatible mappings. Never change attributes or replace a page
    // owned by Exec or another driver.
    struct MMUIFace* mmu = mapping->mmu;
    const ULONG required = MEMATTRF_READ_WRITE | MEMATTRF_CACHEINHIBIT | MEMATTRF_GUARDED;
    const ULONG mask = MEMATTRF_NOT_MAPPED | MEMATTRF_RW_MASK | MEMATTRF_CACHEINHIBIT | MEMATTRF_GUARDED;
    ULONG attributes = mmu->GetMemoryAttrs(page, 0);
    *acquired = attributes == MEMATTRF_NOT_MAPPED;

    if (*acquired) {
        if (!mapPage(mapping, page, required)) {
            return FALSE;
        }

        attributes = mmu->GetMemoryAttrs(page, 0);
    }

    struct ExecIFace* exec = (struct ExecIFace*)mapping->sys->MainInterface;
    if ((attributes & mask) != required || !identityIoPage(exec, mmu, page, !*acquired)) {
        if (*acquired) {
            unmapPage(mapping, page);
        }
        return FALSE;
    }

    return TRUE;
}

BOOL mapConfigPage(const struct PciConfig* config, ULONG offset)
{
    struct ConfigMapping* mapping = config->mapping;

    if (!mapping || offset >= mapping->page_count * mapping->page_size) {
        return FALSE;
    }

    ULONG index = offset / mapping->page_size;
    UBYTE bit = 1U << (index & 7);
    UBYTE* owned = &mapping->owned[index >> 3];

    if (*owned & bit) {
        return TRUE;
    }

    APTR page = (APTR)(config->address + index * mapping->page_size);
    BOOL acquired;

    if (!acquirePage(mapping, page, &acquired)) {
        return FALSE;
    }

    if (acquired) {
        *owned |= bit;
    }

    return TRUE;
}

static void releaseBarPages(struct ConfigMapping* mapping, struct BarPages* keep)
{
    while (mapping->bars != keep) {
        struct BarPages* run = mapping->bars;
        mapping->bars = run->next;

        for (ULONG i = 0; i < run->count; ++i) {
            APTR page = (APTR)(run->start + i * mapping->page_size);

            unmapPage(mapping, page);
        }

        freePciData(mapping->sys, run, sizeof(*run));
    }
}

BOOL mapBarRegion(const struct PciConfig* config, ULONG address, ULONG size)
{
    if (!config || !config->mapping || !size || size - 1 > UINT32_MAX - address) {
        return FALSE;
    }

    struct ConfigMapping* mapping = config->mapping;
    ULONG mask = mapping->page_size - 1;
    ULONG first = address & ~mask;
    ULONG last = (address + size - 1) & ~mask;
    ULONG ecam = (ULONG)config->address;

    if (!first || (last >= ecam && first <= ecam + (mapping->page_count - 1) * mapping->page_size)) {
        return FALSE;
    }

    // Adjacent BARs and overlapping requests can share a page. Only track runs
    // created by this request, so rollback never removes an earlier mapping.
    struct BarPages* keep = mapping->bars;
    struct BarPages* run = NULL;

    for (ULONG page = first; ; page += mapping->page_size) {
        BOOL acquired;

        if (!acquirePage(mapping, (APTR)page, &acquired)) {
            releaseBarPages(mapping, keep);
            return FALSE;
        }

        if (!acquired) {
            run = NULL;
        } else {
            if (!run) {
                run = allocatePciData(mapping->sys, sizeof(*run), TRUE);
                if (!run) {
                    unmapPage(mapping, (APTR)page);
                    releaseBarPages(mapping, keep);
                    return FALSE;
                }

                run->start = page;
                run->next = mapping->bars;
                mapping->bars = run;
            }

            ++run->count;
        }

        if (page == last) {
            return TRUE;
        }
    }
}

static void releasePage(const struct PciConfig* config, ULONG index)
{
    struct ConfigMapping* mapping = config->mapping;
    UBYTE bit = 1U << (index & 7);
    UBYTE* owned = &mapping->owned[index >> 3];

    if (*owned & bit) {
        APTR page = (APTR)(config->address + index * mapping->page_size);

        unmapPage(mapping, page);
        *owned &= ~bit;
    }
}

void discardConfigPage(const struct PciConfig* config, ULONG device, unsigned absent_functions)
{
    struct ConfigMapping* mapping = config->mapping;
    ULONG first = (ULONG)config->first_bus << 8;

    if (!mapping || device < first || device >> 8 > config->last_bus) {
        return;
    }

    // A larger page may also cover functions that are still in use.
    ULONG offset = (device - first) << 12;

    if (!(offset & (mapping->page_size - 1)) && absent_functions >= (mapping->page_size >> 12)) {
        releasePage(config, offset / mapping->page_size);
    }
}

void trimConfigMapping(struct PciConfig* config, const struct PciCatalog* catalog)
{
    struct ConfigMapping* mapping = config->mapping;
    const struct PciDevice* device = catalog ? catalog->first : NULL;

    // appendCatalog adds each host's functions in ascending bus/devfn order.
    // Release pages visited only to check for absent slots after enumeration.
    for (ULONG index = 0; index < mapping->page_count; ++index) {
        UBYTE bit = 1U << (index & 7);
        UBYTE* owned = &mapping->owned[index >> 3];

        if (!(*owned & bit)) {
            continue;
        }

        ULONG offset = index * mapping->page_size;
        ULONG first = ((ULONG)config->first_bus << 8) + (offset >> 12);

        while (device && (device->config != config || device->info.function.device < first)) {
            device = device->next;
        }

        if (device && device->info.function.device < first + (mapping->page_size >> 12)) {
            continue;
        }

        releasePage(config, index);
    }
}

void closeConfigMapping(struct PciConfig* config)
{
    struct ConfigMapping* mapping = config->mapping;
    if (!mapping) {
        return;
    }

    struct ExecIFace* exec = (struct ExecIFace*)mapping->sys->MainInterface;

    releaseBarPages(mapping, NULL);
    trimConfigMapping(config, NULL);
    exec->DropInterface((struct Interface*)mapping->mmu);
    freePciData(mapping->sys, mapping, mappingSize(mapping->page_count));
    config->mapping = NULL;
}
