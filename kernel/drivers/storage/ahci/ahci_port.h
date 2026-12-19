/* kernel/drivers/storage/ahci/ahci_port.h — AHCI driver internal: HBA registers, port state and the functions its files share (see docs/drivers/storage.md). */
#pragma once
#include "block/block.h"
#include "drivers/storage/ata/ata.h"
#include "hal/bus/pci.h"
#include "hal/cpu/poll.h"
#include "lib/locks/sleep_lock.h"
#include "mm/physical/dma.h"
#include "sched/sched.h"

#define AHCI_PCI_CLASS_STORAGE        0x01
#define AHCI_PCI_SUBCLASS_SATA        0x06
#define AHCI_PCI_INTERFACE_AHCI       0x01
#define AHCI_ABAR_INDEX               5

#define AHCI_HBA_CAPABILITIES         0x00
#define AHCI_HBA_GLOBAL_CONTROL       0x04
#define AHCI_HBA_INTERRUPT_STATUS     0x08
#define AHCI_HBA_PORTS_IMPLEMENTED    0x0C
#define AHCI_HBA_CAPABILITIES_2       0x24
#define AHCI_HBA_HANDOFF_CONTROL      0x28

#define AHCI_GLOBAL_CONTROL_RESET     (1u << 0)
#define AHCI_GLOBAL_CONTROL_INTERRUPT_ENABLE (1u << 1)
#define AHCI_GLOBAL_CONTROL_ENABLE    (1u << 31)
#define AHCI_CAPABILITIES_64_BIT      (1u << 31)    /* CAP.S64A: 64-bit DMA addresses */
#define AHCI_CAPABILITIES_NCQ         (1u << 30)    /* CAP.SNCQ */
#define AHCI_CAPABILITIES_SLOTS_SHIFT 8             /* CAP.NCS: command slots minus 1 */
#define AHCI_CAPABILITIES_SLOTS_MASK  0x1Fu
#define AHCI_CAPABILITIES_2_HANDOFF   (1u << 0)
#define AHCI_HANDOFF_BIOS_OWNED       (1u << 0)
#define AHCI_HANDOFF_OS_OWNED         (1u << 1)

#define AHCI_PORT_REGISTERS_BASE      0x100
#define AHCI_PORT_REGISTERS_SIZE      0x80
#define AHCI_PORT_COMMAND_LIST_LOW    0x00
#define AHCI_PORT_COMMAND_LIST_HIGH   0x04
#define AHCI_PORT_FIS_LOW             0x08
#define AHCI_PORT_FIS_HIGH            0x0C
#define AHCI_PORT_INTERRUPT_STATUS    0x10
#define AHCI_PORT_INTERRUPT_ENABLE    0x14
#define AHCI_PORT_COMMAND             0x18
#define AHCI_PORT_TASK_FILE           0x20
#define AHCI_PORT_SIGNATURE           0x24
#define AHCI_PORT_SATA_STATUS         0x28
#define AHCI_PORT_SATA_CONTROL        0x2C
#define AHCI_PORT_SATA_ERROR          0x30
#define AHCI_PORT_SATA_ACTIVE         0x34
#define AHCI_PORT_COMMAND_ISSUE       0x38

