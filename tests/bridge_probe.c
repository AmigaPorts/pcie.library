/* SPDX-License-Identifier: MPL-2.0 */
// Link with probe.c, capability.c and resource.c. Model a type 1 header
// with a 64-bit BAR and an expansion ROM, both with decoding disabled.
#include "probe.h"

static ULONG registers[64];
static unsigned writes, change_after;
static ULONG change;

BOOL readConfig(const struct PciConfig* config, ULONG device, ULONG offset, unsigned width, ULONG* value)
{
    (void)config;
    (void)device;

    if (offset >= 256 || (offset & (width - 1))) {
        return FALSE;
    }

    *value = registers[offset / 4] >> (8 * (offset & 3));
    if (width < 4) {
        *value &= (1UL << (8 * width)) - 1;
    }

    return TRUE;
}

BOOL writeConfig(const struct PciConfig* config, ULONG device, ULONG offset, unsigned width, ULONG value)
{
    (void)config;
    (void)device;

    if (width != 4 || (offset != 0x10 && offset != 0x14 && offset != 0x38)) {
        return FALSE;
    }

    if (offset == 0x10) {
        value = (value & 0xffffc000) | 4;
    } else if (offset == 0x38) {
        value &= 0xffff0001;
    }

    registers[offset / 4] = value;
    if (++writes == change_after) {
        registers[0x3c / 4] ^= change << 16;
    }

    return TRUE;
}

static BOOL exercise(unsigned after, ULONG control, BOOL accept)
{
    struct PciConfig config = {0};
    struct PciResources result = {.count = 6};

    registers[0] = 0x56781234;
    registers[3] = 1UL << 16;
    registers[4] = 0x10004004;
    registers[5] = 2;
    registers[0x38 / 4] = 0xfed00000;
    registers[0x3c / 4] = after ? 0 : control << 16;
    writes = 0;
    change_after = after;
    change = control;

    BOOL ok = probeResources(&config, 0, &result);
    if (registers[4] != 0x10004004 || registers[5] != 2 || registers[0x38 / 4] != 0xfed00000) {
        return FALSE;
    }

    if (accept) {
        return ok && writes == 6 && result.count == 2 && result.bars[0].size == 16384 &&
            result.rom.size == 65536;
    }

    // After the first mask, only restore the low half. Once both halves
    // were written, restore the pair but leave the ROM alone.
    unsigned expected = !after ? 0 : after == 1 ? 2 : after <= 4 ? 4 : 6;
    return !ok && writes == expected && result.count == 6;
}

int main(void)
{
    for (unsigned after = 0; after <= 6; ++after) {
        if (!exercise(after, 0x40, FALSE) || !exercise(after, 0x08, !after) ||
            !exercise(after, 0x03, TRUE)) {
            return 1 + after;
        }
    }

    return 0;
}
