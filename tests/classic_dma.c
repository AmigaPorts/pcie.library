/* SPDX-License-Identifier: MPL-2.0 */
// Classic shared DMA ABI test for a single host with xHCI, AHCI and Ethernet.
// Only the test allocations are touched. No controller is programmed here.
#include <exec/execbase.h>
#include <libraries/openpci.h>

#define __NOLIBBASE__
#include <proto/exec.h>
#include <proto/pcie.h>

enum { DMA_CLIENTS = 3, DMA_SETS = 1 << DMA_CLIENTS, DMA_BYTES = 4103 };

struct SharedDmaTest {
    UBYTE* cpu[DMA_SETS];
    ULONG bus[DMA_SETS];
    struct Library* primary;
    struct Library* alias;
    struct pci_dev* boards[DMA_CLIENTS];
};

static ULONG checkSharedBuffer(struct SharedDmaTest* test, unsigned set)
{
    struct Library* PCIEBase = test->alias;
    UBYTE* cpu = test->cpu[set];
    ULONG bus = test->bus[set];

    for (unsigned i = 0; i < DMA_BYTES; ++i) {
        if (cpu[i] != (UBYTE)(i * 13 + set)) {
            return __LINE__;
        }
    }

    // All three functions use the same host window. Reverse lookups must
    // resolve the allocation even for clients that never request a bus address.
    for (unsigned i = 0; i < DMA_CLIENTS; ++i) {
        struct pci_dev* board = test->boards[i];

        if (set && (pci_physic_to_logic_addr((APTR)bus, board) != cpu ||
            pci_physic_to_logic_addr((APTR)(bus + DMA_BYTES - 1), board) != cpu + DMA_BYTES - 1)) {
            return __LINE__;
        }

        if ((set & (1U << i)) && (ULONG)pci_logic_to_physic_addr(cpu + 4096, board) != bus + 4096) {
            return __LINE__;
        }
    }
    return 0;
}

static ULONG startSharedDma(struct ExecBase* SysBase, struct SharedDmaTest* test)
{
    test->primary = OpenLibrary((STRPTR)"pcie.library", 2);
    test->alias = OpenLibrary((STRPTR)"bcmpcie.library", 2);
    if (!test->primary || !test->alias || test->primary == test->alias) {
        return __LINE__;
    }

    struct Library* PCIEBase = test->primary;
    const ULONG classes[] = {0x0c0330, 0x010601, 0x020000};

    for (unsigned i = 0; i < DMA_CLIENTS; ++i) {
        test->boards[i] = pci_find_class(classes[i], NULL);
        if (!test->boards[i]) {
            return __LINE__;
        }
    }

    for (unsigned set = 0; set < DMA_SETS; ++set) {
        PCIEBase = set & 1 ? test->primary : test->alias;
        UBYTE* cpu;

        if (set % 3 == 0) {
            cpu = pci_allocdma_mem(DMA_BYTES, ~0UL);
        } else {
            struct pci_dev* board = set % 3 == 1 ? NULL : test->boards[0];

            cpu = AllocateDMAMemoryForBoard(board, DMA_BYTES, 0);
        }

        if (!cpu) {
            return __LINE__;
        }
        test->cpu[set] = cpu;

        for (unsigned i = 0; i < DMA_BYTES; ++i) {
            if (cpu[i]) {
                return __LINE__;
            }
            cpu[i] = i * 13 + set;
        }

        PCIEBase = set & 1 ? test->alias : test->primary;
        for (unsigned i = 0; i < DMA_CLIENTS; ++i) {
            if (!(set & (1U << i))) {
                continue;
            }

            struct pci_dev* board = test->boards[i];
            ULONG bus = (ULONG)pci_logic_to_physic_addr(cpu, board);

            if (!bus || bus > ~0UL - (DMA_BYTES - 1) || (test->bus[set] && test->bus[set] != bus) ||
                (ULONG)pci_logic_to_physic_addr(cpu + DMA_BYTES - 1, board) != bus + DMA_BYTES - 1) {
                return __LINE__;
            }
            test->bus[set] = bus;
        }

        // An interior pointer does not release the allocation.
        ReleaseDMAMemoryForBoard(NULL, cpu + 1, DMA_BYTES);
        ULONG failure = checkSharedBuffer(test, set);

        if (failure) {
            return failure;
        }
    }
    return 0;
}

static ULONG finishSharedDma(struct ExecBase* SysBase, struct SharedDmaTest* test)
{
    ULONG failure = 0;

    for (unsigned set = 0; set < DMA_SETS; ++set) {
        UBYTE* cpu = test->cpu[set];

        if (!cpu) {
            continue;
        }
        if (!failure) {
            failure = checkSharedBuffer(test, set);
        }

        struct Library* PCIEBase = set & 1 ? test->alias : test->primary;

        // Release through the other library name and API family. The original
        // allocation determines the length and participating devices.
        if (set % 3 == 0) {
            ReleaseDMAMemoryForBoard(test->boards[2], cpu, 1);
        } else {
            pci_freedma_mem(cpu, 0);
        }
        test->cpu[set] = NULL;
    }

    if (test->alias) {
        CloseLibrary(test->alias);
    }
    if (test->primary) {
        CloseLibrary(test->primary);
    }
    return failure;
}

#ifndef CLASSIC_DMA_EMBEDDED
int main(void)
{
    struct ExecBase* SysBase = *(struct ExecBase**)4;
    struct SharedDmaTest test = {0};
    ULONG failure = startSharedDma(SysBase, &test);
    ULONG cleanup = finishSharedDma(SysBase, &test);

    return failure ? failure : cleanup;
}
#endif
