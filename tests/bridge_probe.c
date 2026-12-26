/* SPDX-License-Identifier: MPL-2.0 */
// Link with probe.c, capability.c and resource.c. Model a type 1 header
// with a 64-bit BAR and an expansion ROM, both with decoding disabled.
#include "probe.h"

static ULONG registers[64];
static unsigned writes, change_after, change_index;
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
        registers[change_index] ^= change;
    }

    return TRUE;
}

static BOOL exercise(unsigned after, unsigned offset, ULONG bits, BOOL accept)
{
    struct PciConfig config = {0};
    struct PciResources result = {.count = 6};

    registers[0] = 0x56781234;
    registers[1] = offset == 0x3c ? 0 : 0x00100000;
    registers[2] = 0x06040001;
    registers[3] = 1UL << 16;
    registers[4] = 0x10004004;
    registers[5] = 2;
    registers[0x38 / 4] = 0xfed00000;
    registers[0x3c / 4] = 0;

    // Visit MSI first, then follow a backward link to MSI-X.
    registers[0x34 / 4] = 0x60;
    registers[0x60 / 4] = 0x4005;
    registers[0x40 / 4] = 0x11;
    writes = 0;
    change_after = after;
    change_index = offset / 4;
    change = bits;
    if (!after) {
        registers[change_index] ^= change;
    }

    BOOL ok = probeResources(&config, 0, &result);
    ULONG low = 0x10004004, high = 2, rom = 0xfed00000;

    if (offset == 0x10) {
        // A low mask changed during the upper write no longer belongs
        // to the probe. Restore only the high dword in this case.
        low = (after == 2 ? 0xffffc004 : low) ^ bits;
    } else if (offset == 0x14) {
        high ^= bits;
    } else if (offset == 0x38) {
        rom ^= bits;
    }

    if (registers[4] != low || registers[5] != high || registers[0x38 / 4] != rom) {
        return FALSE;
    }

    if (accept) {
        return ok && writes == 6 && result.count == 2 && result.bars[0].size == 16384 &&
            result.rom.size == 65536;
    }

    // After the first mask, only restore the low half. Once both halves
    // were written, restore the pair but leave the ROM alone.
    unsigned expected = !after ? 0 : after == 1 ? 2 : after <= 4 ? 4 : 6;
    if (offset == 0x10 && after == 2) {
        expected = 3;
    }

    return !ok && writes == expected && result.count == 6;
}

int main(void)
{
    for (unsigned after = 0; after <= 6; ++after) {
        if (!exercise(after, 0x3c, 0x00400000, FALSE) || !exercise(after, 0x3c, 0x00080000, !after) ||
            !exercise(after, 0x3c, 0x00030000, TRUE)) {
            return 1 + after;
        }

        // The Function Mask alone is harmless. Enabled MSI-X still
        // belongs to its current user even when all vectors are masked.
        if (!exercise(after, 0x60, 0x00010000, FALSE) || !exercise(after, 0x40, 0x80000000, FALSE) ||
            !exercise(after, 0x40, 0xc0000000, FALSE) || !exercise(after, 0x40, 0x40000000, TRUE)) {
            return 10 + after;
        }

        // Replacing a capability at a saved offset invalidates the probe.
        if (after && (!exercise(after, 0x60, 1, FALSE) || !exercise(after, 0x40, 1, FALSE))) {
            return 20 + after;
        }

        // A changed programming interface or revision must stop new
        // sizing writes without preventing restoration of the old masks.
        if (after && (!exercise(after, 8, 0x100, FALSE) || !exercise(after, 8, 1, FALSE))) {
            return 30 + after;
        }

        // Move the ROM while sizing BAR0 or move the restored BAR
        // before or during ROM sizing, including the last restore.
        if (after && after <= 4 && !exercise(after, 0x38, 0x10000, FALSE)) {
            return 40 + after;
        }

        if (after >= 4 && (!exercise(after, 0x10, 0x4000, FALSE) || !exercise(after, 0x14, 1, FALSE))) {
            return 50 + after;
        }
    }

    // Both changes replace the 16 KiB mask. The 8 KiB response would
    // even pass the alignment check on the original assignment.
    if (!exercise(2, 0x10, 0x4000, FALSE) || !exercise(2, 0x10, 0x2000, FALSE)) {
        return 60;
    }

    return 0;
}
