/* SPDX-License-Identifier: MPL-2.0 */
// Independent PCIe FLR implementation; no platform-private timing service.
#include "reset.h"
#include "capability.h"

#include <devices/timer.h>
#include <libraries/bcmpcie_errors.h>
#ifdef __amigaos4__
#include <exec/execbase.h>
#include <exec/exectags.h>
#include <interfaces/exec.h>
#else
#define __NOLIBBASE__
#include <proto/exec.h>
#endif

#ifdef __amigaos4__
static LONG resetWithTimer(struct ExecBase* sys, struct PciDevice* device, ULONG offset, ULONG control)
{
    struct ExecIFace* exec = (struct ExecIFace*)sys->MainInterface;
    struct MsgPort* port = exec->AllocSysObject(ASOT_PORT, NULL);

    if (!port) {
        return PCIE_ERR_NOMEM;
    }

    const struct TagItem tags[] = {
        { ASOIOR_Size, sizeof(struct TimeRequest) },
        { ASOIOR_ReplyPort, (ULONG)port },
        { TAG_DONE, 0 }
    };
    struct TimeRequest* request = exec->AllocSysObject(ASOT_IOREQUEST, tags);
    LONG result = PCIE_ERR_NOMEM;

    if (request) {
        result = PCIE_ERR_IO;
        if (exec->OpenDevice(TIMERNAME, UNIT_MICROHZ, &request->Request, 0) == 0) {
            ULONG slot = device->info.function.device;
            BOOL written = writeConfig(device->config, slot, offset + 8, 2, control | 0x8000);

            // Even a failed write may have reached the device. Wait before
            // letting the caller touch its configuration space again.
            request->Request.io_Command = TR_ADDREQUEST;
            request->Time.Seconds = 0;
            request->Time.Microseconds = 100000;
            if (exec->DoIO(&request->Request) == 0 && written) {
                result = PCIE_OK;
            }

            exec->CloseDevice(&request->Request);
        }

        exec->FreeSysObject(ASOT_IOREQUEST, request);
    }

    exec->FreeSysObject(ASOT_PORT, port);
    return result;
}
#endif

LONG resetDeviceFunction(struct ExecBase* SysBase, struct PciCatalog* catalog, struct pci_dev* board)
{
    struct PciDevice* device = catalogDevice(catalog, board);

    if (!SysBase || !device) {
        return PCIE_ERR_INVAL;
    }

    ULONG offset, capabilities, control;
    ULONG slot = device->info.function.device;

    if (!readCapability(device->config, slot, 0x10, &offset)) {
        return PCIE_ERR_IO;
    }

    if (!offset) {
        return PCIE_ERR_NOTSUPP;
    }

    // Device Capabilities and Device Control must fit in the conventional
    // capability area. Do not follow a truncated capability into extended space.
    if (offset > 0xf4 || !readConfig(device->config, slot, offset + 4, 4, &capabilities)) {
        return PCIE_ERR_IO;
    }

    if (!(capabilities & (1UL << 28))) {
        return PCIE_ERR_NOTSUPP;
    }

    if (!readConfig(device->config, slot, offset + 8, 2, &control)) {
        return PCIE_ERR_IO;
    }

#ifdef __amigaos4__
    return resetWithTimer(SysBase, device, offset, control);
#else
    struct MsgPort* port = CreateMsgPort();

    if (!port) {
        return PCIE_ERR_NOMEM;
    }

    struct timerequest* request = (void*)CreateIORequest(port, sizeof(*request));

    if (!request) {
        DeleteMsgPort(port);

        return PCIE_ERR_NOMEM;
    }

    LONG result = PCIE_ERR_IO;

    if (OpenDevice(TIMERNAME, UNIT_MICROHZ, &request->tr_node, 0) == 0) {
        // Word access preserves the adjacent write-one-to-clear Device Status.
        BOOL written = writeConfig(device->config, slot, offset + 8, 2, control | 0x8000);

        request->tr_node.io_Command = TR_ADDREQUEST;
        request->tr_time.tv_secs = 0;
        request->tr_time.tv_micro = 100000;

        if (DoIO(&request->tr_node) == 0 && written) {
            result = PCIE_OK;
        }

        CloseDevice(&request->tr_node);
    }

    DeleteIORequest(&request->tr_node);
    DeleteMsgPort(port);

    return result;
#endif
}
