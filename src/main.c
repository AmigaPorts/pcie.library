/* SPDX-License-Identifier: MPL-2.0 */
// Independent implementation of the public PCI ABI documented in pcie.sfd.
#include "state.h"
#include "attributes.h"
#include "capability.h"
#include "interrupt_vectors.h"
#include "io.h"
#include "region.h"
#include "reset.h"

#include <exec/execbase.h>
#include <exec/memory.h>
#include <exec/resident.h>
#include <libraries/bcmpcie_errors.h>
#include <libraries/pci_constants.h>
#include <stddef.h>
#include <utility/hooks.h>

#include "library.h"

#ifdef __amigaos4__
#include <interfaces/exec.h>
#include <interfaces/pcie.h>

typedef struct PCIEIFace PciContext;
#define PCI_REG(name)

static inline struct PciState* pciState(PciContext* self)
{
    struct PciLibraryBase* base = (struct PciLibraryBase*)self->Data.LibBase;

    return &base->shared->pci;
}
#else
#define __NOLIBBASE__
#include <proto/exec.h>

typedef struct PciLibraryBase PciContext;
#define PCI_REG(name) asm(name)

static inline struct PciState* pciState(PciContext* self)
{
    return &self->shared->pci;
}

LONG __attribute__((used, section(".text.entry"))) doNotExecute(void)
{
    return -1;
}

// GCC may emit memcpy for structure assignments even in a freestanding ROM.
void* memcpy(void* destination, const void* source, size_t size)
{
    struct ExecBase* SysBase = *(struct ExecBase**)4UL;

    CopyMem((APTR)source, destination, size);
    return destination;
}

extern const UBYTE rom_end;
static const char library_name[] = LIBRARY_NAME;
static const char compatibility_name[] = "bcmpcie.library";
static const char library_id[] = VERSION_STRING;
static const char compatibility_id[] = "$VER: bcmpcie.library 2.0 (06.10.2026) pcie.library alias";
static struct Library* residentInit(ULONG seglist asm("a0"), struct ExecBase* SysBase asm("a6"));
const struct Resident pcieResident __attribute__((used)) = {
    RTC_MATCHWORD, (struct Resident*)&pcieResident, (APTR)&rom_end,
    RTF_COLDSTART, LIBRARY_VERSION, NT_LIBRARY, 101,
    (APTR)library_name, (APTR)library_id, (APTR)residentInit
};

#endif

static struct PciState* lockLibrary(PciContext* self)
{
    struct PciState* state = pciState(self);
    struct ExecBase* SysBase = state->exec_base;

#ifdef __amigaos4__
    struct ExecIFace* exec = (struct ExecIFace*)SysBase->MainInterface;
    exec->ObtainSemaphore(&state->semaphore);
#else
    ObtainSemaphore(&state->semaphore);
#endif

    return state;
}

static void unlockLibrary(struct PciState* state)
{
    struct ExecBase* SysBase = state->exec_base;

#ifdef __amigaos4__
    struct ExecIFace* exec = (struct ExecIFace*)SysBase->MainInterface;
    exec->ReleaseSemaphore(&state->semaphore);
#else
    ReleaseSemaphore(&state->semaphore);
#endif
}

static inline void disableDispatch(struct ExecBase* SysBase)
{
#ifdef __amigaos4__
    struct ExecIFace* exec = (struct ExecIFace*)SysBase->MainInterface;
    exec->Disable();
#else
    Disable();
#endif
}

static inline void enableDispatch(struct ExecBase* SysBase)
{
#ifdef __amigaos4__
    struct ExecIFace* exec = (struct ExecIFace*)SysBase->MainInterface;
    exec->Enable();
#else
    Enable();
#endif
}

#ifndef __amigaos4__
static void freeBase(struct ExecBase* SysBase, struct PciLibraryBase* base)
{
    FreeMem((UBYTE*)base - base->library.lib_NegSize, base->library.lib_NegSize + base->library.lib_PosSize);
}

