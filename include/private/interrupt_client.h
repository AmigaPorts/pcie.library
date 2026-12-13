/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "interrupt_provider.h"
#include <exec/libraries.h>

#ifdef __amigaos4__
#include <inline4/interrupt.h>
#define IInterrupt InterruptBase
#else
#define __NOLIBBASE__
#include <proto/interrupt.h>
#endif

static inline BOOL hasInterruptProvider(const PciInterruptProvider* provider, UWORD revision, UWORD vector)
{
#ifdef __amigaos4__
    // Version 1 covers all methods through FreeMessageInterrupts. Native
    // interfaces have no 68k jump table to validate against lib_NegSize.
    (void)revision;
    (void)vector;

    return provider && provider->Data.Version >= 1 && provider->Data.PositiveSize >= sizeof(*provider) &&
        provider->ResolveInterrupt && provider->AddIntServerEx && provider->RemIntServerEx &&
        provider->SetIntPolarity && provider->AllocMessageInterrupts && provider->FreeMessageInterrupts;
#else
    return provider && provider->lib_Version >= 1 &&
        (provider->lib_Version > 1 || provider->lib_Revision >= revision) && provider->lib_NegSize >= vector;
#endif
}
