/* SPDX-License-Identifier: MPL-2.0 */
#include "catalog.h"

#ifdef __amigaos4__
#include <exec/execbase.h>
#include <interfaces/exec.h>
#else
#define __NOLIBBASE__
#include <proto/exec.h>
#endif

static struct Node* taskOwner(struct ExecBase* SysBase)
{
#ifdef __amigaos4__
    struct ExecIFace* exec = (struct ExecIFace*)SysBase->MainInterface;
    return (struct Node*)exec->FindTask(NULL);
#else
    return (struct Node*)FindTask(NULL);
#endif
}

BOOL obtainCatalogCard(struct ExecBase* SysBase, struct PciCatalog* catalog, struct pci_dev* board)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (!device || device->board.owner) {
        return FALSE;
    }

    device->board.owner = taskOwner(SysBase);
    device->handoff_owner = NULL;

    return TRUE;
}

void releaseCatalogCard(struct ExecBase* SysBase, struct PciCatalog* catalog, struct pci_dev* board)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (device && device->board.owner == taskOwner(SysBase)) {
        device->board.owner = NULL;
        device->handoff_owner = NULL;
    }
}