#define AHCI_PORT_COMMAND_START             (1u << 0)
#define AHCI_PORT_COMMAND_SPIN_UP           (1u << 1)
#define AHCI_PORT_COMMAND_POWER_ON          (1u << 2)
#define AHCI_PORT_COMMAND_FIS_RECEIVE       (1u << 4)
#define AHCI_PORT_COMMAND_FIS_RUNNING       (1u << 14)
#define AHCI_PORT_COMMAND_LIST_RUNNING      (1u << 15)
#define AHCI_INTERRUPT_PORT_CONNECT         (1u << 6)     /* PxIS.PCS: COMINIT, a device appeared */
#define AHCI_INTERRUPT_PHY_READY            (1u << 22)    /* PxIS.PRCS: PhyRdy changed, a device left */
#define AHCI_INTERRUPTS_HOTPLUG             (AHCI_INTERRUPT_PORT_CONNECT | AHCI_INTERRUPT_PHY_READY)
#define AHCI_INTERRUPT_TASK_FILE_ERROR      (1u << 30)    /* PxIS.TFES: the device reported an error */
#define AHCI_INTERRUPTS_ERROR               0x7D000000u   /* TFES, HBFS, HBDS, IFS, INFS and OFS */
#define AHCI_INTERRUPTS_ENABLED             0x7D40005Fu   /* FIS receipts (D2H, PIO setup, DMA setup, SDB, unknown), hot-plug and errors */
#define AHCI_SATA_ERROR_PHY_READY_CHANGED   (1u << 16)    /* PxSERR.DIAG.N: clears PRCS */
#define AHCI_SATA_ERROR_EXCHANGED           (1u << 26)    /* PxSERR.DIAG.X: clears PCS */
#define AHCI_TASK_FILE_BUSY                 0x80
#define AHCI_TASK_FILE_DATA_REQUEST         0x08
#define AHCI_TASK_FILE_ERROR                0x01
#define AHCI_TASK_FILE_ERROR_SHIFT          8
#define AHCI_SATA_STATUS_DETECTION_MASK     0x0F
#define AHCI_SATA_DEVICE_PRESENT            0x03
#define AHCI_SATA_CONTROL_DETECTION_MASK    0x0F
#define AHCI_SATA_CONTROL_COMRESET          0x01
#define AHCI_SIGNATURE_ATA                  0x00000101u
#define AHCI_ALL_BITS                       0xFFFFFFFFu

#define AHCI_PORT_MAXIMUM             32
#define AHCI_SLOT_MAXIMUM             32
#define AHCI_FIS_OFFSET               1024
#define AHCI_D2H_FIS_OFFSET           (AHCI_FIS_OFFSET + 0x40)
#define AHCI_COMMAND_TABLE_OFFSET     2048
#define AHCI_COMMAND_TABLE_STRIDE     256           /* 128-byte header area plus one PRDT entry, 128-byte aligned */
#define AHCI_BUFFER_OFFSET            12288         /* one page for IDENTIFY, log pages, SMART data and TRIM ranges */
#define AHCI_PORT_MEMORY_PAGES        4
#define AHCI_TRIM_RANGES              (ATA_SECTOR_SIZE / sizeof(uint64_t))
#define AHCI_TRIM_RANGE_SECTORS       65535ULL      /* the 16-bit length field of one range */
#define AHCI_FIS_TYPE_HOST_TO_DEVICE  0x27
#define AHCI_FIS_COMMAND_BIT          0x80
#define AHCI_FIS_DEVICE_LBA           0x40
#define AHCI_FIS_LENGTH_DWORDS        5
#define AHCI_HEADER_WRITE             (1u << 6)
#define AHCI_HEADER_PRDT_COUNT_SHIFT  16
#define AHCI_NCQ_TAG_SHIFT            3             /* READ/WRITE FPDMA QUEUED: the tag sits in count bits 7:3 */
#define AHCI_LOG_NO_QUEUED_ERROR      0x80          /* NCQ command error log byte 0 bit 7 (NQ) */
#define AHCI_LOG_TAG_MASK             0x1F
#define AHCI_LOG_ERROR_BYTE           3
#define AHCI_INTERNAL_SLOT            0
#define AHCI_NO_TAG                   0xFFFFFFFFu
#define AHCI_ATTEMPTS                 3             /* Linux ATA_EH_DEV_TRIES */
#define AHCI_FORCE_TEXT_LENGTH        64

#define AHCI_CONTROLLER_MAXIMUM       2
#define AHCI_RESET_TIMEOUT_MILLISECONDS    1000
#define AHCI_HANDOFF_TIMEOUT_MILLISECONDS  2000
#define AHCI_LINK_TIMEOUT_MILLISECONDS     20
#define AHCI_PORT_TIMEOUT_MILLISECONDS     500
#define AHCI_COMRESET_HOLD_MILLISECONDS    1
#define AHCI_DEVICE_READY_TIMEOUT_MILLISECONDS 2000

#define AHCI_EVENT_ERROR              (1u << 0)     /* an error interrupt: run error handling */
#define AHCI_EVENT_HOTPLUG            (1u << 1)     /* PCS or PRCS: look at the link */
#define AHCI_EVENT_DELETE             (1u << 2)     /* /sys/block/sdX/device/delete */
#define AHCI_EVENT_SCAN               (1u << 3)     /* /sys/class/scsi_host/hostN/scan */

