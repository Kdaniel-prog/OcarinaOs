/* linux/pci_regs.h — PCI configuration space layout (values from the PCI Local Bus specification). */
#pragma once

#define PCI_VENDOR_ID            0x00
#define PCI_DEVICE_ID            0x02
#define PCI_COMMAND              0x04
#define  PCI_COMMAND_IO          0x0001
#define  PCI_COMMAND_MEMORY      0x0002
#define  PCI_COMMAND_MASTER      0x0004
#define  PCI_COMMAND_INVALIDATE  0x0010
#define  PCI_COMMAND_PARITY      0x0040
#define  PCI_COMMAND_SERR        0x0100
#define  PCI_COMMAND_INTX_DISABLE 0x0400
#define PCI_STATUS               0x06
#define  PCI_STATUS_INTERRUPT    0x0008
#define  PCI_STATUS_CAP_LIST     0x0010
#define PCI_REVISION_ID          0x08
#define PCI_CLASS_PROG           0x09
#define PCI_CLASS_DEVICE         0x0a
#define PCI_CACHE_LINE_SIZE      0x0c
#define PCI_LATENCY_TIMER        0x0d
#define PCI_HEADER_TYPE          0x0e
#define  PCI_HEADER_TYPE_MASK    0x7f
#define  PCI_HEADER_TYPE_NORMAL  0
#define PCI_BASE_ADDRESS_0       0x10
#define PCI_BASE_ADDRESS_1       0x14
#define PCI_BASE_ADDRESS_2       0x18
#define PCI_BASE_ADDRESS_3       0x1c
#define PCI_BASE_ADDRESS_4       0x20
#define PCI_BASE_ADDRESS_5       0x24
#define PCI_SUBSYSTEM_VENDOR_ID  0x2c
#define PCI_SUBSYSTEM_ID         0x2e
#define PCI_ROM_ADDRESS          0x30
#define PCI_CAPABILITY_LIST      0x34
#define PCI_INTERRUPT_LINE       0x3c
#define PCI_INTERRUPT_PIN        0x3d

#define PCI_CAP_LIST_ID          0
#define PCI_CAP_LIST_NEXT        1
#define PCI_CAP_ID_PM            0x01
#define PCI_CAP_ID_MSI           0x05
#define PCI_CAP_ID_VNDR          0x09
#define PCI_CAP_ID_EXP           0x10
#define PCI_CAP_ID_MSIX          0x11
#define PCI_FIND_CAP_TTL         48

#define PCI_PM_CTRL              4
#define  PCI_PM_CTRL_STATE_MASK  0x0003
#define  PCI_PM_CTRL_NO_SOFT_RESET 0x0008

#define PCI_EXT_CAP_ID_SRIOV     0x10

#define PCI_STD_NUM_BARS         6
#define PCI_CFG_SPACE_SIZE       256
#define PCI_CFG_SPACE_EXP_SIZE   4096
