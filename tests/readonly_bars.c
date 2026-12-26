/* SPDX-License-Identifier: MPL-2.0 */
// Link with prepare, probe, capability, msi, resource, board, mapping,
// device and find using function sections and --gc-sections.
#include "catalog.h"

static ULONG registers[1024];
static unsigned writes;
static enum PciAddressResult zero;
static ULONG change_on_map;
static BOOL conflict, firmware;

BOOL readConfig(const struct PciConfig* config, ULONG device, ULONG offset, unsigned width, ULONG* value)
{
    (void)config;

    if (device || offset >= sizeof(registers) || (offset & (width - 1))) {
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
    (void)offset;
    (void)width;
    (void)value;
    ++writes;
    return FALSE;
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
        *resources = (struct PciResources){.count = 6};
        return decodeBar(snapshot->bars[0], snapshot->bars[1], 0xff000004, UINT32_MAX, &resources->bars[0]);
    }

    return TRUE;
}

BOOL checkCatalogAssignments(const struct PciCatalog* catalog, const struct PciDevice* device,
    const struct PciResources* resources)
{
    return catalog->first == device && resources->count == (device->info.function.header_type & 0x7f ? 2 : 6) &&
        !(conflict && resources->bars[0].size == 0x10000);
}

enum PciAddressResult lookupPciAddress(APTR tree, APTR host, enum PciAddressSpace space,
    uint64_t base, uint64_t size, ULONG* address)
{
    (void)tree;
    (void)host;

    if ((space == PCI_MEMORY64 && (base == 0xc0000000 || base == UINT64_C(0x100000000)) && size == 0x10000) ||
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

static BOOL checkPchXhci(unsigned scenario)
{
    struct PciConfig config = {0};
    struct PciDevice device = {
        .config = &config,
        .info.function = {.vendor_id = 0x8086, .device_id = 0xa12f, .class_code = 0x0c0330, .header_type = 0x80},
        .info.command = 6
    };
    struct PciCatalog catalog = {&device, &device, 1};

    setup(0x0c033000, 0x80000011);
    registers[0] = 0xa12f8086;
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
            device.info.function.device_id++;
            registers[0] += 0x10000;
            break;
        case 3:
            device.info.function.class_code = 0x0c0320;
            registers[2] = 0x0c032000;
            break;
        case 4:
            registers[4] |= 0x8000;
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
    }

    BOOL ready = prepareReadOnlyDevice(&config, &catalog, &catalog, &device.board);
    if (scenario > 1) {
        return !ready && !device.resources_prepared && !writes;
    }

    const struct PciBar* bar = &device.resources.bars[0];
    return ready && device.resources_prepared && !writes && !device.resources.resizable &&
        device.board.base_address[0] == 0xfa000000 && bar->size == 0x10000 &&
        bar->mask == UINT64_C(0xffffffffffff0004) &&
        bar->address == (scenario ? UINT64_C(0x100000000) : 0xc0000000);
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

    for (unsigned scenario = 0; scenario < 14; ++scenario) {
        if (!checkPchXhci(scenario)) {
            return 50 + scenario;
        }
    }

    return 0;
}