typedef struct {
    uint32_t flags_and_prdt_length;
    uint32_t transferred_bytes;
    uint32_t command_table_low;
    uint32_t command_table_high;
    uint32_t reserved[4];
} ahci_command_header_t;

typedef struct {
    uint32_t data_low;
    uint32_t data_high;
    uint32_t reserved;
    uint32_t byte_count_minus_one;
} ahci_prdt_entry_t;

typedef struct {
    uint8_t           command_fis[64];
    uint8_t           atapi_command[16];
    uint8_t           reserved[48];
    ahci_prdt_entry_t prdt[1];
} ahci_command_table_t;

/* One ATA command for a slot, and the device's answer for internal commands. */
typedef struct {
    uint8_t  command;
    uint8_t  device;
    uint16_t features;
    uint16_t count;
    uint8_t  is_write;
    uint64_t lba;
    uint64_t buffer_physical_address;
    uint32_t byte_count;
    uint8_t  status;           /* result: ATA status */
    uint8_t  error;            /* result: ATA error */
    uint64_t result_lba;       /* result: LBA registers of the device-to-host register FIS */
} ahci_command_t;

typedef enum { AHCI_OWNER_NONE, AHCI_OWNER_REQUEST, AHCI_OWNER_INTERNAL } ahci_owner_t;
typedef enum { AHCI_RESULT_SUCCESS, AHCI_RESULT_DEVICE_ERROR, AHCI_RESULT_TIMED_OUT, AHCI_RESULT_STUCK } ahci_result_t;

typedef struct ahci_controller ahci_controller_t;
typedef struct ahci_port ahci_port_t;

/* The SCSI device "<host>:0:0:0" between the host and the disk, as libata has it: /sys/block/sdX/device. */
typedef struct {
    device_t     device;
    ahci_port_t *port;
} ahci_scsi_device_t;

struct ahci_port {
    ahci_controller_t  *controller;
    volatile uint8_t   *registers;              /* this port's register block inside the ABAR */
    uint32_t            number;                 /* port on the HBA */
    uint32_t            host_number;            /* SCSI host; the libata port number is one more */
    dma_buffer_t        memory;                 /* command list, received FIS, 32 command tables and one data page; kept after unplug */
    spinlock_t          lock;                   /* slots, FIFO and owner, against the interrupt handler */
    block_request_t    *requests[AHCI_SLOT_MAXIMUM];   /* by block tag (= slot): issued or waiting in the FIFO */
    uint32_t            active;                 /* slots the port owns */
    uint32_t            queued_slots;           /* active NCQ slots */
    uint32_t            unannounced;            /* active slots io-timeout-fail never issued */
    uint8_t             pending[AHCI_SLOT_MAXIMUM];    /* FIFO of tags waiting for the port */
    uint32_t            pending_head;
    uint32_t            pending_count;
    uint32_t            issue_sequence[AHCI_SLOT_MAXIMUM];
    uint32_t            next_sequence;
    ahci_owner_t        exclusive_owner;        /* a non-queued command owns the idle port */
    uint32_t            internal_waiting;       /* internal commands waiting: the FIFO stops so the port drains */
    volatile uint32_t   internal_active;        /* the interrupt only wakes the internal waiter */
    volatile uint32_t   recovering;             /* error handling owns the port */
    volatile uint32_t   offline;                /* no disk, removal or failed recovery: requests fail at once */
    uint8_t             engine_stuck;           /* the command list would not stop: the HBA may still write */
    volatile uint32_t   interrupt_causes;       /* PxIS bits collected since the last internal command */
    volatile uint32_t   events;                 /* AHCI_EVENT_* for the service thread */
    uint32_t            sector_size;
    uint32_t            ncq_depth;              /* 0 without NCQ */
    uint32_t            queue_limit;            /* /sys/block/sdX/device/queue_depth: 1 = no NCQ */
    uint32_t            ncq_logged;             /* the largest power of two of NCQ commands logged */
    uint8_t             out_of_order_seen;      /* 1 = seen, 2 = logged */
    wait_queue_t        internal_wait_queue;
    wait_queue_t        claim_wait_queue;       /* internal commands wait for an idle port */
    sleep_lock_t        error_lock;             /* error handling, internal commands, attach and detach */
    block_device_t     *disk;
    ahci_scsi_device_t *scsi_device;
    char                serial[ATA_SERIAL_LENGTH + 1];
    device_t            host_device;            /* /sys/class/scsi_host/hostN */
};

