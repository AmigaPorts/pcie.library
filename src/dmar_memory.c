/* SPDX-License-Identifier: MPL-2.0 */
#include "dmar_restart.h"
#include "devicetree_address.h"
#include "tree_client.h"

#include <exec/execbase.h>
#include <exec/memory.h>
#include <proto/exec.h>

// The PC root supplies both cell counts. dtGetRegister validates each
// translated span, including the high cells of two-cell descriptions.
static ULONG rootCells(APTR DeviceTreeBase, APTR root, const char* name)
{
    APTR property = DT_FindProperty(root, (CONST_STRPTR)name);
    if (!property || DT_GetPropLen(property) != 4) {
        return 0;
    }

    const UBYTE* value = DT_GetPropValue(property);
    if (!value || value[0] || value[1] || value[2] || (value[3] != 1 && value[3] != 2)) {
        return 0;
    }
    return value[3];
}

// As in the Classic DMA allocator, keep the free-list walk and AllocAbs
// together. No tree calls or firmware parsing while tasks are excluded.
static APTR claimPages(struct ExecBase* SysBase, ULONG base, ULONG span, ULONG size)
{
    APTR result = NULL;
    Forbid();

    for (struct MemHeader* header = (struct MemHeader*)SysBase->MemList.lh_Head;
         header->mh_Node.ln_Succ && !result; header = (struct MemHeader*)header->mh_Node.ln_Succ) {
        const ULONG required = MEMF_PUBLIC | MEMF_FAST | MEMF_KICK;
        if ((header->mh_Attributes & required) != required) {
            continue;
        }

        for (struct MemChunk* chunk = header->mh_First; chunk; chunk = chunk->mc_Next) {
            uint64_t start = (uintptr_t)chunk;
            uint64_t end = start + chunk->mc_Bytes;
            uint64_t lower = start > base ? start : base;
            uint64_t first = (lower + sizeof(struct MemChunk) + 4095) & ~UINT64_C(4095);
            if (end > (uint64_t)base + span) {
                end = (uint64_t)base + span;
            }
            if (first < end && size <= end - first) {
                APTR allocation = (APTR)(uintptr_t)(first - sizeof(struct MemChunk));
                if (AllocAbs(size + sizeof(struct MemChunk), allocation)) {
                    result = (APTR)(uintptr_t)first;
                    break;
                }
            }
        }
    }

    Permit();
    return result;
}

static APTR claimTableRam(struct ExecBase* SysBase, APTR DeviceTreeBase, APTR ram, APTR chosen,
    const struct DmarUnit* units, ULONG size)
{
    APTR root = DT_GetParent(ram);
    if (!root || DT_GetParent(root) || DT_GetParent(chosen) != root ||
        dtFindCompatible(DeviceTreeBase, root, NULL, "emu68,pc") != root) {
        return NULL;
    }

    APTR reg = DT_FindProperty(ram, (CONST_STRPTR)"reg");
    APTR map = DT_FindProperty(chosen, (CONST_STRPTR)"emu68,multiboot-memory-map");
    ULONG ac = rootCells(DeviceTreeBase, root, "#address-cells");
    ULONG sc = rootCells(DeviceTreeBase, root, "#size-cells");
    ULONG stride = 4 * (ac + sc);
    if (!reg || !map || !ac || !sc || DT_GetPropLen(reg) % stride) {
        return NULL;
    }

    ULONG banks = DT_GetPropLen(reg) / stride;
    uint64_t end = 0;
    for (ULONG i = 0; i < banks; ++i) {
        ULONG base, span;
        if (!dtGetRegister(DeviceTreeBase, ram, i, &base, &span) || base < end ||
            !checkDmarRam(units, DT_GetPropValue(map), DT_GetPropLen(map), base, span)) {
            return NULL;
        }
        end = (uint64_t)base + span;
    }

    // Validate the entire immutable description before reserving any RAM.
    for (ULONG i = 0; i < banks; ++i) {
        ULONG base, span;
        if (!dtGetRegister(DeviceTreeBase, ram, i, &base, &span)) {
            return NULL;
        }
        if (size <= span) {
            APTR pages = claimPages(SysBase, base, span, size);
            if (pages) {
                return pages;
            }
        }
    }
    return NULL;
}

BOOL allocateDmarPages(struct ExecBase* SysBase, APTR DeviceTreeBase, const struct DmarUnit* units,
    ULONG count, struct DmarPages* result)
{
    if (!SysBase || !DeviceTreeBase || !units || !units->handoff || !count || count > UINT32_MAX / 4096 ||
        !result || result->address || result->physical || result->size) {
        return FALSE;
    }

    ULONG size = count * 4096;
    APTR ram = DT_OpenKey((CONST_STRPTR)"/memory");
    APTR chosen = DT_OpenKey((CONST_STRPTR)"/chosen");
    UBYTE* pages = ram && chosen ? claimTableRam(SysBase, DeviceTreeBase, ram, chosen, units, size) : NULL;
    if (chosen) {
        DT_CloseKey(chosen);
    }
    if (ram) {
        DT_CloseKey(ram);
    }
    if (!pages) {
        return FALSE;
    }

    for (ULONG i = 0; i < size; ++i) {
        pages[i] = 0;
    }
    *result = (struct DmarPages){pages, (ULONG)(uintptr_t)pages, size};
    return TRUE;
}

void freeDmarPages(struct ExecBase* SysBase, struct DmarPages* pages)
{
    if (pages->address) {
        FreeMem(dmarAllocationBase(pages), dmarAllocationSize(pages));
        *pages = (struct DmarPages){0};
    }
}
