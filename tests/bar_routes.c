/* SPDX-License-Identifier: MPL-2.0 */
// Link with firmware_bars.c and routing.c using function sections and
// --gc-sections. The placement check only needs the saved bridge registers.
#include "catalog.h"

#define CHECK(condition)       \
    do {                       \
        if (!(condition)) {    \
            return __LINE__;   \
        }                      \
    } while (0)

int main(void)
{
    static struct PciConfig config = {.last_bus = 2};
    static struct PciDevice device = {
        .config = &config,
        .info.function.device = 0x0100,
        .resources.count = 6
    };
    static struct PciDevice sibling = {
        .next = &device,
        .config = &config,
        .info.function = {.device = 0x20, .header_type = 1},
        .info.command = 1,
        .info.forwarding.registers = {0x020200, 0x00f0}
    };
    static struct PciDevice parent = {
        .next = &sibling,
        .config = &config,
        .info.function = {.device = 0x18, .header_type = 1},
        .info.command = 1,
        .info.forwarding.registers = {0x010100, 0xc0c0}
    };
    const struct PciCatalog catalog = {&parent, &device, 3};

    // The parent forwards 0xc000 through 0xcfff. The sibling's ordinary
    // window is closed, but VGA aliases still claim 0xc3b0 through 0xc3bb.
    sibling.info.forwarding.io_control = 8;
    device.resources.bars[4] = (struct PciBar){.config = 0xc3a1, .address = 0xc3a0};
    CHECK(checkCatalogAssignments(&catalog, &device, &device.resources));

    struct PciResources bounds = device.resources;
    bounds.bars[4].size = 32;
    CHECK(!checkCatalogAssignments(&catalog, &device, &bounds));
    CHECK(!device.resources.bars[4].size);

    // The same BAR fits with 16-bit VGA decoding or VGA forwarding off.
    sibling.info.forwarding.io_control = 24;
    CHECK(checkCatalogAssignments(&catalog, &device, &bounds));
    sibling.info.forwarding.io_control = 0;
    CHECK(checkCatalogAssignments(&catalog, &device, &bounds));

    sibling.info.forwarding.io_control = 8;
    bounds.bars[4] = (struct PciBar){.config = 0xc381, .address = 0xc380, .size = 32};
    CHECK(checkCatalogAssignments(&catalog, &device, &bounds));

    // Even an uncontested range needs forwarding through its own bridge.
    parent.info.command = 0;
    CHECK(!checkCatalogAssignments(&catalog, &device, &bounds));

    return 0;
}