static ULONG libExpunge(struct PciLibraryBase* base asm("a6"))
{
    struct PciLibraryState* shared = base->shared;
    struct ExecBase* SysBase = shared->pci.exec_base;
    ULONG seglist = 0;

    Forbid();
    shared->bases[0]->library.lib_Flags |= LIBF_DELEXP;
    shared->bases[1]->library.lib_Flags |= LIBF_DELEXP;

    if (!shared->bases[0]->library.lib_OpenCnt && !shared->bases[1]->library.lib_OpenCnt) {
        ObtainSemaphore(&shared->pci.semaphore);

        BOOL released = releasePciState(&shared->pci);

        ReleaseSemaphore(&shared->pci.semaphore);

        if (released) {
            seglist = shared->seglist;
            Remove(&shared->bases[0]->library.lib_Node);
            Remove(&shared->bases[1]->library.lib_Node);
            freeBase(SysBase, shared->bases[0]);
            freeBase(SysBase, shared->bases[1]);
            FreeMem(shared, sizeof(*shared));
        }
    }

    Permit();

    return seglist;
}

static struct PciLibraryBase* libOpen(ULONG version asm("d0"), struct PciLibraryBase* base asm("a6"))
{
    (void)version;
    ++base->library.lib_OpenCnt;
    base->shared->bases[0]->library.lib_Flags &= (UBYTE)~LIBF_DELEXP;
    base->shared->bases[1]->library.lib_Flags &= (UBYTE)~LIBF_DELEXP;

    return base;
}

static ULONG libClose(struct PciLibraryBase* base asm("a6"))
{
    if (--base->library.lib_OpenCnt == 0 && (base->library.lib_Flags & LIBF_DELEXP)) {
        return libExpunge(base);
    }

    return 0;
}

#endif

#define PCI_SELF PciContext* self PCI_REG("a6")

// The native interface is passed first on PPC. Classic callers supply the
// library base in A6, independently of the argument order in C.
static ULONG libNull(PCI_SELF)
{
    (void)self;
    return 0;
}

// Retained OpenPCI compatibility identifier, not hardware discovery.
static UWORD pciBus(PCI_SELF)
{
    (void)self;
    return BCM2711PCIeBus;
}

static UBYTE inputByte(PCI_SELF, APTR address PCI_REG("a0"))
{
    (void)self;
    return readPciByte(address);
}

static void outputByte(PCI_SELF, UBYTE value PCI_REG("d0"), APTR address PCI_REG("a0"))
{
    (void)self;
    writePciByte(address, value);
}

static UWORD inputWord(PCI_SELF, APTR address PCI_REG("a0"))
{
    (void)self;
    return readPciWord(address);
}

static void outputWord(PCI_SELF, UWORD value PCI_REG("d0"), APTR address PCI_REG("a0"))
{
    (void)self;
    writePciWord(address, value);
}

static ULONG inputLong(PCI_SELF, APTR address PCI_REG("a0"))
{
    (void)self;
    return readPciLong(address);
}

static void outputLong(PCI_SELF, ULONG value PCI_REG("d0"), APTR address PCI_REG("a0"))
{
    (void)self;
    writePciLong(address, value);
}

static void copyMemory(PCI_SELF, APTR source PCI_REG("a0"), APTR destination PCI_REG("a1"),
    ULONG size PCI_REG("d0"))
{
    copyPciMemory(pciState(self)->exec_base, source, destination, size);
}

// Walk retained records, comparing the public identity shadows as the ABI
// specifies. A foreign continuation is never dereferenced.
static struct pci_dev* findClassic(struct PciState* state, struct pci_dev* previous,
    const struct PciMatch* match)
{
    struct PciDevice* device = state->hosts.catalog.first;

    if (previous) {
        device = catalogDevice(&state->hosts.catalog, previous);

        if (!device) {
            return NULL;
        }

        device = device->next;
    }

    for (; device; device = device->next) {
        if ((match->fields & PCI_MATCH_VENDOR) && device->board.vendor != match->vendor) {
            continue;
        }

        if ((match->fields & PCI_MATCH_DEVICE) && device->board.device != match->device) {
            continue;
        }

        if ((match->fields & PCI_MATCH_CLASS) && device->board.devclass != match->class_code) {
            continue;
        }

        if ((match->fields & PCI_MATCH_SLOT) &&
            ((device->info.function.device >> 8) != (match->slot >> 8) ||
                device->board.devfn != (UBYTE)match->slot)) {
            continue;
        }

        return &device->board;
    }

    return NULL;
}

