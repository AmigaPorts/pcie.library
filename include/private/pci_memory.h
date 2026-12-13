/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/memory.h>
#ifdef __amigaos4__
#include <interfaces/exec.h>
#else
#define __NOLIBBASE__
#include <proto/exec.h>
#endif

// Library-owned bookkeeping only. DMA buffers have separate allocation rules.
static inline APTR allocatePciData(struct ExecBase* SysBase, ULONG size, BOOL clear)
{
#ifdef __amigaos4__
    struct ExecIFace* exec = (struct ExecIFace*)SysBase->MainInterface;
    const struct TagItem tags[] = {
        { AVT_Type, MEMF_SHARED },
        { clear ? AVT_ClearWithValue : TAG_DONE, 0 },
        { TAG_DONE, 0 }
    };

    return exec->AllocVecTagList(size, tags);
#else
    return AllocMem(size, MEMF_PUBLIC | (clear ? MEMF_CLEAR : 0));
#endif
}

static inline void freePciData(struct ExecBase* SysBase, APTR data, ULONG size)
{
#ifdef __amigaos4__
    struct ExecIFace* exec = (struct ExecIFace*)SysBase->MainInterface;

    (void)size;
    exec->FreeVec(data);
#else
    FreeMem(data, size);
#endif
}
