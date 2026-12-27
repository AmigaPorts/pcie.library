/* SPDX-License-Identifier: MPL-2.0 */
// Link with prepare, probe, capability, msi, resource, board, mapping,
// device and find using function sections and --gc-sections.
#include "catalog.h"

static ULONG registers[1024];
static unsigned writes;
static BOOL probe_xhci;
static enum PciAddressResult zero;
static ULONG change_on_map;
static BOOL move_shpc, stale_shpc;
static BOOL conflict, firmware;
static ULONG io_mask, sata_memory_mask;
static unsigned change_after;
static unsigned command_change_after;
static unsigned move_after, move_register;
static ULONG move_mask;

enum RestoreFault {
    NO_FAULT,
    READ_ONCE,
    READ_TWICE,
    MOVED_BAR,
    CHANGED_LAYOUT,
    CHANGED_COMMAND,
    MISMATCH,
    ABSENT
};

static enum RestoreFault restore_fault;
static unsigned layout_reads;
static BOOL mapped;

BOOL readConfig(const struct PciConfig* config, ULONG device, ULONG offset, unsigned width, ULONG* value)
{
    (void)config;

    if (device || offset >= sizeof(registers) || (offset & (width - 1))) {
        return FALSE;
    }

    // A successful layout read can coincide with I/O being re-enabled
    // before a mask write or mastering being cleared before recovery.
    if (offset == 0x9c && command_change_after && writes == command_change_after &&
        (writes != 5 || mapped)) {
        registers[1] ^= mapped ? 4 : 1;
        command_change_after = 0;
    }

    // The selector can still match after a function or assignment change.
    if (offset == 0x9c && move_after && writes == move_after && (writes != 5 || mapped)) {
        registers[move_register] ^= move_mask;
        move_after = 0;
    }

    // Fail the selector read during command recovery. Another owner
    // may change the function before the next attempt.
    if (mapped && offset == 0x9c && restore_fault != NO_FAULT) {
        ++layout_reads;
        if (layout_reads == 1) {
            if (restore_fault == MISMATCH || restore_fault == ABSENT) {
                *value = restore_fault == ABSENT ? UINT32_MAX : registers[0x9c / 4] ^ 1;
                return TRUE;
            }

            if (restore_fault == MOVED_BAR) {
                registers[4] ^= 0x100000;
            } else if (restore_fault == CHANGED_LAYOUT) {
                registers[0x9c / 4] ^= 1;
            } else if (restore_fault == CHANGED_COMMAND) {
                registers[1] ^= 4;
            }

            return FALSE;
        }

        if (restore_fault == READ_TWICE) {
            return FALSE;
        }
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
    ++writes;

    // Only the four slots following the assigned 64-bit MBAR need
    // sizing on the inactive xHCI function. None is implemented.
    if (probe_xhci && !device && registers[0] == 0xa12f8086) {
        return !(registers[1] & 7) && width == 4 && writes <= 8 &&
            offset == 0x18 + 4 * ((writes - 1) / 2) && value == (writes & 1 ? UINT32_MAX : 0);
    }

    // The AHCI fixture permits only I/O decode changes and two I/O BAR probes.
    if (device || registers[0] != 0xa1028086) {
        return FALSE;
    }

    if (offset == 4 && width == 2 && (value == 6 || value == 7)) {
        registers[1] = value;
    } else if (width == 4 && registers[1] == 6 && (offset == 0x18 || offset == 0x1c)) {
        registers[offset / 4] = (value & (offset == 0x18 ? 0xfff8 : 0xfffc)) | 1;
    } else {
        return FALSE;
    }

    if (writes == change_after) {
        registers[0x9c / 4] ^= 1;
    }

    return TRUE;
}

// One function, normally with no firmware assignments or window at zero.
BOOL readAssignedBars(APTR tree, APTR host, const struct PciFunction* function,
    const struct PciBarSnapshot* snapshot, struct PciResources* resources, BOOL* supplied)
{
    (void)tree;
    (void)host;
    (void)function;
    *supplied = firmware;
    if (firmware) {
        *resources = (struct PciResources){.count = snapshot->count};
        if (registers[0] == 0x29308086) {
            return decodeBar(snapshot->bars[4], 0, io_mask, 0, &resources->bars[4]);
        }

        if (registers[0] == 0x29228086) {
            return decodeBar(snapshot->bars[4], 0, io_mask, 0, &resources->bars[4]) &&
                decodeBar(snapshot->bars[5], 0, sata_memory_mask, 0, &resources->bars[5]);
        }

        if (registers[0] == 0x00011b36) {
            // A stale 4 KiB assignment still fits the translated window.
            ULONG mask = stale_shpc ? 0xfffff004 : 0xffffff04;
            return decodeBar(snapshot->bars[0], snapshot->bars[1], mask, UINT32_MAX, &resources->bars[0]);
        }

        if (registers[0] == 0xa1238086) {
            // Correct size but wrong decoder width for SBA.
            return decodeBar(snapshot->bars[0], snapshot->bars[1], 0xffffff04, UINT32_MAX, &resources->bars[0]) &&
                decodeBar(snapshot->bars[4], 0, 0xffffffe1, 0, &resources->bars[4]);
        }

        return decodeBar(snapshot->bars[0], snapshot->bars[1], 0xff000004, UINT32_MAX, &resources->bars[0]);
    }

    return TRUE;
}

BOOL checkCatalogAssignments(const struct PciCatalog* catalog, const struct PciDevice* device,
    const struct PciResources* resources)
{
    return catalog->first == device && resources->count == (device->info.function.header_type & 0x7f ? 2 : 6) &&
        !(conflict && (resources->bars[0].size || resources->bars[4].size || resources->bars[5].size));
}

enum PciAddressResult lookupPciAddress(APTR tree, APTR host, enum PciAddressSpace space,
    uint64_t base, uint64_t size, ULONG* address)
{
    (void)tree;
    (void)host;

    if (registers[0] == 0x29308086 && space == PCI_IO && (base == 0x700 || base == 0xd040) &&
        (size == 64 || size == 32)) {
        if (change_on_map) {
            registers[change_on_map / 4] ^= change_on_map == 0x20 ? 64 : 1;
        }

        *address = 0xfe000000 + (ULONG)base;
        return PCI_ADDRESS_MAPPED;
    }

    if (registers[0] == 0x29228086 && base) {
        if (space == PCI_IO && base == 0xd040 && size == 32) {
            *address = 0xfe00d040;
            return PCI_ADDRESS_MAPPED;
        }

        if (space == PCI_MEMORY32 && base == 0xc0000000 && (size == 4096 || size == 2048)) {
            if (change_on_map) {
                registers[change_on_map / 4] ^= change_on_map == 0x80 ? 0x800 : 1;
            }

            *address = 0xfa000000;
            return PCI_ADDRESS_MAPPED;
        }
    }

    if (registers[0] == 0xa1028086 && size && (base || space == PCI_IO)) {
        mapped = TRUE;
        *address = base ? (ULONG)base : 0xf0000000;
        return PCI_ADDRESS_MAPPED;
    }

    if (registers[0] == 0xa1238086 && space == PCI_IO && base == 0xefa0 && size == 32) {
        *address = 0xfe00efa0;
        return PCI_ADDRESS_MAPPED;
    }

    if ((registers[0] == 0x000c1b36 && space == PCI_MEMORY32 && base == 0xc0000000 && size == 4096) ||
        (registers[0] == 0x000e1b36 && space == PCI_MEMORY64 && base == UINT64_C(0x180000000) && size == 256)) {
        if (change_on_map == 0x34) {
            registers[0x34 / 4] = 0x60;
        } else if (change_on_map == 0x54) {
            registers[0x54 / 4] = 0x00724810;
            registers[0x48 / 4] = 0x0c;
        } else if (change_on_map == 0x50) {
            registers[0x50 / 4] = 0x900;
        }

        *address = 0xfa000000;
        return PCI_ADDRESS_MAPPED;
    }

    if (registers[0] == 0x00011b36 && space == PCI_MEMORY64 &&
        base == UINT64_C(0x180000000) && (size == 256 || size == 4096)) {
        if (move_shpc) {
            registers[0x48 / 4] = 0x5004;
            registers[0x50 / 4] = 0x0c;
        }

        registers[2] ^= change_on_map;
        *address = 0xfa000000;
        return PCI_ADDRESS_MAPPED;
    }

    if ((registers[0] == 0xa1218086 && space == PCI_MEMORY32 && base == 0xc0000000 && size == 0x4000) ||
        (registers[0] == 0xa1238086 && space == PCI_MEMORY64 && size == 256 &&
            (base == 0xc0000000 || base == UINT64_C(0x100000000))) ||
        (space == PCI_MEMORY64 && (base == 0xc0000000 || base == UINT64_C(0x100000000)) &&
            (size == 0x10000 || size == 0x4000 || size == 0x1000)) ||
        ((space == PCI_MEMORY64 || space == PCI_MEMORY32) && base == 0xc0000000 && size == 0x1000000)) {
        registers[2] ^= change_on_map;
        change_on_map = 0;
        *address = 0xfa000000;
        return PCI_ADDRESS_MAPPED;
    }

    return space == PCI_MEMORY32 && !base && size == 1 ? zero : PCI_ADDRESS_INVALID;
}

BOOL translatePciAddress(APTR tree, APTR host, enum PciAddressSpace space,
    uint64_t base, uint64_t size, ULONG* address)
{
    return lookupPciAddress(tree, host, space, base, size, address) == PCI_ADDRESS_MAPPED;
}

static void setup(ULONG class_revision, ULONG message)
{
    registers[0] = 0x56781234;
    registers[1] = 0x00100006;
    registers[2] = class_revision;
    registers[3] = 0;
    change_on_map = 0;
    conflict = firmware = FALSE;
    registers[4] = 0xc0000004;
    registers[5] = 0;
    registers[6] = 0;
    registers[8] = 0;
    registers[12] = 0xfffc0000;
    registers[14] = 0;
    registers[0x34 / 4] = 0x40;
    registers[0x40 / 4] = 0x00027010;
    registers[0x70 / 4] = message;
    registers[0x74 / 4] = 0;
    registers[0x78 / 4] = 0x800;
    registers[0x100 / 4] = 0x10015;
    registers[0x104 / 4] = 0x300;
    registers[0x108 / 4] = 0x420;
    zero = PCI_ADDRESS_OUTSIDE_WINDOW;
}

static BOOL check(ULONG message, unsigned scenario)
{
    struct PciConfig config = {0};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = 0x1234, .device_id = 0x5678, .class_code = 0x0c0330, .revision = 3},
        .info.command = 6
    };
    struct PciCatalog catalog = {&device, &device, 1};

    setup(0x0c033003, message);
    switch (scenario) {
        case 0:
            break;
        case 1:
            zero = PCI_ADDRESS_MAPPED;
            break;
        case 2:
            zero = PCI_ADDRESS_INVALID;
            break;
        case 3:
            registers[6] = 0xd0000000;
            break;
        case 4:
            registers[6] = 0xc041;
            break;
        case 5:
            registers[12] |= 1;
            break;
        case 6:
            device.info.function.class_code = 0x010601;
            registers[2] = 0x01060103;
            break;
        case 7:
            registers[0x74 / 4] = 2;
            break;
        case 8:
            registers[0x78 / 4] = 2;
            break;
        case 9:
            registers[2] = 0x0c032003;
            break;
        case 10:
            change_on_map = 0x1000;
            break;
        case 11:
            change_on_map = 1;
            break;
    }

    BOOL ready = prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board);
    if (scenario) {
        return !ready && !device.resources_prepared && !writes;
    }

    return ready && device.resources_prepared && !writes && device.board.base_address[0] == 0xfa000000 &&
        device.resources.bars[0].size == 0x1000000 && !device.resources.bars[2].size &&
        device.resources.disabled_rom == 0xfffc0000 && !device.resources.rom.size;
}

