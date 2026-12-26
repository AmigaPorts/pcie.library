/* SPDX-License-Identifier: MPL-2.0 */
#include "catalog.h"
#include "capability.h"

// The programming interface determines which BARs must cover controller
// registers. Revalidate it along with the IDs before using the catalog.
BOOL checkCatalogFunction(const struct PciDevice* device)
{
    const struct PciFunction* function = &device->info.function;
    const struct PciConfig* config = device->config;
    ULONG slot = function->device;
    ULONG identity, class_revision, header, command;

    return readConfig(config, slot, 0, 4, &identity) && (identity & 65535) != 65535 && (identity & 65535) != 1 &&
        identity == ((ULONG)function->device_id << 16 | function->vendor_id) &&
        readConfig(config, slot, 8, 4, &class_revision) && class_revision == classRevision(function) &&
        readConfig(config, slot, 14, 1, &header) && (header & 0x7f) <= 1 && header == function->header_type &&
        readConfig(config, slot, 4, 2, &command) && command != 0xffff && command == device->info.command;
}

BOOL readDeviceInfo(const struct PciConfig* config, const struct PciFunction* function, struct PciDeviceInfo* info)
{
    if (!function || !info) {
        return FALSE;
    }

    struct PciDeviceInfo result = {0};

    result.function = *function;

    ULONG value;

    if (!readConfig(config, function->device, 4, 2, &value)) {
        return FALSE;
    }

    result.command = value;

    if (!readConfig(config, function->device, 0x3c, 2, &value)) {
        return FALSE;
    }

    result.interrupt_line = value;
    result.interrupt_pin = value >> 8;

    unsigned type = function->header_type & 0x7f;
    ULONG subsystem;

    if (type == 0) {
        subsystem = 0x2c;
    } else if (type == 2) {
        subsystem = 0x40;
    } else if (type == 1) {
        if (!readBridgeForwarding(config, function->device, &result.forwarding) ||
            !readCapability(config, function->device, 0x0d, &subsystem)) {
            return FALSE;
        }

        if (subsystem) {
            if (subsystem > 0xf8) {
                return FALSE;
            }

            subsystem += 4;
        }
    } else {
        return FALSE;
    }

    if (subsystem) {
        if (!readConfig(config, function->device, subsystem, 4, &value)) {
            return FALSE;
        }

        result.subsystem_vendor = value;
        result.subsystem_device = value >> 16;
        result.has_subsystem = TRUE;
    }

    *info = result;

    return TRUE;
}