static struct pci_dev* findDevice(PCI_SELF, UWORD vendor PCI_REG("d0"), UWORD product PCI_REG("d1"),
    struct pci_dev* previous PCI_REG("a0"))
{
    struct PciMatch match = { .fields = (vendor != 0xffff ? PCI_MATCH_VENDOR : 0) |
        (product != 0xffff ? PCI_MATCH_DEVICE : 0), .vendor = vendor, .device = product };
    struct PciState* state = lockLibrary(self);
    struct pci_dev* result = findClassic(state, previous, &match);

    unlockLibrary(state);

    return result;
}

static struct pci_dev* findClass(PCI_SELF, ULONG class_code PCI_REG("d0"),
    struct pci_dev* previous PCI_REG("a0"))
{
    struct PciMatch match = {.fields = PCI_MATCH_CLASS, .class_code = class_code};
    struct PciState* state = lockLibrary(self);
    struct pci_dev* result = findClassic(state, previous, &match);

    unlockLibrary(state);

    return result;
}

static struct pci_dev* findSlot(PCI_SELF, UBYTE bus PCI_REG("d0"), ULONG devfn PCI_REG("d1"))
{
    struct PciMatch match = {.fields = PCI_MATCH_SLOT, .slot = (ULONG)bus << 8 | (UBYTE)devfn};
    struct PciState* state = lockLibrary(self);
    struct pci_dev* result = findClassic(state, NULL, &match);

    unlockLibrary(state);

    return result;
}

static ULONG readBoardConfig(PciContext* self, struct pci_dev* board, ULONG offset, unsigned width)
{
    struct PciState* state = lockLibrary(self);
    struct PciDevice* device = catalogDevice(&state->hosts.catalog, board);
    ULONG value = ~0UL;

    if (device) {
        readConfig(device->config, device->info.function.device, offset, width, &value);
    }

    unlockLibrary(state);

    return value;
}

static void writeBoardConfig(PciContext* self, struct pci_dev* board,
    ULONG offset, unsigned width, ULONG value)
{
    struct PciState* state = lockLibrary(self);
    struct PciDevice* device = catalogDevice(&state->hosts.catalog, board);

    if (device) {
        writeConfig(device->config, device->info.function.device, offset, width, value);
    }

    unlockLibrary(state);
}

static UBYTE readConfigByte(PCI_SELF, UBYTE offset PCI_REG("d0"), struct pci_dev* board PCI_REG("a0"))
{
    return readBoardConfig(self, board, offset, 1);
}

static void writeConfigByte(PCI_SELF, UBYTE offset PCI_REG("d0"), UBYTE value PCI_REG("d1"),
    struct pci_dev* board PCI_REG("a0"))
{
    writeBoardConfig(self, board, offset, 1, value);
}

static UWORD readConfigWord(PCI_SELF, UBYTE offset PCI_REG("d0"), struct pci_dev* board PCI_REG("a0"))
{
    return readBoardConfig(self, board, offset, 2);
}

static void writeConfigWord(PCI_SELF, UBYTE offset PCI_REG("d0"), UWORD value PCI_REG("d1"),
    struct pci_dev* board PCI_REG("a0"))
{
    writeBoardConfig(self, board, offset, 2, value);
}

static ULONG readConfigLong(PCI_SELF, UBYTE offset PCI_REG("d0"), struct pci_dev* board PCI_REG("a0"))
{
    return readBoardConfig(self, board, offset, 4);
}

static void writeConfigLong(PCI_SELF, UBYTE offset PCI_REG("d0"), ULONG value PCI_REG("d1"),
    struct pci_dev* board PCI_REG("a0"))
{
    writeBoardConfig(self, board, offset, 4, value);
}

static UBYTE readExtConfigByte(PCI_SELF, ULONG offset PCI_REG("d0"), struct pci_dev* board PCI_REG("a0"))
{
    return readBoardConfig(self, board, offset, 1);
}

static void writeExtConfigByte(PCI_SELF, ULONG offset PCI_REG("d0"), UBYTE value PCI_REG("d1"),
    struct pci_dev* board PCI_REG("a0"))
{
    writeBoardConfig(self, board, offset, 1, value);
}

static UWORD readExtConfigWord(PCI_SELF, ULONG offset PCI_REG("d0"), struct pci_dev* board PCI_REG("a0"))
{
    return readBoardConfig(self, board, offset, 2);
}