// A bridge has a live size for BAR0 and MSI-X enabled. BAR1 must
// remain untouched unless the host or an MSI-X array needs it.
static BOOL checkBridge(unsigned scenario)
{
    struct PciConfig config = {.last_bus = 1};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = 0x1234, .device_id = 0x5678, .class_code = 0x060400, .header_type = 1},
        .info.command = 6
    };
    struct PciCatalog catalog = {&device, &device, 1};

    setup(0x06040000, 0x80000011);
    registers[3] = 0x10000;
    registers[4] = 0xc0000000;
    registers[6] = 0x10100;
    registers[12] = 0;
    registers[14] = 0xfffc0000;

    switch (scenario) {
        case 0:
            break;
        case 1:
            zero = PCI_ADDRESS_MAPPED;
            break;
        case 2:
            zero = PCI_ADDRESS_INVALID;
            break;
        case 3:
            registers[0x74 / 4] = 1;
            break;
        case 4:
            registers[0x78 / 4] |= 1;
            break;
        case 5:
            registers[6] = 0x20100;
            break;
        case 6:
            registers[5] = 0xd0000000;
            break;
        case 7:
            registers[14] |= 1;
            break;
    }

    if (!readBridgeForwarding(&config, 0, &device.info.forwarding)) {
        return FALSE;
    }

    BOOL ready = prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board);
    if (scenario) {
        return !ready && !device.resources_prepared && !writes;
    }

    return ready && device.resources_prepared && !writes && device.board.base_address[0] == 0xfa000000 &&
        device.resources.bars[0].size == 0x1000000 && !device.resources.bars[1].size &&
        device.resources.disabled_rom == 0xfffc0000;
}

