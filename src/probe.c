/* SPDX-License-Identifier: MPL-2.0 */
#include "probe.h"
#include "capability.h"

// PMCSR PowerState is independent of PME status and enables. Leave all
// power management decisions to the firmware and the device driver.
static BOOL readPowerState(const struct PciProbe* function, UBYTE* state)
{
    ULONG value;

    if (!readConfig(function->config, function->device, function->power_control, 2, &value) ||
        value == 0xffff) {
        return FALSE;
    }

    *state = value & 3;
    return TRUE;
}

// Read the capability ID and Message Control together. Never disable a
// previous owner's interrupts to make a probe possible. Function Mask
// does not relinquish an enabled MSI-X table.
static BOOL messagesDisabled(const struct PciProbe* function, UBYTE offset, UBYTE id, ULONG enable)
{
    ULONG header;

    return !offset || (readConfig(function->config, function->device, offset, 4, &header) &&
        (header & 255) == id && !(header & enable));
}

BOOL sameProbeState(const struct PciProbe* function)
{
    UBYTE current;

    if (function->power_control && (!readPowerState(function, &current) || current != function->power_state)) {
        return FALSE;
    }

    return messagesDisabled(function, function->msi, 0x05, 0x00010000) &&
        messagesDisabled(function, function->msix, 0x11, 0x80000000);
}

// PCI Express Device Status, bit 5. Outstanding non-posted requests
// prevent new sizing writes. Always allow recovery of a register we wrote.
BOOL probeRequestsIdle(const struct PciProbe* function)
{
    ULONG status;

    if (function->device_status &&
        (!readConfig(function->config, function->device, function->device_status, 2, &status) ||
            (status & 0x20))) {
        return FALSE;
    }

    return sameProbeState(function);
}

static BOOL checkCapabilities(struct PciProbe* function, BOOL handoff)
{
    if (!readProbeCapabilities(function, handoff)) {
        return FALSE;
    }

    if (function->power_control && !readPowerState(function, &function->power_state)) {
        return FALSE;
    }

    return probeRequestsIdle(function);
}

BOOL prepareProbe(struct PciProbe* function)
{
    return checkCapabilities(function, FALSE);
}

BOOL checkHandoffCapabilities(const struct PciConfig* config, ULONG device)
{
    struct PciProbe function = {.config = config, .device = device};

    return checkCapabilities(&function, TRUE) &&
        (!function.device_status || checkTranslationServices(config, device));
}

// A failed read invalidates the probe. Retry once to recover a register
// already written by this operation. Never retry a mismatched value.
static BOOL readForRestore(const struct PciProbe* function, ULONG offset, unsigned width,
    ULONG* value, BOOL* good)
{
    if (readConfig(function->config, function->device, offset, width, value)) {
        return TRUE;
    }

    *good = FALSE;
    return readConfig(function->config, function->device, offset, width, value);
}

static BOOL readRegister(const struct PciProbe* function, ULONG offset, ULONG* value, BOOL* good)
{
    ULONG current;

    return readForRestore(function, 0, 4, &current, good) && current == function->identity &&
        readForRestore(function, 14, 1, &current, good) && current == function->header &&
        readForRestore(function, offset, 4, value, good) &&
        readForRestore(function, 4, 2, &current, good) && current == function->command;
}

static BOOL restoreRegister(const struct PciProbe* function, ULONG offset, ULONG original, ULONG mask)
{
    BOOL good = TRUE;
    ULONG value;

    if (!readRegister(function, offset, &value, &good) || value != mask ||
        !writeConfig(function->config, function->device, offset, 4, original)) {
        return FALSE;
    }

    return readConfig(function->config, function->device, offset, 4, &value) && value == original && good;
}

static BOOL sameTarget(const struct PciProbe* function, ULONG offset, ULONG low, ULONG high, BOOL wide)
{
    BOOL good = TRUE;
    ULONG value;

    return (!wide || (readConfig(function->config, function->device, offset + 4, 4, &value) && value == high)) &&
        readRegister(function, offset, &value, &good) && value == low && good;
}