static void writeExtConfigWord(PCI_SELF, ULONG offset PCI_REG("d0"), UWORD value PCI_REG("d1"),
    struct pci_dev* board PCI_REG("a0"))
{
    writeBoardConfig(self, board, offset, 2, value);
}

static ULONG readExtConfigLong(PCI_SELF, ULONG offset PCI_REG("d0"), struct pci_dev* board PCI_REG("a0"))
{
    return readBoardConfig(self, board, offset, 4);
}

static void writeExtConfigLong(PCI_SELF, ULONG offset PCI_REG("d0"), ULONG value PCI_REG("d1"),
    struct pci_dev* board PCI_REG("a0"))
{
    writeBoardConfig(self, board, offset, 4, value);
}

static BOOL setMaster(PCI_SELF, struct pci_dev* board PCI_REG("a0"))
{
    struct PciState* state = lockLibrary(self);
    BOOL result = setCatalogMaster(&state->hosts.catalog, board);

    unlockLibrary(state);

    return result;
}

static BOOL obtainCard(PCI_SELF, struct pci_dev* board PCI_REG("a0"))
{
    struct PciState* state = lockLibrary(self);
    BOOL result = obtainCatalogCard(state->exec_base, &state->hosts.catalog, board);

    unlockLibrary(state);

    return result;
}

static void releaseCard(PCI_SELF, struct pci_dev* board PCI_REG("a0"))
{
    struct PciState* state = lockLibrary(self);

    releaseCatalogCard(state->exec_base, &state->hosts.catalog, board);
    unlockLibrary(state);
}

static struct pci_dev* findBoard(PCI_SELF, struct pci_dev* previous PCI_REG("a0"),
    struct TagItem* tags PCI_REG("a1"))
{
    struct PciState* state = lockLibrary(self);
    struct pci_dev* result = findCatalogBoard(&state->hosts.catalog, previous, tags);

    unlockLibrary(state);

    return result;
}

static ULONG getBoardAttrs(PCI_SELF, struct pci_dev* board PCI_REG("a0"), struct TagItem* tags PCI_REG("a1"))
{
    struct PciState* state = lockLibrary(self);
    struct PciDevice* device = catalogDevice(&state->hosts.catalog, board);
    ULONG result = 0;

    for (struct PciHost* host = state->hosts.first; device && host; host = host->next) {
        if (device->config == &host->config) {
            result = getCatalogAttrs(&state->hosts.catalog, board, &host->window, tags);
            break;
        }
    }

    unlockLibrary(state);

    return result;
}

static BOOL setBoardAttrs(PCI_SELF, struct pci_dev* board PCI_REG("a0"), struct TagItem* tags PCI_REG("a1"))
{
    struct PciState* state = lockLibrary(self);
    BOOL result = setCatalogAttrs(&state->hosts.catalog, board, tags);

    unlockLibrary(state);

    return result;
}

static APTR allocateDma(PCI_SELF, ULONG size PCI_REG("d0"), ULONG flags PCI_REG("d1"))
{
    struct PciState* state = lockLibrary(self);
    APTR result = allocateBoardDma(state->exec_base, &state->hosts, NULL, size, flags);

    unlockLibrary(state);

    return result;
}

static void releaseDma(PCI_SELF, APTR memory PCI_REG("a0"), ULONG size PCI_REG("d0"))
{
    struct PciState* state = lockLibrary(self);

    releaseBoardDma(state->exec_base, &state->hosts, NULL, memory, size);
    unlockLibrary(state);
}

static APTR allocateForBoard(PCI_SELF, struct pci_dev* board PCI_REG("a0"), ULONG size PCI_REG("d0"),
    ULONG flags PCI_REG("d1"))
{
    (void)board;

    return allocateDma(self, size, flags);
}

static void releaseForBoard(PCI_SELF, struct pci_dev* board PCI_REG("a0"), APTR memory PCI_REG("a1"),
    ULONG size PCI_REG("d0"))
{
    (void)board;
    releaseDma(self, memory, size);
}

static APTR logicalToPhysical(PCI_SELF, APTR address PCI_REG("a0"), struct pci_dev* board PCI_REG("a1"))
{
    struct PciState* state = lockLibrary(self);
    APTR result = boardLogicalToPhysical(&state->hosts, board, address);

    unlockLibrary(state);

    return result;
}

