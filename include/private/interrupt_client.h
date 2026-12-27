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

static inline BOOL hasInterruptProvider(const PciInterruptProvider* provider)
{
#ifdef __amigaos4__
    return provider && provider->Data.Version >= INTERRUPT_VERSION &&
        provider->Data.PositiveSize >= sizeof(*provider) && provider->ResolveInterrupt &&
        provider->AddInterruptServer && provider->RemInterruptServer && provider->NextInterruptController &&
        provider->AllocInterruptMessages && provider->FreeInterruptMessages;
#else
    // 2.1 added FreeInterruptMessages at -96. Version 1 has unrelated vectors.
    return provider && provider->lib_Version >= 2 &&
        (provider->lib_Version > 2 || provider->lib_Revision >= 1) && provider->lib_NegSize >= 96;
#endif
}