static BOOL checkShpcBridge(unsigned scenario)
{
    struct PciConfig config = {.last_bus = 1};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = 0x1b36, .device_id = 1, .class_code = 0x060400, .header_type = 1},
        .info.command = 0x103
    };
    struct PciCatalog catalog = {&device, &device, 1};

    setup(0x06040000, 0);
    registers[0] = 0x00011b36;
    registers[1] = 0x100103;
    registers[3] = 0x10000;
    registers[4] = 0x80000004;
    registers[5] = 1;
    registers[6] = 0x10100;
    registers[12] = 0;
    registers[0x34 / 4] = 0x4c;
    registers[0x4c / 4] = 0x01804805;
    registers[0x48 / 4] = 0x4004;
    registers[0x40 / 4] = 0x0c;
    registers[0x100 / 4] = 0;
    move_shpc = stale_shpc = FALSE;

    switch (scenario) {
        case 0:
            break;
        case 1:
            registers[0x34 / 4] = 0x48;
            break;
        case 2:
            device.info.function.revision = 1;
            registers[2] |= 1;
            break;
        case 3:
            device.info.function.device_id = 2;
            registers[0] = 0x00021b36;
            break;
        case 4:
            registers[0x40 / 4] = 0x09;
            break;
        case 5:
            registers[0x48 / 4] = 0x400c;
            break;
        case 6:
            registers[0x40 / 4] = 0x440c;
            break;
        case 7:
            registers[4] |= 8;
            break;
        case 8:
            registers[4] |= 128;
            break;
        case 9:
            registers[6] = 0x20100;
            break;
        case 10:
            change_on_map = 1;
            break;
        case 11:
            move_shpc = TRUE;
            break;
        case 12:
            conflict = TRUE;
            break;
        case 13:
            firmware = TRUE;
            stale_shpc = TRUE;
            break;
        case 14:
            registers[0x40 / 4] = 0x600c;
            registers[0x60 / 4] = 0x10;
            break;
        case 15:
            firmware = TRUE;
            break;
    }

    if (!readBridgeForwarding(&config, 0, &device.info.forwarding)) {
        return FALSE;
    }

    BOOL ready = prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board);
    if (scenario >= 2 && scenario <= 14) {
        // Unknown layouts can remain pending. A malformed capability,
        // stale mapping or conflict must fail discovery.
        BOOL pending = scenario == 2 || scenario == 3 || scenario == 4 || scenario == 7;
        return ready == pending && !device.resources_prepared && !writes;
    }

    const struct PciBar* bar = &device.resources.bars[0];
    return ready && device.resources_prepared && !writes && !device.resources.resizable &&
        device.board.base_address[0] == 0xfa000000 && bar->size == 256 &&
        bar->mask == UINT64_C(0xffffffffffffff04) && bar->address == UINT64_C(0x180000000);
}