static APTR physicalToLogical(PCI_SELF, APTR address PCI_REG("a0"), struct pci_dev* board PCI_REG("a1"))
{
    struct PciState* state = lockLibrary(self);
    APTR result = boardPhysicalToLogical(&state->hosts, board, address);

    unlockLibrary(state);

    return result;
}

// The reference ABI accepts these hooks without retaining or calling them.
static BOOL addMemoryHandler(PCI_SELF, struct pci_dev* board PCI_REG("a0"), struct Hook* hook PCI_REG("a1"),
    BYTE priority PCI_REG("d0"))
{
    (void)self;
    (void)board;
    (void)hook;
    (void)priority;

    return TRUE;
}

static BOOL remMemoryHandler(PCI_SELF, struct pci_dev* board PCI_REG("a0"), struct Hook* hook PCI_REG("a1"))
{
    (void)self;
    (void)board;
    (void)hook;

    return TRUE;
}

static APTR obtainRegion(PCI_SELF, struct pci_dev* board PCI_REG("a0"), ULONG region PCI_REG("a1"),
    ULONG size PCI_REG("d0"))
{
    struct PciState* state = lockLibrary(self);
    APTR result = obtainDeviceRegion(&state->hosts.catalog, board, region, size);

    unlockLibrary(state);

    return result;
}

// BAR mappings last for the device catalog's lifetime; this API does not unmap.
static void releaseRegion(PCI_SELF, struct pci_dev* board PCI_REG("a0"), APTR address PCI_REG("a1"))
{
    (void)self;
    (void)board;
    (void)address;
}

static ULONG capability(PCI_SELF, struct pci_dev* board PCI_REG("a0"), UBYTE id PCI_REG("d0"))
{
    struct PciState* state = lockLibrary(self);
    struct PciDevice* device = catalogDevice(&state->hosts.catalog, board);
    ULONG result = device ? findCapability(device->config, device->info.function.device, id) : 0;

    unlockLibrary(state);

    return result;
}

static ULONG extCapability(PCI_SELF, struct pci_dev* board PCI_REG("a0"), UWORD id PCI_REG("d0"))
{
    struct PciState* state = lockLibrary(self);
    struct PciDevice* device = catalogDevice(&state->hosts.catalog, board);
    ULONG result = device ? findExtCapability(device->config, device->info.function.device, id) : 0;

    unlockLibrary(state);

    return result;
}

static LONG resetFunction(PCI_SELF, struct pci_dev* board PCI_REG("a0"))
{
    struct PciState* state = lockLibrary(self);
    LONG result = resetDeviceFunction(state->exec_base, &state->hosts.catalog, board);

    unlockLibrary(state);

    return result;
}

// Task-level IRQ operations hold the catalog lock and exclude guest dispatch.
// The provider alone allocates, routes and controls the native interrupt source.
static LONG allocVectors(PCI_SELF, struct pci_dev* board PCI_REG("a0"), ULONG minimum PCI_REG("d0"),
    ULONG maximum PCI_REG("d1"), ULONG flags PCI_REG("d2"))
{
    struct PciState* state = lockLibrary(self);
    struct ExecBase* SysBase = state->exec_base;

    disableDispatch(SysBase);

    LONG result = allocateInterruptVectors(SysBase, state->interrupt_base, &state->hosts.catalog,
        board, minimum, maximum, flags);
    enableDispatch(SysBase);
    unlockLibrary(state);

    return result;
}

static void freeVectors(PCI_SELF, struct pci_dev* board PCI_REG("a0"))
{
    struct PciState* state = lockLibrary(self);
    struct ExecBase* SysBase = state->exec_base;

    disableDispatch(SysBase);
    freeInterruptVectors(SysBase, &state->hosts.catalog, board);
    enableDispatch(SysBase);
    unlockLibrary(state);
}

static LONG addVector(PCI_SELF, struct pci_dev* board PCI_REG("a0"), ULONG vector PCI_REG("d0"),
    struct Interrupt* server PCI_REG("a1"))
{
    struct PciState* state = lockLibrary(self);
    struct ExecBase* SysBase = state->exec_base;

    disableDispatch(SysBase);

    LONG result = addInterruptVectorServer(SysBase, &state->hosts.catalog, board, vector, server);

