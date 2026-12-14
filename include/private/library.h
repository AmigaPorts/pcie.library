/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "state.h"
#include <exec/libraries.h>

struct PciLibraryState;
struct PciLibraryBase {
    struct Library library;
    struct PciLibraryState* shared;
};

struct PciLibraryState {
    struct PciState pci;
    struct PciLibraryBase* bases[2];
    ULONG seglist;
};

#ifdef __amigaos4__
extern const APTR pciMethods[];
ULONG obtainInterface(struct Interface* self);
ULONG releaseInterface(struct Interface* self);
#endif