static BOOL checkExpressBridge(BOOL root, unsigned scenario)
{
    struct PciConfig config = {.last_bus = 1};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = 0x1b36, .device_id = root ? 0x000c : 0x000e,
            .class_code = 0x060400, .header_type = 1},
        .info.command = 0x103
    };
    struct PciCatalog catalog = {&device, &device, 1};

    setup(0x06040000, 0);
    registers[0] = root ? 0x000c1b36 : 0x000e1b36;
    registers[1] = 0x100103;
    registers[3] = 0x10000;
    registers[4] = root ? 0xc0000000 : 0x80000004;
    registers[5] = root ? 0 : 1;
    registers[6] = 0x10100;
    registers[12] = 0;
    registers[0x34 / 4] = 0x54;
    registers[0x54 / 4] = root ? 0x01424810 : 0x00724010;
    registers[0x48 / 4] = 0x4011;
    registers[0x4c / 4] = 0;
    registers[0x50 / 4] = 0x800;
    registers[0x40 / 4] = root ? 0x0d : 0x0c;
    registers[0x100 / 4] = 0;

    switch (scenario) {
        case 0:
            break;
        case 1:
            registers[0x54 / 4] ^= 0x00300000;
            break;
        case 2:
            device.info.function.revision = 1;
            registers[2] |= 1;
            break;
        case 3:
            registers[0x54 / 4] &= ~0xff00U;
            break;
        case 4:
            registers[0x54 / 4] = (registers[0x54 / 4] & ~0xff00U) | 0x5800;
            registers[0x58 / 4] = root ? 0x4809 : 0x4009;
            break;
        case 5:
            registers[0x40 / 4] = root ? 0x0c : 0x440c;
            break;
        case 6:
            registers[6] = 0x20100;
            break;
        case 7:
            conflict = TRUE;
            break;
        case 8:
            registers[4] |= 128;
            break;
        case 9:
            // Move the PCIe capability during translation.
            registers[0x60 / 4] = registers[0x54 / 4];
            change_on_map = 0x34;
            break;
        case 10:
            // Change the pending bit array or SHPC chain after sizing.
            change_on_map = root ? 0x50 : 0x54;
            break;
        case 11:
            registers[0x48 / 4] |= 0x10000;
            break;
        case 12:
            registers[0x4c / 4] = 8;
            break;
        case 13:
            registers[0x50 / 4] |= 1;
            break;
    }

    if (!readBridgeForwarding(&config, 0, &device.info.forwarding)) {
        return FALSE;
    }

    BOOL ready = prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board);
    if (scenario) {
        return ready == (scenario == 2) && !device.resources_prepared && !writes;
    }

    const struct PciBar* bar = &device.resources.bars[0];
    return ready && device.resources_prepared && !writes && !device.resources.resizable &&
        device.board.base_address[0] == 0xfa000000 && bar->size == (root ? 4096 : 256) &&
        bar->mask == (root ? 0xfffff000 : UINT64_C(0xffffffffffffff04)) &&
        bar->address == (root ? 0xc0000000 : UINT64_C(0x180000000));
}

static BOOL checkFixedBar0(ULONG identity, ULONG class_revision, ULONG size, unsigned scenario)
{
    struct PciConfig config = {0};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = identity & 65535, .device_id = identity >> 16,
            .class_code = class_revision >> 8, .revision = class_revision & 255, .header_type = 0x80},
        .info.command = 6
    };
    struct PciCatalog catalog = {&device, &device, 1};

    setup(class_revision, 0x80000011);
    registers[0] = identity;
    registers[3] = 0x00800000;
    registers[12] = 0;
    registers[0x100 / 4] = 0;

    switch (scenario) {
        case 0:
            break;
        case 1:
            registers[4] = 4;
            registers[5] = 1;
            break;
        case 2:
            device.info.function.device_id = 0xa130;
            registers[0] = 0xa1300000 | device.info.function.vendor_id;
            break;
        case 3:
            device.info.function.class_code = 0x0c0320;
            registers[2] = 0x0c032000 | device.info.function.revision;
            break;
        case 4:
            registers[4] |= size / 2;
            break;
        case 5:
            registers[4] = 4;
            break;
        case 6:
            registers[4] |= 8;
            break;
        case 7:
            registers[6] = 0xd0000000;
            break;
        case 8:
            zero = PCI_ADDRESS_MAPPED;
            break;
        case 9:
            registers[0x74 / 4] = 2;
            break;
        case 10:
            change_on_map = 1;
            break;
        case 11:
            conflict = TRUE;
            break;
        case 12:
            firmware = TRUE;
            break;
        case 13:
            device.info.command = 0;
            registers[1] &= ~7U;
            break;
        case 14:
            device.info.function.revision++;
            registers[2]++;
            break;
    }

    BOOL ready = prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board);
    if (scenario > 1) {
        return !ready && !device.resources_prepared && !writes;
    }

    const struct PciBar* bar = &device.resources.bars[0];
    return ready && device.resources_prepared && !writes && !device.resources.resizable &&
        device.board.base_address[0] == 0xfa000000 && bar->size == size &&
        bar->mask == (~(uint64_t)(size - 1) | 4) &&
        bar->address == (scenario ? UINT64_C(0x100000000) : 0xc0000000);
}

