/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <interfaces/pcie.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef __NOLIBBASE__
extern struct Library* PCIEBase;
#endif

#ifndef __NOGLOBALIFACE__
extern struct PCIEIFace* IPCIE;
#endif

#ifdef __cplusplus
}
#endif

#ifdef __USE_INLINE__
#include <inline4/pcie.h>
#endif