// A change elsewhere in the header invalidates the sizing pass even
// when the next target still matches. Check the target separately since
// a 64-bit BAR can already be returning a mask in its low dword.
static BOOL sameOtherBars(const struct PciProbe* function, const struct PciBarSnapshot* snapshot,
    ULONG offset, BOOL wide)
{
    ULONG value;

    for (unsigned i = 0; i < snapshot->count; ++i) {
        ULONG reg = 0x10 + 4 * i;

        if (reg == offset || (wide && reg == offset + 4)) {
            continue;
        }

        if (!readConfig(function->config, function->device, reg, 4, &value) || value != snapshot->bars[i]) {
            return FALSE;
        }
    }

    ULONG rom = snapshot->count == 2 ? 0x38 : 0x30;

    return offset == rom || (readConfig(function->config, function->device, rom, 4, &value) &&
        value == snapshot->rom);
}

// A bridge can enter reset or change routing between mask writes. Check
// the target again after reading forwarding, device and power status.
static BOOL canProbe(const struct PciProbe* function, const struct PciBarSnapshot* snapshot,
    ULONG offset, ULONG low, ULONG high, BOOL wide)
{
    // Keep the class check out of readRegister so a mask already
    // written can be undone even if the programming interface changes.
    if (snapshot->count == 2) {
        if (!checkBridgeForwarding(function->config, function->device, &snapshot->forwarding)) {
            return FALSE;
        }
    }

    if (!probeRequestsIdle(function) || !sameProbeClass(function) ||
        !sameOtherBars(function, snapshot, offset, wide) || !sameTarget(function, offset, low, high, wide)) {
        return FALSE;
    }

    if (!snapshot->sata_layout) {
        return TRUE;
    }

    // Recheck the programming interface and assignments after SATAGC.
    // sameTarget finishes with the identity, header, target and command.
    return sameSataLayout(function->config, function->device, snapshot->sata_layout) &&
        sameProbeClass(function) && sameOtherBars(function, snapshot, offset, wide) &&
        sameTarget(function, offset, low, high, wide);
}

static BOOL probeRegister(const struct PciProbe* function, const struct PciBarSnapshot* snapshot, ULONG offset,
    ULONG low, ULONG high, BOOL wide, ULONG probe, ULONG* low_mask, ULONG* high_mask)
{
    const struct PciConfig* config = function->config;
    ULONG device = function->device;
    ULONG value;
    BOOL good = TRUE;

    // Check the target before using any saved capability offsets.
    // canProbe checks it again immediately before the write.
    if ((snapshot->count == 2 || hasProbeChecks(function)) && !sameTarget(function, offset, low, high, wide)) {
        return FALSE;
    }

    // writeConfig reports failure before issuing the store. A register
    // we did not write must not be included in the recovery sequence.
    if (!canProbe(function, snapshot, offset, low, high, wide) || !writeConfig(config, device, offset, 4, probe)) {
        return FALSE;
    }

    // Keep the first low mask for recovery. A different value after
    // writing the upper half must never become our restore condition.
    BOOL have_low = readForRestore(function, offset, 4, low_mask, &good);
    BOOL high_written = FALSE;

    if (wide && have_low && good) {
        // A device may already report the full upper mask in response
        // to the low write. Leave that dword untouched and require the
        // original value to return when we restore the low assignment.
        if (!readRegister(function, offset + 4, &value, &good) || !good) {
            good = FALSE;
        } else if (value == high) {
            high_written = canProbe(function, snapshot, offset, *low_mask, high, TRUE) &&
                writeConfig(config, device, offset + 4, 4, probe);
            good = high_written;
        } else if (value != 0xffffffff) {
            good = FALSE;
        }
    }

    BOOL have_high = wide && readForRestore(function, offset + 4, 4, high_mask, &good);

    // Check each mask again before replacing it. A failure on the high
    // dword must not prevent recovery of a low dword we still own.
    if (high_written && (!have_high || !restoreRegister(function, offset + 4, high, *high_mask))) {
        good = FALSE;
    }

    if (!have_low || !restoreRegister(function, offset, low, *low_mask)) {
        good = FALSE;
    }

    if (wide && !high_written) {
        return good && have_high && *high_mask == 0xffffffff &&
            readConfig(config, device, offset + 4, 4, &value) && value == high;
    }

    return good;
}

