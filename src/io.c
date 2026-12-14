/* SPDX-License-Identifier: MPL-2.0 */
#include "io.h"

#ifdef __amigaos4__
#include <interfaces/exec.h>
#else
#define __NOLIBBASE__
#include <proto/exec.h>
#endif

static UWORD littleWord(UWORD value)
{
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return __builtin_bswap16(value);
#else
    return value;
#endif
}

static ULONG littleLong(ULONG value)
{
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return __builtin_bswap32(value);
#else
    return value;
#endif
}

UBYTE readPciByte(CONST_APTR address)
{
    UBYTE value = address ? *(const volatile UBYTE*)address : 0xff;

    orderPciAccess();
    return value;
}

UWORD readPciWord(CONST_APTR address)
{
    UWORD value = address ? littleWord(*(const volatile UWORD*)address) : 0xffff;

    orderPciAccess();
    return value;
}

ULONG readPciLong(CONST_APTR address)
{
    ULONG value = address ? littleLong(*(const volatile ULONG*)address) : 0xffffffffUL;

    orderPciAccess();
    return value;
}

void writePciByte(APTR address, UBYTE value)
{
    if (address) {
        orderPciAccess();
        *(volatile UBYTE*)address = value;
        orderPciAccess();
    }
}

void writePciWord(APTR address, UWORD value)
{
    if (address) {
        orderPciAccess();
        *(volatile UWORD*)address = littleWord(value);
        orderPciAccess();
    }
}

void writePciLong(APTR address, ULONG value)
{
    if (address) {
        orderPciAccess();
        *(volatile ULONG*)address = littleLong(value);
        orderPciAccess();
    }
}

void copyPciMemory(struct ExecBase* SysBase, CONST_APTR source, APTR destination, ULONG size)
{
#ifdef __amigaos4__
    struct ExecIFace* exec = (struct ExecIFace*)SysBase->MainInterface;
    exec->CopyMem(source, destination, size);
#else
    CopyMem(source, destination, size);
#endif
}