static BOOL checkPchSystem(BOOL smbus, ULONG command, unsigned scenario)
{
    struct PciConfig config = {0};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = 0x8086, .device_id = smbus ? 0xa123 : 0xa121,
            .class_code = smbus ? 0x0c0500 : 0x058000},
        .info.command = command
    };
    struct PciCatalog catalog = {&device, &device, 1};

    setup(device.info.function.class_code << 8, 0);
    registers[0] = (ULONG)device.info.function.device_id << 16 | 0x8086;
    registers[1] = command;
    registers[4] = smbus ? 0xc0000004 : 0xc0000000;
    registers[8] = smbus ? 0xefa1 : 0;
    registers[12] = 0;
    registers[0x100 / 4] = 0;

    switch (scenario) {
        case 1:
            registers[4] = 4;
            registers[5] = 1;
            break;
        case 2:
            registers[4] |= 0x80;
            break;
        case 3:
            registers[4] ^= 4;
            break;
        case 4:
            registers[6] = 0x501;
            break;
        case 5:
            change_on_map = 1;
            break;
        case 6:
            registers[8] |= 0x10000;
            break;
        case 7:
            firmware = TRUE;
            break;
    }

    BOOL ready = prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board);
    if (scenario > 1 || (scenario && !smbus)) {
        return !device.resources_prepared && !writes;
    }

    const struct PciBar* memory = &device.resources.bars[0];
    const struct PciBar* ports = &device.resources.bars[4];

    return ready && device.resources_prepared && !writes && registers[1] == command &&
        device.board.base_address[0] == 0xfa000000 &&
        memory->address == (scenario ? UINT64_C(0x100000000) : 0xc0000000) &&
        memory->size == (smbus ? 256 : 0x4000) &&
        memory->mask == (smbus ? UINT64_C(0xffffffffffffff04) : 0xffffc000) &&
        (!smbus || (ports->address == 0xefa0 && ports->size == 32 && ports->mask == 0xffe1 &&
            device.board.base_address[4] == 0xfe00efa0));
}

static BOOL checkInactiveXhci(BOOL high)
{
    struct PciConfig config = {0};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = 0x8086, .device_id = 0xa12f, .class_code = 0x0c0330}
    };
    struct PciCatalog catalog = {&device, &device, 1};

    setup(0x0c033000, 0x11);
    registers[0] = 0xa12f8086;
    registers[1] &= ~7U;
    registers[4] = high ? 4 : 0xc0000004;
    registers[5] = high ? 1 : 0;
    registers[12] = 0;
    registers[0x100 / 4] = 0;

    if (!prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board) ||
        device.resources_prepared || writes) {
        return FALSE;
    }

    probe_xhci = TRUE;
    BOOL ready = prepareAssignedDevice(&config, &catalog, &catalog, &device.board);
    probe_xhci = FALSE;

    const struct PciBar* bar = &device.resources.bars[0];
    BOOL valid = ready && device.resources_prepared && writes == 8 && !device.resources.resizable &&
        device.board.base_address[0] == 0xfa000000 && bar->size == 0x10000 &&
        bar->mask == UINT64_C(0xffffffffffff0004) &&
        bar->address == (high ? UINT64_C(0x100000000) : 0xc0000000);

    writes = 0;
    return valid;
}