BOOL snapshotBars(const struct PciConfig* config, ULONG device, ULONG header, struct PciBarSnapshot* snapshot)
{
    header &= 0x7f;

    if (!snapshot || header > 1) {
        return FALSE;
    }

    unsigned count = header ? 2 : 6;
    ULONG* saved = snapshot->bars;
    ULONG rom_offset = header ? 0x38 : 0x30;

    // Snapshot and validate the complete header before the first write.
    for (unsigned i = 0; i < count; ++i) {
        if (!readConfig(config, device, 0x10 + 4 * i, 4, &saved[i])) {
            return FALSE;
        }
    }

    if (!readConfig(config, device, rom_offset, 4, &snapshot->rom) ||
        !readBarSizes(config, device, snapshot->shifts)) {
        return FALSE;
    }

    if (header && !readBridgeForwarding(config, device, &snapshot->forwarding)) {
        return FALSE;
    }

    // A zero standard BAR can still need placement. A zero expansion ROM
    // has neither an enabled mapping nor an address to reserve.
    snapshot->probe_decode = snapshot->rom ? 2 : 0;
    snapshot->memory_probes = 0;
    snapshot->skip_rom = FALSE;
    snapshot->sata_layout = 0;
    snapshot->qemu_sata = 0;
    snapshot->fixed_bar0_size = 0;
    snapshot->bridge_cap = 0;
    snapshot->express = 0;
    snapshot->pch_smbus = FALSE;
    snapshot->qemu_smbus = FALSE;
    unsigned memory = 0;

    for (unsigned i = 0; i < count; ++i) {
        if (saved[i] & 1) {
            if (saved[i] & 2) {
                return FALSE;
            }

            snapshot->probe_decode |= 1;
        } else {
            unsigned type = saved[i] & 6;

            if (type == 6) {
                return FALSE;
            }

            // A live size covers the entire BAR, including its upper
            // dword. Only unknown memory sizes require a mask write.
            if (!snapshot->shifts[i]) {
                snapshot->probe_decode |= 2;
                snapshot->memory_probes |= 1U << i;
            }

            if (type != 2) {
                memory |= 1U << i;
            }

            if (type == 4) {
                if (i + 1 == count) {
                    return FALSE;
                }

                ++i;
            }
        }
    }

    // Validate every described BAR before touching any other register.
    // A resizable entry names the low dword of a memory BAR.
    for (unsigned i = 0; i < 6; ++i) {
        unsigned shift = snapshot->shifts[i];
        if (!shift) {
            continue;
        }

        if (!(memory & (1U << i)) || (!(saved[i] & 4) && shift >= 32)) {
            return FALSE;
        }

        uint64_t address = saved[i] & ~UINT64_C(15);
        if (saved[i] & 4) {
            address |= (uint64_t)saved[i + 1] << 32;
        }

        if (address & ((UINT64_C(1) << shift) - 1)) {
            return FALSE;
        }
    }

    snapshot->count = count;
    return TRUE;
}

// Intel 100 Series/C230 PCH-H, 332691-001EN sections 14.1.10-13
// and 14.1.26. BAR4 implements I/O address bits 15:5. The other
// two I/O BARs still need their own size and decoder width probes.
ULONG pchSataMask(UBYTE layout, unsigned index)
{
    unsigned table = (layout >> 3) & 3;
    unsigned abar = layout & 7;

    switch (index) {
        case 0:
            return ~((32768U >> table) - 1);
        case 1:
            return 0xffffff00;
        case 4:
            return 0xffe1;
        case 5:
            return abar ? ~((8192U << abar) - 1) : 0xfffff800;
        default:
            return 0;
    }
}

