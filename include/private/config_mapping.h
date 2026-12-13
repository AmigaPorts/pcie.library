/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/types.h>

struct ExecBase;
struct PciConfig;
struct PciCatalog;

// Serialize with configuration access. Only the library's mappings are
// released, and every discovered function stays mapped for PRM_ConfigArea.
BOOL openConfigMapping(struct ExecBase* sys, struct PciConfig* config);
BOOL mapConfigPage(const struct PciConfig* config, ULONG offset);
// For validated memory BAR subranges only. Keep owned pages until host teardown.
BOOL mapBarRegion(const struct PciConfig* config, ULONG address, ULONG size);
void discardConfigPage(const struct PciConfig* config, ULONG device, unsigned absent_functions);
void trimConfigMapping(struct PciConfig* config, const struct PciCatalog* catalog);
void closeConfigMapping(struct PciConfig* config);