static BOOL checkQemuSmbus(unsigned scenario, BOOL direct)
{
    struct PciConfig config = {0};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = 0x8086, .device_id = 0x2930, .class_code = 0x0c0500,
            .revision = 2, .header_type = 0x80},
        .info.command = 0x103,
        .info.has_subsystem = TRUE,
        .info.subsystem_vendor = 0x1af4,
        .info.subsystem_device = 0x1100
    };
    struct PciCatalog catalog = {&device, &device, 1};

    setup(0x0c050002, 0);
    registers[0] = 0x29308086;
    registers[1] = 0x103;
    registers[3] = 0x800000;
    registers[4] = registers[7] = registers[9] = registers[12] = 0;
    registers[8] = 0x701;
    registers[0x2c / 4] = 0x11001af4;
    registers[0x100 / 4] = 0;
    io_mask = 0xffffffc1;

    switch (scenario) {
        case 0:
            break;
        case 1:
            firmware = TRUE;
            break;
        case 2:
            registers[8] = 0xd041;
            break;
        case 3:
            device.info.subsystem_vendor = 0x8086;
            registers[0x2c / 4] = 0x11008086;
            break;
        case 4:
            device.info.function.revision = 3;
            registers[2] |= 1;
            break;
        case 5:
            device.info.function.class_code ^= 1;
            registers[2] ^= 0x100;
            break;
        case 6:
            registers[8] = 1;
            break;
        case 7:
            registers[9] = 0xc0000000;
            break;
        case 8:
            registers[12] = 0xfffc0000;
            break;
        case 9:
            device.info.command = registers[1] = 0x100;
            break;
        case 10:
            zero = PCI_ADDRESS_MAPPED;
            break;
        case 11:
            registers[0x2c / 4] ^= 1;
            break;
        case 12:
            registers[8] |= 32;
            break;
        case 13:
            conflict = TRUE;
            break;
        case 14:
            change_on_map = 0x2c;
            break;
        case 15:
            change_on_map = 0x20;
            break;
        case 16:
            change_on_map = 4;
            break;
        case 17:
            firmware = TRUE;
            io_mask = 0xffc1;
            break;
        case 18:
            firmware = TRUE;
            io_mask = 0xffffffe1;
            break;
    }

    BOOL ready = direct ? prepareAssignedDevice(&config, &catalog, &catalog, &device.board) :
                          prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board);
    if (scenario >= 3) {
        // Other layouts remain pending. Stale or conflicting assignments fail.
        return ready == (scenario <= 10) && !device.resources_prepared && !writes &&
            device.resources.bars[4].mask == (scenario == 10 ? 0xffffffc1 : 0);
    }

    const struct PciBar* bar = &device.resources.bars[4];
    return ready && device.resources_prepared && !writes && registers[1] == 0x103 &&
        bar->size == 64 && bar->mask == 0xffffffc1 && device.board.base_size[4] == 0xffffffc1 &&
        device.board.base_address[4] == (scenario == 2 ? 0xfe00d040 : 0xfe000700);
}

static BOOL checkQemuSata(unsigned scenario, BOOL direct)
{
    struct PciConfig config = {0};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = 0x8086, .device_id = 0x2922, .class_code = 0x010601,
            .revision = 2, .header_type = 0x80},
        .info.command = 0x107,
        .info.has_subsystem = TRUE,
        .info.subsystem_vendor = 0x1af4,
        .info.subsystem_device = 0x1100
    };
    struct PciCatalog catalog = {&device, &device, 1};

    setup(0x01060102, 0);
    registers[0] = 0x29228086;
    registers[1] = 0x100107;
    registers[3] = 0x800000;
    registers[4] = registers[7] = 0;
    registers[8] = 0xd041;
    registers[9] = 0xc0000000;
    registers[0x2c / 4] = 0x11001af4;
    registers[12] = 0;
    registers[0x34 / 4] = 0x80;
    registers[0x80 / 4] = 0x80a805;
    registers[0xa8 / 4] = 0x100012;
    registers[0xac / 4] = 0x48;
    registers[0x100 / 4] = 0;
    io_mask = 0xffffffe1;
    sata_memory_mask = 0xfffff000;

    switch (scenario) {
        case 0:
            break;
        case 1:
            firmware = TRUE;
            break;
        case 2:
            device.info.subsystem_vendor = 0x8086;
            registers[0x2c / 4] = 0x11008086;
            break;
        case 3:
            device.info.function.revision = 3;
            registers[2] |= 1;
            break;
        case 4:
            registers[0x80 / 4] = 0x800005;
            break;
        case 5:
            registers[0xac / 4] = 0x28;
            break;
        case 6:
            registers[4] = 0x81000000;
            break;
        case 7:
            registers[8] = 1;
            break;
        case 8:
            registers[9] = 0;
            break;
        case 9:
            zero = PCI_ADDRESS_MAPPED;
            break;
        case 10:
            registers[0x2c / 4] ^= 1;
            break;
        case 11:
            registers[0xa8 / 4] |= 0xac00;
            break;
        case 12:
            registers[8] |= 4;
            break;
        case 13:
            registers[9] |= 0x800;
            break;
        case 14:
            conflict = TRUE;
            break;
        case 15:
            change_on_map = 0x2c;
            break;
        case 16:
            change_on_map = 0xac;
            break;
        case 17:
            // Move the unmodified capability from 0xa8 to 0xa0.
            registers[0xa0 / 4] = registers[0xa8 / 4];
            registers[0xa4 / 4] = registers[0xac / 4];
            change_on_map = 0x80;
            break;
        case 18:
            firmware = TRUE;
            io_mask = 0xffe1;
            break;
        case 19:
            firmware = TRUE;
            sata_memory_mask = 0xfffff800;
            break;
        case 20:
            device.info.command = 0x100;
            registers[1] = 0x100100;
            break;
    }

    BOOL ready = direct ? prepareAssignedDevice(&config, &catalog, &catalog, &device.board) :
                          prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board);
    if (scenario >= 2) {
        // Other layouts and idle endpoints still need normal sizing.
        if (scenario < 9 || scenario == 20) {
            return ready && !device.resources_prepared && !writes &&
                !device.resources.bars[4].mask && !device.resources.bars[5].mask;
        }

        return ready == (scenario == 9) && !device.resources_prepared && !writes;
    }

    const struct PciBar* bars = device.resources.bars;
    return ready && device.resources_prepared && !writes && registers[1] == 0x100107 &&
        bars[4].size == 32 && bars[4].mask == 0xffffffe1 && device.board.base_address[4] == 0xfe00d040 &&
        bars[5].size == 4096 && bars[5].mask == 0xfffff000 && device.board.base_address[5] == 0xfa000000;
}

