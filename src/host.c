/* SPDX-License-Identifier: MPL-2.0 */
#include "host.h"

#include <stdint.h>
#include "pci_memory.h"
#include "devicetree_address.h"
#include "tree_client.h"
#ifdef __amigaos4__
#include "config_mapping.h"
#endif

BOOL freePciHosts(struct ExecBase* SysBase, struct PciHosts* hosts)
{
    if (!SysBase || !hosts || hosts->shared_dma.allocations) {
        return FALSE;
    }

    // Preflight every host before freeing any borrowing device record.
    for (struct PciHost* host = hosts->first; host; host = host->next) {
        if (host->dma.allocations) {
            return FALSE;
        }
    }

    // Catalog records borrow their host's configuration window.
    if (!freeCatalog(SysBase, &hosts->catalog)) {
        return FALSE;
    }

    if (hosts->shared_dma.ranges) {
        freePciData(SysBase, (APTR)hosts->shared_dma.ranges,
            hosts->shared_dma.count * sizeof(*hosts->shared_dma.ranges));
    }

    struct PciHost* host = hosts->first;

    while (host) {
        struct PciHost* next = host->next;

#ifdef __amigaos4__
        closeConfigMapping(&host->config);
#endif

        // These tables are owned by prepareHostDma; never a borrowed board map.
        if (host->dma.ranges) {
            freePciData(SysBase, (APTR)host->dma.ranges, host->dma.count * sizeof(*host->dma.ranges));
        }

        freePciData(SysBase, host, sizeof(*host));
        host = next;
    }

    *hosts = (struct PciHosts){0};

    return TRUE;
}

static BOOL emptyHosts(const struct PciHosts* hosts)
{
    return hosts && !hosts->first && !hosts->catalog.first && !hosts->catalog.last && !hosts->catalog.count &&
        !hosts->shared_dma.ranges && !hosts->shared_dma.count && !hosts->shared_dma.alignment &&
        !hosts->shared_dma.allocations;
}

BOOL readPciHosts(struct ExecBase* SysBase, APTR DeviceTreeBase, APTR root, struct PciHosts* result)
{
    if (!SysBase || !DeviceTreeBase || !root || !emptyHosts(result)) {
        return FALSE;
    }

    struct PciHosts pending = {0};
    struct PciHost** tail = &pending.first;
    APTR key = NULL;

    while ((key = dtFindCompatible(DeviceTreeBase, root, key, "pci-host-ecam-generic"))) {
        APTR property = DT_FindProperty(key, (CONST_STRPTR)"linux,pci-domain");

        if (property) {
            const UBYTE* bytes = DT_GetPropValue(property);

            if (!bytes || DT_GetPropLen(property) != 4 || bytes[0] || bytes[1]) {
                goto failed;
            }

            if (bytes[2] || bytes[3]) {
                continue;
            }
        }

        struct PciConfig config;

        if (!readConfigWindow(DeviceTreeBase, key, &config)) {
            goto failed;
        }

        uint64_t start = (uintptr_t)config.address;
        uint64_t size = ((ULONG)config.last_bus - config.first_bus + 1) << 20;

        for (struct PciHost* other = pending.first; other; other = other->next) {
            if (config.first_bus <= other->config.last_bus && config.last_bus >= other->config.first_bus) {
                goto failed;
            }

            uint64_t other_start = (uintptr_t)other->config.address;
            uint64_t other_size = ((ULONG)other->config.last_bus - other->config.first_bus + 1) << 20;

            if (start < other_start + other_size && other_start < start + size) {
                goto failed;
            }
        }

        struct PciHost* host = allocatePciData(SysBase, sizeof(*host), TRUE);

        if (!host) {
            goto failed;
        }

        host->key = key;
        host->config = config;
        *tail = host;
        tail = &host->next;
    }

    if (!pending.first) {
        goto failed;
    }

    *result = pending;

    return TRUE;
failed:
    freePciHosts(SysBase, &pending);

    return FALSE;
}

BOOL discoverPciHosts(struct ExecBase* SysBase, APTR tree_base, APTR root, struct PciHosts* result)
{
    struct PciHosts pending = {0};

    if (!emptyHosts(result) || !readPciHosts(SysBase, tree_base, root, &pending)) {
        return FALSE;
    }

    for (struct PciHost* host = pending.first; host; host = host->next) {
#ifdef __amigaos4__
        if (!openConfigMapping(SysBase, &host->config)) {
            goto failed;
        }
#endif

        if (!appendCatalog(SysBase, &host->config, &pending.catalog)) {
            goto failed;
        }
#ifdef __amigaos4__
        trimConfigMapping(&host->config, &pending.catalog);
#endif
    }

    *result = pending;

    return TRUE;
failed:
    freePciHosts(SysBase, &pending);

    return FALSE;
}