static BOOL readResources(const struct PciProbe* function, const struct PciBarSnapshot* snapshot,
    struct PciResources* resources, BOOL include_unassigned_rom)
{
    if (!snapshot || !resources || (snapshot->count != 2 && snapshot->count != 6)) {
        return FALSE;
    }

    // Explicit probing still requires both spaces disabled. Catalog
    // discovery can keep the space with no sizing writes active.
    if (function && (function->command & (include_unassigned_rom ? 3 : snapshot->probe_decode))) {
        return FALSE;
    }

    const ULONG* saved = snapshot->bars;
    ULONG rom = snapshot->rom;
    ULONG rom_offset = snapshot->count == 2 ? 0x38 : 0x30;
    struct PciResources result = {.count = snapshot->count, .sata_layout = snapshot->sata_layout};

    for (unsigned i = 0; i < result.count; ++i) {
        BOOL wide = (saved[i] & 7) == 4;
        if (wide && i + 1 == result.count) {
            return FALSE;
        }

        uint64_t fixed = fixedBarMask(snapshot, i);
        ULONG high = wide ? saved[i + 1] : 0;
        ULONG low_mask = (ULONG)fixed, high_mask = fixed >> 32;

        if (snapshot->shifts[i]) {
            // Preserve the hardware attributes and the complete 64-bit
            // mask expected by the allocator without writing either half.
            uint64_t mask = UINT64_MAX << snapshot->shifts[i];
            low_mask = (ULONG)mask | (saved[i] & 15);
            high_mask = mask >> 32;
            result.resizable |= 1U << i;
        } else if (!saved[i] && !(snapshot->memory_probes & (1U << i))) {
            continue;
        } else if (!low_mask && (!function || !probeRegister(function, snapshot, 0x10 + 4 * i, saved[i], high, wide,
                       0xffffffff, &low_mask, &high_mask))) {
            return FALSE;
        }

        if (!decodeBar(saved[i], high, low_mask, high_mask, &result.bars[i])) {
            return FALSE;
        }

        if (wide) {
            ++i;
        }
    }

    if (!include_unassigned_rom && snapshot->skip_rom) {
        result.disabled_rom = rom;
    } else if (rom || include_unassigned_rom) {
        ULONG mask;

        // Keep the expansion-ROM enable bit clear throughout sizing.
        if (!function || !probeRegister(function, snapshot, rom_offset, rom, 0, FALSE, 0xfffff800, &mask, NULL) ||
            !decodeRomBar(rom, mask, &result.rom)) {
            return FALSE;
        }
    }

    if (function && (!sameProbeState(function) || !sameProbeClass(function) ||
        !sameSataLayout(function->config, function->device, snapshot->sata_layout))) {
        return FALSE;
    }

    if (function && snapshot->count == 2 &&
        !checkBridgeForwarding(function->config, function->device, &snapshot->forwarding)) {
        return FALSE;
    }

    // Explicit probes have no catalog caller to verify the final
    // assignments before publishing the result.
    if (include_unassigned_rom && !sameOtherBars(function, snapshot, 0, FALSE)) {
        return FALSE;
    }

    *resources = result;

    return TRUE;
}

BOOL probeSavedBars(const struct PciProbe* function, const struct PciBarSnapshot* snapshot,
    struct PciResources* resources)
{
    return readResources(function, snapshot, resources, FALSE);
}

BOOL probeResources(const struct PciConfig* config, ULONG device, struct PciResources* resources)
{
    struct PciBarSnapshot snapshot;
    struct PciProbe function = {.config = config, .device = device};

    return resources && readConfig(config, device, 0, 4, &function.identity) &&
        (function.identity & 65535) != 65535 && (function.identity & 65535) != 1 &&
        readConfig(config, device, 8, 4, &function.class_revision) &&
        readConfig(config, device, 14, 1, &function.header) &&
        readConfig(config, device, 4, 2, &function.command) &&
        snapshotBars(config, device, function.header, &snapshot) &&
        prepareProbe(&function) && readResources(&function, &snapshot, resources, TRUE);
}