struct ahci_controller {
    volatile uint8_t    *abar;
    device_t            *model_device;
    uint64_t             dma_limit;            /* DMA_LIMIT_64_BIT with CAP.S64A, else DMA_LIMIT_32_BIT */
    pci_interrupt_mode_t interrupt_mode;
    uint32_t             slot_count;
    uint8_t              ncq_supported;
    volatile uint32_t    event_ports;          /* ports with events for the service thread */
    ahci_port_t         *ports[AHCI_PORT_MAXIMUM];
};

static inline uint32_t ahci_read(volatile uint8_t *base, uint32_t offset) { return *(volatile uint32_t *)(base + offset); }
static inline void ahci_write(volatile uint8_t *base, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(base + offset) = value; }
static inline int ahci_polled(const ahci_port_t *port) { return port->controller->interrupt_mode == PCI_INTERRUPT_NONE; }
static inline int ahci_port_idle(volatile uint8_t *port) {
    return !(ahci_read(port, AHCI_PORT_TASK_FILE) & (AHCI_TASK_FILE_BUSY | AHCI_TASK_FILE_DATA_REQUEST));
}
/* One page for IDENTIFY, log pages, SMART data and TRIM ranges, used by whoever owns the idle port. */
static inline uint8_t *ahci_buffer(const ahci_port_t *port) { return (uint8_t *)port->memory.virtual_address + AHCI_BUFFER_OFFSET; }
static inline uint64_t ahci_buffer_physical(const ahci_port_t *port) { return port->memory.physical_address + AHCI_BUFFER_OFFSET; }

/* ahci_command.c: slots, completion, the command engine and internal commands. */
void ahci_port_log(const ahci_port_t *port, const char *text);
void ahci_port_log_number(const ahci_port_t *port, uint64_t number, const char *text);
void ahci_command_from_request(ahci_port_t *port, const block_request_t *request, int queued, ahci_command_t *command);
void ahci_port_dispatch(ahci_port_t *port);
void ahci_slot_complete(ahci_port_t *port, uint32_t slot, int status);
void ahci_interrupt(void *context);
volatile uint8_t *ahci_port_registers(const ahci_controller_t *controller, uint32_t number);
void ahci_port_poll(ahci_port_t *port);
int ahci_engine_stop(volatile uint8_t *port);
void ahci_errors_clear(ahci_port_t *port);
int ahci_engine_run(volatile uint8_t *port);
int ahci_port_restart(ahci_port_t *port, int reset);
ahci_result_t ahci_internal_execute(ahci_port_t *port, ahci_command_t *command);
int ahci_port_claim(ahci_port_t *port);
void ahci_port_unclaim(ahci_port_t *port);
int ahci_identify(ahci_port_t *port, ata_identity_t *identity);

/* ahci_error.c: error handling for an error interrupt (timed_out NULL) or a timed-out request. */
void ahci_error_handle(ahci_port_t *port, block_request_t *timed_out);

/* ahci.c: service events and the disk of an attached port. */
void ahci_event_raise(ahci_port_t *port, uint32_t event);
void ahci_disk_register(ahci_port_t *port, const ata_identity_t *identity);

/* ahci_sysfs.c: /sys/class/scsi_host/hostN and /sys/block/sdX/device. */
ahci_scsi_device_t *ahci_scsi_device_add(ahci_port_t *port);
void ahci_host_add(ahci_port_t *port);

/* ahci_hotplug.c: link and engine bring-up, attach, detach and the per-port work of the service thread. */
int ahci_port_stop(volatile uint8_t *port);
int ahci_port_link_up(volatile uint8_t *registers);
int ahci_port_engine_start(ahci_port_t *port);
void ahci_port_hotplug_enable(ahci_port_t *port);
void ahci_port_attach(ahci_port_t *port);
void ahci_port_events_handle(ahci_port_t *port);