// Synthetic assignments aligned for every valid MSS and ASSEL value.
static void setupPchSata(ULONG control, ULONG command)
{
    setup(0x01060100, 0);
    registers[0] = 0xa1028086;
    registers[1] = command;
    registers[4] = 0x81000000;
    registers[5] = 0x81200000;
    registers[6] = 0x5041;
    registers[7] = 0x5049;
    registers[8] = 0x5021;
    registers[9] = 0x81400000;
    registers[12] = 0;
    registers[0x9c / 4] = control;

    writes = 0;
    change_after = 0;
    mapped = FALSE;
    layout_reads = 0;
}

static BOOL checkPchSata(ULONG control, unsigned change)
{
    static const ULONG table_sizes[] = {32768, 16384, 8192};
    static const ULONG abar_sizes[] = {2048, 16384, 32768, 65536, 131072, 262144, 524288};
    struct PciConfig config = {0};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = 0x8086, .device_id = 0xa102, .class_code = 0x010601},
        .info.command = 7
    };
    struct PciCatalog catalog = {&device, &device, 1};
    unsigned change_command = command_change_after;

    setupPchSata(control, 7);
    change_after = change;

    BOOL ready = prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board);
    unsigned table = (control >> 3) & 3;
    unsigned abar = control & 7;

    if ((control & 0x10000) || table == 3 || abar == 7) {
        return !ready && !writes && !device.resources_prepared;
    }

    if (!ready || writes || device.resources_prepared || device.resources.resizable ||
        device.resources.bars[0].size != table_sizes[table] || device.resources.bars[1].size != 256 ||
        device.resources.bars[4].mask != 0xffe1 || device.resources.bars[5].size != abar_sizes[abar]) {
        return FALSE;
    }

    if (change == 7) {
        // Change the selector between preflight and sizing.
        registers[0x9c / 4] ^= 1;
    }

    ready = prepareAssignedDevice(&config, &catalog, &catalog, &device.board);
    if (registers[6] != 0x5041 || registers[7] != 0x5049) {
        return FALSE;
    }

    if (change_command) {
        return !command_change_after && !ready && !device.resources_prepared &&
            writes == change_command && registers[1] == (change_command == 5 ? 2u : 7u);
    }

    if (restore_fault != NO_FAULT) {
        BOOL restore = restore_fault == READ_ONCE;
        BOOL reread = restore || restore_fault == READ_TWICE || restore_fault == CHANGED_LAYOUT;
        ULONG command = restore_fault == CHANGED_COMMAND ? 2 : 6;

        if (restore) {
            command |= 1;
        }

        return !ready && !device.resources_prepared && mapped && registers[1] == command &&
            writes == (restore ? 6u : 5u) && layout_reads == (reread ? 2u : 1u);
    }

    if (change) {
        // A mask already written must still be restored.
        unsigned expected = change == 7 ? 0 : change + (change == 2 || change == 4);
        return !ready && !device.resources_prepared && writes == expected;
    }

    return ready && device.resources_prepared && !device.resources.resizable && writes == 6 &&
        registers[1] == 7 && device.board.base_size[0] == ~(table_sizes[table] - 1) &&
        device.board.base_size[1] == 0xffffff00 && device.board.base_size[2] == 0xfff9 &&
        device.board.base_size[3] == 0xfffd && device.board.base_size[4] == 0xffe1 &&
        device.resources.bars[5].size == abar_sizes[abar];
}

static BOOL checkSataChange(unsigned step, unsigned index, ULONG mask)
{
    struct PciConfig config = {0};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = 0x8086, .device_id = 0xa102, .class_code = 0x010601},
        .info.command = 7
    };
    struct PciCatalog catalog = {&device, &device, 1};

    setupPchSata(0x10, 7);
    if (!prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board) || writes) {
        return FALSE;
    }

    ULONG expected = registers[index] ^ mask;
    move_register = index;
    move_mask = mask;
    move_after = step;

    // At the last publication check I/O has already been restored.
    // Never write another mask or restore decoding on a changed function.
    return !prepareAssignedDevice(&config, &catalog, &catalog, &device.board) &&
        !device.resources_prepared && !move_after && writes == step &&
        registers[1] == (step == 6 ? 7u : 6u) && registers[index] == expected;
}