    enableDispatch(SysBase);
    unlockLibrary(state);

    return result;
}

static void remVector(PCI_SELF, struct pci_dev* board PCI_REG("a0"), ULONG vector PCI_REG("d0"),
    struct Interrupt* server PCI_REG("a1"))
{
    struct PciState* state = lockLibrary(self);
    struct ExecBase* SysBase = state->exec_base;

    disableDispatch(SysBase);
    remInterruptVectorServer(&state->hosts.catalog, board, vector, server);
    enableDispatch(SysBase);
    unlockLibrary(state);
}

// ISR-callable operations must never wait for a task-owned semaphore.
static BOOL maskVector(PCI_SELF, struct pci_dev* board PCI_REG("a0"), ULONG vector PCI_REG("d0"))
{
    return maskInterruptVector(&pciState(self)->hosts.catalog, board, vector, TRUE);
}

static BOOL unmaskVector(PCI_SELF, struct pci_dev* board PCI_REG("a0"), ULONG vector PCI_REG("d0"))
{
    return maskInterruptVector(&pciState(self)->hosts.catalog, board, vector, FALSE);
}

static ULONG vectorType(PCI_SELF, struct pci_dev* board PCI_REG("a0"))
{
    return getInterruptVectorType(&pciState(self)->hosts.catalog, board);
}

static BOOL checkIntx(PCI_SELF, struct pci_dev* board PCI_REG("a0"), BOOL mask PCI_REG("d0"))
{
    return checkCatalogIntxMask(&pciState(self)->hosts.catalog, board, mask);
}

static LONG preferMsi(PCI_SELF, struct pci_dev* board PCI_REG("a0"))
{
    struct PciState* state = lockLibrary(self);
    struct PciDevice* device = catalogDevice(&state->hosts.catalog, board);
    LONG result = PCIE_ERR_INVAL;

    if (device) {
        result = PCIE_ERR_NODEV;

        if (findCapability(device->config, device->info.function.device, 5)) {
            // Initialization retains a message-capable interrupt.library.
            device->prefer_msi = TRUE;
            result = PCIE_OK;
        }
    }

    unlockLibrary(state);

    return result;
}

static void preferIntx(PCI_SELF, struct pci_dev* board PCI_REG("a0"))
{
    struct PciState* state = lockLibrary(self);
    struct PciDevice* device = catalogDevice(&state->hosts.catalog, board);

    if (device) {
        device->prefer_msi = FALSE;
    }

    unlockLibrary(state);
}

static void maskLegacy(PCI_SELF, struct pci_dev* board PCI_REG("a0"))
{
    maskVector(self, board, 0);
}

static void unmaskLegacy(PCI_SELF, struct pci_dev* board PCI_REG("a0"))
{
    unmaskVector(self, board, 0);
}

static BOOL addLegacyServer(PCI_SELF, struct Interrupt* server PCI_REG("a0"),
    struct pci_dev* board PCI_REG("a1"))
{
    struct PciState* state = lockLibrary(self);
    struct ExecBase* SysBase = state->exec_base;
    struct PciDevice* device = catalogDevice(&state->hosts.catalog, board);
    BOOL result = FALSE;

    if (device && device->board.irq && server) {
        ULONG flags = PCI_IRQ_INTX | (device->prefer_msi ? PCI_IRQ_MSI : 0);

        disableDispatch(SysBase);

        if (allocateInterruptVectors(SysBase, state->interrupt_base, &state->hosts.catalog, board, 1, 1, flags) > 0) {
            result = addInterruptVectorServer(SysBase, &state->hosts.catalog, board, 0, server) == PCIE_OK;

            if (!result) {
                freeInterruptVectors(SysBase, &state->hosts.catalog, board);
            }
        }

        enableDispatch(SysBase);
    }

    unlockLibrary(state);

    return result;
}

static void remLegacyServer(PCI_SELF, struct Interrupt* server PCI_REG("a0"),
    struct pci_dev* board PCI_REG("a1"))
{
    if (!server) {
        return;
    }

    struct PciState* state = lockLibrary(self);
    struct ExecBase* SysBase = state->exec_base;

    disableDispatch(SysBase);
    remInterruptVectorServer(&state->hosts.catalog, board, 0, server);
    freeInterruptVectors(SysBase, &state->hosts.catalog, board);
    enableDispatch(SysBase);
    unlockLibrary(state);
}

