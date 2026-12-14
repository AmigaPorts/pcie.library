/* SPDX-License-Identifier: MPL-2.0 */
#include "reset.h"
#include <devices/timer.h>
#include <exec/exec.h>
#include <interfaces/exec.h>
#include <libraries/bcmpcie_errors.h>
#include <stdlib.h>

#ifndef __amigaos4__
#error Build with the AmigaOS 4 SDK
#endif

#define CHECK(test) do { if (!(test)) { return __LINE__; } } while (0)

static struct Task tasks[2];
static unsigned current;
static struct MsgPort port;
static struct TimeRequest timer;
static BOOL port_live, request_live, opened;
static ULONG writes, waits, command, status, capabilities;
static enum { SUCCESS, NO_PORT, NO_REQUEST, OPEN_ERROR, WRITE_ERROR, WAIT_ERROR } failure;

static struct Task* findTask(struct ExecIFace* self, CONST_STRPTR name)
{
    (void)self;
    if (name) {
        abort();
    }

    return &tasks[current];
}

static APTR allocate(struct ExecIFace* self, ULONG type, const struct TagItem* tags)
{
    (void)self;
    if (type == ASOT_PORT && !port_live && !tags) {
        port_live = failure != NO_PORT;
        return port_live ? &port : NULL;
    }

    if (type != ASOT_IOREQUEST || !port_live || request_live || !tags ||
        tags[0].ti_Tag != ASOIOR_Size || tags[0].ti_Data != sizeof(timer) ||
        tags[1].ti_Tag != ASOIOR_ReplyPort || tags[1].ti_Data != (ULONG)&port || tags[2].ti_Tag != TAG_DONE) {
        abort();
    }

    request_live = failure != NO_REQUEST;
    return request_live ? &timer : NULL;
}

static void release(struct ExecIFace* self, ULONG type, APTR object)
{
    (void)self;
    if (opened || !port_live) {
        abort();
    }

    if (type == ASOT_IOREQUEST && object == &timer && request_live) {
        request_live = FALSE;
    } else if (type == ASOT_PORT && object == &port && !request_live) {
        port_live = FALSE;
    } else {
        abort();
    }
}

static LONG openTimer(struct ExecIFace* self, CONST_STRPTR name, ULONG unit, struct IORequest* request, ULONG flags)
{
    (void)self;
    if (opened || !request_live || request != &timer.Request || __builtin_strcmp(name, TIMERNAME) ||
        unit != UNIT_MICROHZ || flags) {
        abort();
    }

    opened = failure != OPEN_ERROR;
    return opened ? 0 : -1;
}

static BYTE waitTimer(struct ExecIFace* self, struct IORequest* request)
{
    (void)self;
    if (!opened || request != &timer.Request || request->io_Command != TR_ADDREQUEST ||
        timer.Time.Seconds || timer.Time.Microseconds != 100000 || writes != 1 || waits) {
        abort();
    }

    ++waits;
    return failure == WAIT_ERROR ? -1 : 0;
}

static APTR closeTimer(struct ExecIFace* self, struct IORequest* request)
{
    (void)self;
    if (!opened || request != &timer.Request || waits != 1) {
        abort();
    }

    opened = FALSE;
    return NULL;
}

// Replace only the PCI configuration transport at link time.
BOOL __wrap_readConfig(const struct PciConfig* config, ULONG device, ULONG offset, unsigned width, ULONG* value)
{
    (void)config;
    if (device != 0x122) {
        abort();
    }

    if (offset == 4 && (width == 2 || width == 4)) {
        *value = command | (width == 4 ? status << 16 : 0);
    } else if (offset == 0 && width == 4) {
        *value = 0x10501af4;
    } else if (offset == 6 && width == 2) {
        *value = status;
    } else if (offset == 14 && width == 1) {
        *value = 0;
    } else if (offset == 0x34 && width == 1) {
        *value = 0x40;
    } else if (offset == 0x40 && width == 2) {
        *value = 0x10;
    } else if (offset == 0x44 && width == 4) {
        *value = capabilities;
    } else if (offset == 0x48 && width == 2) {
        *value = 0x1030;
    } else {
        abort();
    }

    return TRUE;
}

BOOL __wrap_writeConfig(const struct PciConfig* config, ULONG device, ULONG offset, unsigned width, ULONG value)
{
    (void)config;
    if (device != 0x122 || width != 2) {
        abort();
    }

    if (offset == 4) {
        command = value;
    } else if (offset != 0x48 || !opened || value != 0x9030) {
        abort();
    }

    ++writes;
    return failure != WRITE_ERROR;
}

int main(void)
{
    static struct ExecIFace exec = {
        .FindTask = findTask, .AllocSysObject = allocate, .FreeSysObject = release,
        .OpenDevice = openTimer, .DoIO = waitTimer, .CloseDevice = closeTimer
    };
    static struct ExecBase sys = {.MainInterface = (struct Interface*)&exec};
    static struct PciConfig config;
    static struct PciDevice device = {.config = &config, .info.function.device = 0x122};
    struct PciCatalog catalog = {.first = &device, .last = &device, .count = 1};
    struct pci_dev* board = &device.board;
    struct pci_dev foreign = {0};

    CHECK(!obtainCatalogCard(&sys, &catalog, &foreign));
    CHECK(obtainCatalogCard(&sys, &catalog, board));
    CHECK(!obtainCatalogCard(&sys, &catalog, board));
    current = 1;
    releaseCatalogCard(&sys, &catalog, board);
    CHECK(board->owner == (struct Node*)&tasks[0]);
    current = 0;
    releaseCatalogCard(&sys, &catalog, board);
    CHECK(!board->owner);

    command = 0x102;
    status = 0x10;
    CHECK(!setCatalogMaster(&catalog, &foreign) && !writes);
    CHECK(setCatalogMaster(&catalog, board) && command == 0x106 && board->master == command);
    CHECK(!checkCatalogIntxMask(&catalog, board, TRUE) && writes == 1);
    status |= 8;
    CHECK(checkCatalogIntxMask(&catalog, board, 2) && command == 0x506 && writes == 2);
    CHECK(!checkCatalogIntxMask(&catalog, board, FALSE) && writes == 2);
    status &= ~8UL;
    CHECK(checkCatalogIntxMask(&catalog, board, FALSE) && command == 0x106 && writes == 3);

    writes = 0;
    CHECK(resetDeviceFunction(&sys, &catalog, &foreign) == PCIE_ERR_INVAL);
    CHECK(resetDeviceFunction(&sys, &catalog, board) == PCIE_ERR_NOTSUPP && !writes);
    capabilities = 1UL << 28;
    const LONG expected[] = {PCIE_OK, PCIE_ERR_NOMEM, PCIE_ERR_NOMEM, PCIE_ERR_IO, PCIE_ERR_IO, PCIE_ERR_IO};
    for (failure = SUCCESS; failure <= WAIT_ERROR; ++failure) {
        writes = waits = 0;
        CHECK(resetDeviceFunction(&sys, &catalog, board) == expected[failure]);
        CHECK(!port_live && !request_live && !opened);
        CHECK(writes == (failure == SUCCESS || failure == WRITE_ERROR || failure == WAIT_ERROR));
        CHECK(waits == writes);
    }

    return 0;
}
