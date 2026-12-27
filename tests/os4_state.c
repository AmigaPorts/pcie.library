/* SPDX-License-Identifier: MPL-2.0 */
#include "state.h"

#include <exec/exec.h>
#include <interfaces/devicetree.h>
#include <interfaces/exec.h>
#include <interfaces/interrupt.h>
#include <stdlib.h>
#include <string.h>

#ifndef __amigaos4__
#error Build with the AmigaOS 4 SDK
#endif

enum Failure {
    NO_RESOURCE,
    NO_TREE_INTERFACE,
    NO_ROOT,
    NO_LIBRARY,
    NO_IRQ_INTERFACE,
    SHORT_IRQ_INTERFACE,
    MISSING_IRQ_METHODS
};

static enum Failure failure;
static struct Library resource, library;
static struct DeviceTreeIFace tree;
static struct InterruptIFace provider;
static BOOL treeHeld, rootHeld, libraryHeld, providerHeld;
static unsigned steps;

static APTR openResource(struct ExecIFace* self, CONST_STRPTR name)
{
    (void)self;
    if (steps++ != 0 || strcmp(name, "devicetree.resource")) {
        abort();
    }

    return failure == NO_RESOURCE ? NULL : &resource;
}

static APTR openKey(struct DeviceTreeIFace* self, CONST_STRPTR name)
{
    if (steps++ != 2 || self != &tree || !treeHeld || strcmp(name, "/")) {
        abort();
    }

    rootHeld = failure != NO_ROOT;
    return rootHeld ? &rootHeld : NULL;
}

static void closeKey(struct DeviceTreeIFace* self, APTR key)
{
    if (self != &tree || !treeHeld || key != &rootHeld || !rootHeld || libraryHeld) {
        abort();
    }

    rootHeld = FALSE;
}

static struct Library* openLibrary(struct ExecIFace* self, CONST_STRPTR name, ULONG version)
{
    (void)self;
    if (steps++ != 3 || !rootHeld || strcmp(name, INTERRUPTNAME) || version != INTERRUPT_VERSION) {
        abort();
    }

    libraryHeld = failure != NO_LIBRARY;
    return libraryHeld ? &library : NULL;
}

static APTR closeLibrary(struct ExecIFace* self, struct Library* base)
{
    (void)self;
    if (base != &library || !libraryHeld || providerHeld) {
        abort();
    }

    libraryHeld = FALSE;
    return NULL;
}

static struct Interface* obtain(struct ExecIFace* self, struct Library* base, CONST_STRPTR name,
    ULONG version, const struct TagItem* tags)
{
    (void)self;
    if (tags || (base == &resource ? version != 1 || strcmp(name, "main") :
        version != INTERRUPT_VERSION || strcmp(name, INTERRUPT_INTERFACE))) {
        abort();
    }

    if (base == &resource && steps == 1) {
        ++steps;
        treeHeld = failure != NO_TREE_INTERFACE;
        return treeHeld ? (struct Interface*)&tree : NULL;
    }

    if (base != &library || !libraryHeld || steps++ != 4) {
        abort();
    }

    providerHeld = failure != NO_IRQ_INTERFACE;
    return providerHeld ? (struct Interface*)&provider : NULL;
}

static void drop(struct ExecIFace* self, struct Interface* iface)
{
    (void)self;
    if (iface == (struct Interface*)&provider && providerHeld && libraryHeld) {
        providerHeld = FALSE;
    } else if (iface == (struct Interface*)&tree && treeHeld && !rootHeld) {
        treeHeld = FALSE;
    } else {
        abort();
    }
}

int main(void)
{
    static struct ExecIFace exec = {
        .OpenResource = openResource,
        .OpenLibrary = openLibrary,
        .CloseLibrary = closeLibrary,
        .GetInterface = obtain,
        .DropInterface = drop
    };
    static struct ExecBase sys;
    static struct PciState state, empty;

    if (initializePciState(&sys, &state)) {
        return 1;
    }

    sys.MainInterface = (struct Interface*)&exec;
    tree.Data.LibBase = &resource;
    tree.DT_OpenKey = openKey;
    tree.DT_CloseKey = closeKey;
    provider.Data.LibBase = &library;
    provider.Data.Version = INTERRUPT_VERSION;

    for (failure = NO_RESOURCE; failure <= MISSING_IRQ_METHODS; ++failure) {
        steps = 0;
        provider.Data.PositiveSize = failure == SHORT_IRQ_INTERFACE ? sizeof(provider.Data) : sizeof(provider);

        if (initializePciState(&sys, &state) || memcmp(&state, &empty, sizeof(state)) ||
            steps != (failure < NO_IRQ_INTERFACE ? (unsigned)failure + 1 : 5) ||
            treeHeld || rootHeld || libraryHeld || providerHeld) {
            return 2 + failure;
        }
    }

    return 0;
}
