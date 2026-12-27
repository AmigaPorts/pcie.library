/* SPDX-License-Identifier: MPL-2.0 */
#include "msi.h"
#include "io.h"
#include <libraries/interrupt.h>

BOOL programMsixVector(const struct PciMsixTables* tables, ULONG vector, const struct InterruptMessage* message)
{
    if (!message || (message->im_AddressLow & 3) || !tables || !tables->table || (tables->table & 7) ||
        !tables->table_size || (tables->table_size & 15) || tables->table_size > 2048 * 16 ||
        vector >= tables->table_size / 16 ||
        (uint64_t)tables->table + tables->table_size > UINT64_C(0x100000000)) {
        return FALSE;
    }

    uint32_t* entry = (uint32_t*)(uintptr_t)(tables->table + vector * 16);

    if (!(readPciLong(entry + 3) & 1)) {
        return FALSE;
    }

    // Each entry has an independent full-width message. Leave its mask and all
    // neighboring entries/PBA bits untouched; readback completes posted writes.
    writePciLong(entry, message->im_AddressLow);
    writePciLong(entry + 1, message->im_AddressHigh);
    writePciLong(entry + 2, message->im_Data);

    return readPciLong(entry) == message->im_AddressLow && readPciLong(entry + 1) == message->im_AddressHigh &&
        readPciLong(entry + 2) == message->im_Data;
}

BOOL enableMsix(const struct PciConfig* config, ULONG device, const struct PciMsix* capability,
    BOOL enabled, BOOL masked)
{
    if (!capability || capability->offset < 0x40 || capability->offset > 244 || (capability->offset & 3) ||
        !capability->vectors || capability->vectors > 2048 ||
        capability->vectors != (capability->control & 0x7ffUL) + 1) {
        return FALSE;
    }

    ULONG control, actual;

    if (!readConfig(config, device, capability->offset + 2, 2, &control) ||
        (control & 0x7ff) != capability->vectors - 1) {
        return FALSE;
    }

    ULONG requested = (control & ~0xc000UL) | (enabled ? 0x8000 : 0) | (masked ? 0x4000 : 0);

    if (requested == control) {
        return TRUE;
    }

    return writeConfig(config, device, capability->offset + 2, 2, requested) &&
        readConfig(config, device, capability->offset + 2, 2, &actual) && actual == requested;
}