static BOOL checkZeroSataPorts(unsigned zero_ports, ULONG command)
{
    struct PciConfig config = {0};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = 0x8086, .device_id = 0xa102, .class_code = 0x010601},
        .info.command = command
    };
    struct PciCatalog catalog = {&device, &device, 1};
    const ULONG masks[] = {0xfff9, 0xfffd, 0xffe1};
    unsigned expected_writes = (command & 1) ? 6 : 4;
    ULONG ports[3];

    setupPchSata(0x10, command);
    for (unsigned i = 0; i < 3; ++i) {
        if (zero_ports & (1U << i)) {
            registers[6 + i] = 1;
        }

        ports[i] = registers[6 + i];
    }

    if (!prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board) || writes ||
        !prepareAssignedDevice(&config, &catalog, &catalog, &device.board) ||
        !device.resources_prepared || writes != expected_writes || registers[1] != command) {
        return FALSE;
    }

    for (unsigned i = 0; i < 3; ++i) {
        if (registers[6 + i] != ports[i] || device.board.base_size[2 + i] != masks[i]) {
            return FALSE;
        }
    }

    return TRUE;
}

int main(void)
{
    const ULONG messages[] = {0x00010005, 0x80000011, 0xc0000011};

    for (unsigned i = 0; i < 3; ++i) {
        for (unsigned scenario = 0; scenario < 12; ++scenario) {
            if (!i && (scenario == 7 || scenario == 8)) {
                continue;
            }

            if (!check(messages[i], scenario)) {
                return 1 + 12 * i + scenario;
            }
        }
    }

    for (unsigned scenario = 0; scenario < 8; ++scenario) {
        if (!checkBridge(scenario)) {
            return 40 + scenario;
        }
    }

    for (unsigned scenario = 0; scenario < 16; ++scenario) {
        if (!checkShpcBridge(scenario)) {
            return 200 + scenario;
        }
    }

    for (unsigned scenario = 0; scenario < 14; ++scenario) {
        if (!checkExpressBridge(TRUE, scenario) || (scenario < 11 && !checkExpressBridge(FALSE, scenario))) {
            return 180 + scenario;
        }
    }

    for (unsigned scenario = 0; scenario < 14; ++scenario) {
        if (!checkFixedBar0(0xa12f8086, 0x0c033000, 0x10000, scenario)) {
            return 50 + scenario;
        }

        if (!checkFixedBar0(0xa1318086, 0x11800000, 0x1000, scenario) ||
            !checkFixedBar0(0xa13a8086, 0x07800000, 0x1000, scenario) ||
            !checkFixedBar0(0xa13b8086, 0x07800000, 0x1000, scenario)) {
            return 150 + scenario;
        }
    }

    for (unsigned scenario = 0; scenario < 15; ++scenario) {
        if (!checkFixedBar0(0x000d1b36, 0x0c033001, 0x4000, scenario)) {
            return 220 + scenario;
        }
    }

    for (unsigned command = 1; command < 8; ++command) {
        for (unsigned scenario = 0; scenario < 8; ++scenario) {
            if (!checkPchSystem(FALSE, command, scenario) || !checkPchSystem(TRUE, command, scenario)) {
                return 170 + scenario;
            }
        }
    }

    if (!checkInactiveXhci(FALSE) || !checkInactiveXhci(TRUE)) {
        return 130;
    }

    for (unsigned scenario = 0; scenario < 19; ++scenario) {
        if (!checkQemuSmbus(scenario, FALSE) || (scenario < 3 && !checkQemuSmbus(scenario, TRUE))) {
            return 37;
        }
    }

    for (unsigned scenario = 0; scenario < 21; ++scenario) {
        if (!checkQemuSata(scenario, FALSE) || (scenario < 2 && !checkQemuSata(scenario, TRUE))) {
            return 235 + scenario;
        }
    }

    for (unsigned control = 0; control < 32; ++control) {
        if (!checkPchSata(control, 0)) {
            return 70 + control;
        }
    }

    if (!checkPchSata(0x10000, 0)) {
        return 102;
    }

    for (unsigned change = 1; change <= 7; ++change) {
        if (!checkPchSata(0x10, change)) {
            return 102 + change;
        }
    }

    for (restore_fault = READ_ONCE; restore_fault <= ABSENT; ++restore_fault) {
        if (!checkPchSata(0x10, 0)) {
            return 109 + restore_fault;
        }
    }

    restore_fault = NO_FAULT;
    for (unsigned step = 1; step <= 5; step += 2) {
        command_change_after = step;
        if (!checkPchSata(0x10, 0)) {
            return 116 + step;
        }
    }

    for (unsigned zero_ports = 1; zero_ports < 8; ++zero_ports) {
        if (!checkZeroSataPorts(zero_ports, 6) || !checkZeroSataPorts(zero_ports, 7)) {
            return 122 + zero_ports;
        }
    }

    // Before each mask, during command recovery and just before publication.
    static const unsigned steps[] = {1, 3, 5, 6};

    for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        for (unsigned index = 0; index < 6; ++index) {
            if (!checkSataChange(steps[i], 4 + index, 0x1000)) {
                return 130 + steps[i];
            }
        }

        // Device ID, programming interface and header type.
        if (!checkSataChange(steps[i], 0, 0x10000) || !checkSataChange(steps[i], 2, 0x100) ||
            !checkSataChange(steps[i], 3, 0x800000)) {
            return 140 + steps[i];
        }
    }

    return 0;
}