#ifdef __amigaos4__
const APTR pciMethods[] = {
    (APTR)obtainInterface, (APTR)releaseInterface, NULL, NULL,
#else
static const APTR function_table[] = {
    (APTR)libOpen, (APTR)libClose, (APTR)libExpunge, (APTR)libNull,
#endif
    (APTR)pciBus, (APTR)inputByte, (APTR)outputByte, (APTR)inputWord, (APTR)outputWord,
    (APTR)inputLong, (APTR)outputLong, (APTR)copyMemory, (APTR)copyMemory, (APTR)copyMemory,
    (APTR)findDevice, (APTR)findClass, (APTR)findSlot,
    (APTR)readConfigByte, (APTR)readConfigWord, (APTR)readConfigLong,
    (APTR)writeConfigByte, (APTR)writeConfigWord, (APTR)writeConfigLong,
    (APTR)setMaster, (APTR)addLegacyServer, (APTR)remLegacyServer,
    (APTR)allocateDma, (APTR)releaseDma, (APTR)logicalToPhysical, (APTR)physicalToLogical,
    (APTR)obtainCard, (APTR)releaseCard, (APTR)libNull,
    (APTR)findBoard, (APTR)getBoardAttrs, (APTR)setBoardAttrs, (APTR)allocateForBoard, (APTR)releaseForBoard,
    (APTR)addMemoryHandler, (APTR)remMemoryHandler, (APTR)obtainRegion, (APTR)releaseRegion,
    (APTR)capability, (APTR)extCapability, (APTR)preferMsi, (APTR)preferIntx, (APTR)resetFunction,
    (APTR)readExtConfigByte, (APTR)readExtConfigWord, (APTR)readExtConfigLong,
    (APTR)writeExtConfigByte, (APTR)writeExtConfigWord, (APTR)writeExtConfigLong,
    (APTR)maskLegacy, (APTR)unmaskLegacy, (APTR)checkIntx,
    (APTR)allocVectors, (APTR)freeVectors, (APTR)addVector, (APTR)remVector,
    (APTR)maskVector, (APTR)unmaskVector, (APTR)vectorType, (APTR)-1
};
#ifdef __amigaos4__
_Static_assert(sizeof(pciMethods) - sizeof(APTR) == sizeof(struct PCIEIFace) - offsetof(struct PCIEIFace, Obtain),
    "PCI native table must match the SDK");
#else
_Static_assert(sizeof(function_table) / sizeof(*function_table) == 64, "PCI vector table must end at -378");

static struct Library* residentInit(ULONG seglist asm("a0"), struct ExecBase* SysBase asm("a6"))
{
    Forbid();

    struct Library* library = (void*)FindName(&SysBase->LibList, (STRPTR)library_name);

    if (!library && !FindName(&SysBase->LibList, (STRPTR)compatibility_name)) {
        struct PciLibraryState* shared = AllocMem(sizeof(*shared), MEMF_PUBLIC | MEMF_CLEAR);

        if (shared) {
            shared->seglist = seglist;

            for (unsigned i = 0; i < 2; ++i) {
                struct PciLibraryBase* base = (void*)MakeLibrary((APTR)function_table, NULL, NULL,
                    sizeof(*base), seglist);

                if (!base) {
                    break;
                }

                shared->bases[i] = base;
                base->shared = shared;
                base->library.lib_Node.ln_Type = NT_LIBRARY;
                base->library.lib_Node.ln_Name = (char*)(i ? compatibility_name : library_name);
                base->library.lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
                base->library.lib_Version = LIBRARY_VERSION;
                base->library.lib_Revision = LIBRARY_REVISION;
                base->library.lib_IdString = (STRPTR)(i ? compatibility_id : library_id);
            }

            if (shared->bases[0] && shared->bases[1] && initializePciState(SysBase, &shared->pci)) {
                library = &shared->bases[0]->library;
                AddLibrary(library);
                AddLibrary(&shared->bases[1]->library);
            } else {
                for (unsigned i = 0; i < 2; ++i) {
                    if (shared->bases[i]) {
                        freeBase(SysBase, shared->bases[i]);
                    }
                }

                FreeMem(shared, sizeof(*shared));
            }
        }
    }

    Permit();

    return library;
}
#endif
