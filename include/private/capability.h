/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "config.h"

// Internal implementations for the existing FindCapability/FindExtCapability
// ABI. Return the first matching configuration offset, or zero for no match,
// an inaccessible function or a malformed chain encountered before the match.
// Read only; the caller serializes lookup with reset/configuration changes.
// Finding a header does not validate the capability-specific payload length.
ULONG findCapability(const struct PciConfig* config, ULONG device, UBYTE capability);
ULONG findExtCapability(const struct PciConfig* config, ULONG device, UWORD capability);

// Internal status-preserving conventional lookup for metadata readers. Success
// includes a well-formed list with no match (offset zero). Failure preserves
// output, allowing a catalog scan to abort rather than hide a failed read.
BOOL readCapability(const struct PciConfig* config, ULONG device, UBYTE capability, ULONG* offset);
BOOL readExtCapability(const struct PciConfig* config, ULONG device, UWORD capability, ULONG* offset);

// PCIe only. Require ATS and PASID disabled and PRI disabled and stopped
// when present. This cannot establish completion of posted writes.
BOOL checkTranslationServices(const struct PciConfig* config, ULONG device);

// For BAR requirements and probe status checks, require a unique match and return
// the bytes up to the nearest higher header or the end of conventional
// configuration space. Both outputs are zero when the capability is absent.
BOOL readBarCapability(const struct PciConfig* config, ULONG device, UBYTE capability,
    ULONG* offset, ULONG* available);

// Current Resizable BAR sizes as powers of two in bytes, indexed by the
// lower BAR slot. Zero means no entry. Discard all results on failure.
BOOL readBarSizes(const struct PciConfig* config, ULONG device, UBYTE shifts[6]);

struct PciResources;

// Controller register ranges. Pass a scratch copy for pending resources
// to receive lower bounds. Complete assignments are read-only.
BOOL checkXhciBar(struct PciResources* resources, BOOL complete);
BOOL checkSataBar(const struct PciConfig* config, ULONG device, struct PciResources* resources, BOOL complete);
