/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

// Borrowed for the lifetime of the reservation. OS4 callers retain the
// acquired main interface as well as the open library.
#ifdef __amigaos4__
typedef struct InterruptIFace PciInterruptProvider;
#else
typedef struct Library PciInterruptProvider;
#endif
