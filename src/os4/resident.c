/* SPDX-License-Identifier: MPL-2.0 */
#include "library.h"
#include "pci_memory.h"

#include <dos/dos.h>
#include <exec/exec.h>
#include <interfaces/exec.h>

static const char name[] = LIBRARY_NAME;
static const char alias[] = "bcmpcie.library";
static const char id[] = VERSION_STRING;
static const char aliasId[] = COMPATIBILITY_VERSTRING;

ULONG obtainInterface(struct Interface* self)
{
    return __atomic_fetch_add(&self->Data.RefCount, 1, __ATOMIC_RELAXED);
}

ULONG releaseInterface(struct Interface* self)
{
    return __atomic_fetch_sub(&self->Data.RefCount, 1, __ATOMIC_RELAXED);
}

static struct Library* openLibrary(struct LibraryManagerInterface* self, ULONG version)
{
    struct PciLibraryBase* base = (struct PciLibraryBase*)self->Data.LibBase;

    if (version > base->library.lib_Version) {
        return NULL;
    }

    ++base->library.lib_OpenCnt;
    base->shared->bases[0]->library.lib_Flags &= (UBYTE)~LIBF_DELEXP;
    base->shared->bases[1]->library.lib_Flags &= (UBYTE)~LIBF_DELEXP;

    return &base->library;
}

static void deleteBases(struct ExecIFace* exec, struct PciLibraryState* shared)
{
    for (unsigned i = 0; i < 2; ++i) {
        if (shared->bases[i]) {
            exec->DeleteLibrary(&shared->bases[i]->library);
        }
    }

    exec->FreeVec(shared);
}

static APTR expungeLibrary(struct LibraryManagerInterface* self)
{
    struct PciLibraryBase* base = (struct PciLibraryBase*)self->Data.LibBase;
    struct PciLibraryState* shared = base->shared;
    struct ExecIFace* exec = (struct ExecIFace*)shared->pci.exec_base->MainInterface;
    struct Library* primary = &shared->bases[0]->library;
    struct Library* compatibility = &shared->bases[1]->library;
    APTR seglist = NULL;

    exec->Forbid();
    primary->lib_Flags |= LIBF_DELEXP;
    compatibility->lib_Flags |= LIBF_DELEXP;

    if (!primary->lib_OpenCnt && !compatibility->lib_OpenCnt) {
        exec->ObtainSemaphore(&shared->pci.semaphore);

        BOOL released = !primary->lib_OpenCnt && !compatibility->lib_OpenCnt && releasePciState(&shared->pci);

        exec->ReleaseSemaphore(&shared->pci.semaphore);
        if (released) {
            seglist = (APTR)shared->seglist;
            exec->Remove(&primary->lib_Node);
            exec->Remove(&compatibility->lib_Node);
            deleteBases(exec, shared);
        }
    }

    exec->Permit();
    return seglist;
}

static APTR closeLibrary(struct LibraryManagerInterface* self)
{
    struct Library* library = self->Data.LibBase;

    if (--library->lib_OpenCnt == 0 && (library->lib_Flags & LIBF_DELEXP)) {
        return expungeLibrary(self);
    }

    return NULL;
}

static const APTR managerMethods[] = {
    obtainInterface, releaseInterface, NULL, NULL,
    openLibrary, closeLibrary, expungeLibrary, NULL, (APTR)-1
};

static const struct TagItem managerTags[] = {
    { MIT_Name, (ULONG)"__library" },
    { MIT_VectorTable, (ULONG)managerMethods },
    { MIT_Version, 1 },
    { TAG_DONE, 0 }
};

static const struct TagItem mainTags[] = {
    { MIT_Name, (ULONG)"main" },
    { MIT_VectorTable, (ULONG)pciMethods },
    { MIT_Version, 1 },
    { TAG_DONE, 0 }
};

static const struct TagItem* const interfaces[] = { managerTags, mainTags, NULL };

static const struct TagItem libraryTags[] = {
    { CLT_DataSize, sizeof(struct PciLibraryBase) },
    { CLT_Interfaces, (ULONG)interfaces },
    { CLT_NoLegacyIFace, TRUE },
    { TAG_DONE, 0 }
};

static struct PciLibraryBase* createBase(struct ExecIFace* exec, struct PciLibraryState* shared,
    const char* libraryName, const char* version)
{
    struct Library* library = exec->CreateLibrary(libraryTags);
    if (!library) {
        return NULL;
    }

    library->lib_Node.ln_Type = NT_LIBRARY;
    library->lib_Node.ln_Name = (STRPTR)libraryName;
    library->lib_Version = LIBRARY_VERSION;
    library->lib_Revision = LIBRARY_REVISION;
    library->lib_IdString = (STRPTR)version;

    struct PciLibraryBase* base = (struct PciLibraryBase*)library;
    base->shared = shared;

    return base;
}

static APTR init(APTR unused, BPTR seglist, struct ExecBase* sys)
{
    (void)unused;
    struct ExecIFace* exec = (struct ExecIFace*)sys->MainInterface;

    exec->Forbid();
    struct Library* library = (struct Library*)exec->FindName(&sys->LibList, name);

    if (!library && !exec->FindName(&sys->LibList, alias)) {
        struct PciLibraryState* shared = allocatePciData(sys, sizeof(*shared), TRUE);

        if (shared) {
            shared->seglist = seglist;
            shared->bases[0] = createBase(exec, shared, name, id);
            if (shared->bases[0]) {
                shared->bases[1] = createBase(exec, shared, alias, aliasId);
            }

            // Publish both names only once the entire catalog is usable.
            if (shared->bases[1] && initializePciState(sys, &shared->pci)) {
                library = &shared->bases[0]->library;
                exec->AddLibrary(library);
                exec->AddLibrary(&shared->bases[1]->library);
            } else {
                deleteBases(exec, shared);
            }
        }
    }

    exec->Permit();
    return library;
}

const struct Resident pcieResident __attribute__((used)) = {
    RTC_MATCHWORD, (struct Resident*)&pcieResident, (APTR)(&pcieResident + 1),
    RTF_NATIVE | RTF_COLDSTART, LIBRARY_VERSION, NT_LIBRARY, 101,
    (STRPTR)name, (STRPTR)id, (APTR)init
};
