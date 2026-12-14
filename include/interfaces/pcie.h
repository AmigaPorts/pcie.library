/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/interfaces.h>
#include <exec/types.h>
#include <exec/interrupts.h>
#include <utility/tagitem.h>
#include <utility/hooks.h>
#include <libraries/openpci.h>
#include <libraries/bcmpcie_errors.h>

// Native main interface, version 1. Keep the slot order of sfd/pcie.sfd.
struct PCIEIFace {
    struct InterfaceData Data;

    ULONG APICALL (*Obtain)(struct PCIEIFace* Self);
    ULONG APICALL (*Release)(struct PCIEIFace* Self);
    APTR APICALL (*Expunge)(struct PCIEIFace* Self);
    struct Interface* APICALL (*Clone)(struct PCIEIFace* Self);

    UWORD APICALL (*pci_bus)(struct PCIEIFace* Self);
    UBYTE APICALL (*pci_inb)(struct PCIEIFace* Self, APTR address);
    void APICALL (*pci_outb)(struct PCIEIFace* Self, UBYTE value, APTR address);
    UWORD APICALL (*pci_inw)(struct PCIEIFace* Self, APTR address);
    void APICALL (*pci_outw)(struct PCIEIFace* Self, UWORD value, APTR address);
    ULONG APICALL (*pci_inl)(struct PCIEIFace* Self, APTR address);
    void APICALL (*pci_outl)(struct PCIEIFace* Self, ULONG value, APTR address);
    void APICALL (*pci_to_hostcpy)(struct PCIEIFace* Self, APTR pcisrc, APTR dest, ULONG size);
    void APICALL (*host_to_pcicpy)(struct PCIEIFace* Self, APTR src, APTR pcidest, ULONG size);
    void APICALL (*pci_to_pcicpy)(struct PCIEIFace* Self, APTR pcisrc, APTR pcidest, ULONG size);
    struct pci_dev* APICALL (*pci_find_device)(struct PCIEIFace* Self, UWORD vendor, UWORD device,
        struct pci_dev* prev);
    struct pci_dev* APICALL (*pci_find_class)(struct PCIEIFace* Self, ULONG devclass, struct pci_dev* prev);
    struct pci_dev* APICALL (*pci_find_slot)(struct PCIEIFace* Self, UBYTE bus, ULONG devfn);
    UBYTE APICALL (*pci_read_config_byte)(struct PCIEIFace* Self, UBYTE reg, struct pci_dev* dev);
    UWORD APICALL (*pci_read_config_word)(struct PCIEIFace* Self, UBYTE reg, struct pci_dev* dev);
    ULONG APICALL (*pci_read_config_long)(struct PCIEIFace* Self, UBYTE reg, struct pci_dev* dev);
    void APICALL (*pci_write_config_byte)(struct PCIEIFace* Self, UBYTE reg, UBYTE value, struct pci_dev* dev);
    void APICALL (*pci_write_config_word)(struct PCIEIFace* Self, UBYTE reg, UWORD value, struct pci_dev* dev);
    void APICALL (*pci_write_config_long)(struct PCIEIFace* Self, UBYTE reg, ULONG value, struct pci_dev* dev);
    BOOL APICALL (*pci_set_master)(struct PCIEIFace* Self, struct pci_dev* dev);
    BOOL APICALL (*pci_add_intserver)(struct PCIEIFace* Self, struct Interrupt* interrupt, struct pci_dev* dev);
    void APICALL (*pci_rem_intserver)(struct PCIEIFace* Self, struct Interrupt* interrupt, struct pci_dev* dev);
    APTR APICALL (*pci_allocdma_mem)(struct PCIEIFace* Self, ULONG size, ULONG flags);
    void APICALL (*pci_freedma_mem)(struct PCIEIFace* Self, APTR buffer, ULONG size);
    APTR APICALL (*pci_logic_to_physic_addr)(struct PCIEIFace* Self, APTR address, struct pci_dev* dev);
    APTR APICALL (*pci_physic_to_logic_addr)(struct PCIEIFace* Self, APTR address, struct pci_dev* dev);
    BOOL APICALL (*pci_obtain_card)(struct PCIEIFace* Self, struct pci_dev* dev);
    void APICALL (*pci_release_card)(struct PCIEIFace* Self, struct pci_dev* dev);
    ULONG APICALL (*pcie_private)(struct PCIEIFace* Self);
    struct pci_dev* APICALL (*FindBoardA)(struct PCIEIFace* Self, struct pci_dev* prev, struct TagItem* tags);
    ULONG APICALL (*GetBoardAttrsA)(struct PCIEIFace* Self, struct pci_dev* dev, struct TagItem* tags);
    BOOL APICALL (*SetBoardAttrsA)(struct PCIEIFace* Self, struct pci_dev* dev, struct TagItem* tags);
    APTR APICALL (*AllocateDMAMemoryForBoard)(struct PCIEIFace* Self, struct pci_dev* dev, ULONG size, ULONG flags);
    void APICALL (*ReleaseDMAMemoryForBoard)(struct PCIEIFace* Self, struct pci_dev* dev, APTR memory, ULONG size);
    BOOL APICALL (*AddMemoryHandlerForBoard)(struct PCIEIFace* Self, struct pci_dev* dev, struct Hook* hook,
        BYTE priority);
    BOOL APICALL (*RemMemoryHandlerForBoard)(struct PCIEIFace* Self, struct pci_dev* dev, struct Hook* hook);
    APTR APICALL (*ObtainPCIRegion)(struct PCIEIFace* Self, struct pci_dev* dev, ULONG region, ULONG size);
    void APICALL (*ReleasePCIRegion)(struct PCIEIFace* Self, struct pci_dev* dev, APTR address);
    ULONG APICALL (*FindCapability)(struct PCIEIFace* Self, struct pci_dev* dev, UBYTE capability);
    ULONG APICALL (*FindExtCapability)(struct PCIEIFace* Self, struct pci_dev* dev, UWORD capability);
    LONG APICALL (*EnableMSI)(struct PCIEIFace* Self, struct pci_dev* dev);
    void APICALL (*DisableMSI)(struct PCIEIFace* Self, struct pci_dev* dev);
    LONG APICALL (*FLR)(struct PCIEIFace* Self, struct pci_dev* dev);
    UBYTE APICALL (*ReadExtConfigByte)(struct PCIEIFace* Self, ULONG reg, struct pci_dev* dev);
    UWORD APICALL (*ReadExtConfigWord)(struct PCIEIFace* Self, ULONG reg, struct pci_dev* dev);
    ULONG APICALL (*ReadExtConfigLong)(struct PCIEIFace* Self, ULONG reg, struct pci_dev* dev);
    void APICALL (*WriteExtConfigByte)(struct PCIEIFace* Self, ULONG reg, UBYTE value, struct pci_dev* dev);
    void APICALL (*WriteExtConfigWord)(struct PCIEIFace* Self, ULONG reg, UWORD value, struct pci_dev* dev);
    void APICALL (*WriteExtConfigLong)(struct PCIEIFace* Self, ULONG reg, ULONG value, struct pci_dev* dev);
    void APICALL (*MaskMSI)(struct PCIEIFace* Self, struct pci_dev* dev);
    void APICALL (*UnmaskMSI)(struct PCIEIFace* Self, struct pci_dev* dev);
    BOOL APICALL (*CheckSetINTxMask)(struct PCIEIFace* Self, struct pci_dev* dev, BOOL mask);
    LONG APICALL (*AllocIntVectors)(struct PCIEIFace* Self, struct pci_dev* dev, ULONG minimum, ULONG maximum,
        ULONG flags);
    void APICALL (*FreeIntVectors)(struct PCIEIFace* Self, struct pci_dev* dev);
    LONG APICALL (*AddIntVectorServer)(struct PCIEIFace* Self, struct pci_dev* dev, ULONG vector,
        struct Interrupt* interrupt);
    void APICALL (*RemIntVectorServer)(struct PCIEIFace* Self, struct pci_dev* dev, ULONG vector,
        struct Interrupt* interrupt);
    BOOL APICALL (*MaskIntVector)(struct PCIEIFace* Self, struct pci_dev* dev, ULONG vector);
    BOOL APICALL (*UnmaskIntVector)(struct PCIEIFace* Self, struct pci_dev* dev, ULONG vector);
    ULONG APICALL (*GetIntVectorType)(struct PCIEIFace* Self, struct pci_dev* dev);
};
