/* kernel/block/block.h — block device registry, per-disk request queues and sector I/O shared by all disk drivers (see docs/drivers/storage.md). */
#pragma once
#include <stdint.h>
#include "sched/sched.h"
#include "device/device.h"
#include "mm/physical/dma.h"
#include "passthrough.h"

#define BLOCK_DEVICE_NAME_LENGTH 16
#define BLOCK_DEVICE_MAXIMUM     64   /* registry slots: disks and partitions together */

#define BLOCK_GUID_SIZE          16
#define BLOCK_MODEL_LENGTH       48
#define BLOCK_QUEUE_DEPTH_MAXIMUM 32  /* requests in flight per disk (one AHCI NCQ queue) */

typedef struct block_device block_device_t;
typedef struct block_request block_request_t;
typedef struct block_request_queue block_request_queue_t;

/* A request status besides 0 and -1: the command timed out and could not be aborted, so the device may still use the buffer. */
#define BLOCK_TRANSFER_DEVICE_STUCK (-2)

typedef enum {
    BLOCK_OPERATION_READ,
    BLOCK_OPERATION_WRITE,
    BLOCK_OPERATION_FLUSH,      /* makes every completed write durable (drains a volatile write cache) */
    BLOCK_OPERATION_DISCARD,    /* the sector range holds no data anymore (TRIM, Deallocate, virtio discard) */
} block_operation_t;

/* One command for a whole disk; partitions add their offset before it is built (see docs/drivers/storage.md). */
struct block_request {
    block_operation_t operation;
    uint64_t          first_sector;
    uint64_t          sector_count;              /* 0 for a flush */
    uint64_t          buffer_physical_address;   /* page-aligned bounce buffer below 4 GiB, read and write only */
    uint32_t          hardware_queue;            /* the submitting CPU's queue, below the disk's hardware_queue_count */
    uint32_t          tag;                       /* unique among the disk's requests in flight, below its queue depth */
    uint32_t          attempts;                  /* times the driver issued it; each driver bounds its own retries */
    uint32_t          driver_generation;         /* the driver's own mark (NVMe: the controller reset it was issued after) */
    uint8_t           fault_injected;            /* io-timeout-fail: the driver never announces it, so it times out */
    /* Private to kernel/block/ */
    block_request_queue_t *queue;
    volatile int      status;
    volatile uint32_t completed;
    wait_queue_t      completion_wait_queue;
    dma_buffer_t      bounce;
    uint32_t          bounce_pages;
    uint8_t          *caller_buffer;
};

/* Starts the request in thread context (it may sleep for a hardware slot); the driver ends it with block_request_complete. */
typedef void (*block_submit_function_t)(block_device_t *disk, block_request_t *request);
/* Ends every request the device has finished: polled devices, and the last look before a timeout. */
typedef void (*block_poll_function_t)(block_device_t *disk);
/* The request is past its deadline: recover until the device no longer owns its buffer, then complete or reissue it. */
typedef void (*block_timeout_function_t)(block_device_t *disk, block_request_t *request);
/* Power-off: puts the device in a safe state (NVMe CC.SHN); no command follows. */
typedef void (*block_shutdown_function_t)(block_device_t *device);

struct block_device {
    char                      name[BLOCK_DEVICE_NAME_LENGTH];
    const char               *driver_name;
    uint32_t                  sector_size;
    uint64_t                  sector_count;
    uint32_t                  maximum_sectors_per_transfer;   /* 0 = limited only by the bounce buffer */
    block_submit_function_t   submit;                         /* NULL once removed */
    block_poll_function_t     poll;                           /* NULL: submit completes every request before it returns */
    block_timeout_function_t  timeout;                        /* NULL: submit completes every request before it returns */
    uint32_t                  queue_depth;                    /* requests in flight at once, 0 = 1 */
    uint32_t                  hardware_queue_count;           /* submission queues, 0 = 1; CPU n uses queue n % count */
    uint8_t                   read_only;                      /* writes and discards fail */
    uint8_t                   volatile_write_cache;           /* a flush is needed for durability */
    uint8_t                   discard_supported;
    uint8_t                   polled;                         /* no device interrupt: waiters poll once per tick */
    uint64_t                  maximum_discard_sectors;        /* per discard request; 0 = unlimited */
    uint32_t                  injected_timeouts;              /* commands left that the driver drops (io-timeout-fail) */
    block_shutdown_function_t shutdown;                       /* NULL = nothing to do at power-off */
    block_ata_command_function_t        ata_command;          /* ATA pass-through (SMART), NULL without one */
    block_nvme_admin_command_function_t nvme_admin_command;   /* NVMe admin pass-through (health log), NULL without one */
    uint32_t                  nvme_namespace_id;              /* NVME_IOCTL_ID, 0 for other disks */
    void                     *driver_data;
    block_device_t           *parent;                         /* whole disk of a partition, NULL for a disk */
    uint64_t                  parent_first_sector;            /* partition start on the parent disk */
    uint32_t                  partition_number;               /* 1-based, 0 for a whole disk */
    uint8_t                   partition_guid[BLOCK_GUID_SIZE];  /* GPT unique partition GUID as stored on disk, zero without one */
    block_device_t           *first_partition;                /* the disk's registered partitions, newest first */
    block_device_t           *next_partition;                 /* the next partition of the same disk */
    char                      model[BLOCK_MODEL_LENGTH];      /* product name the disk reports, "" when unknown */
    int                       removable;                      /* removable medium (SCSI RMB bit): USB sticks, card readers */
    int                       mounted;                        /* claimed by a filesystem or swap area, so no partition rescan */
    int                       removed;                        /* unplugged or rescanned away: every request fails */
    struct vnode             *file_node;                      /* held until unplug or partition rescan */
    block_request_queue_t    *queue;                          /* a disk's requests in flight; partitions use their disk's */
    device_t                  device;                         /* /sys/class/block/<name>; its parent is the driver's, else the probing device */
};

/* block_sysfs.c: the block class device of a registered disk or partition, and its removal before the slot is freed. */
void block_device_model_add(block_device_t *device);
void block_device_model_remove(block_device_t *device);

/* Appends text (length bytes at most, trailing spaces dropped) to a model name, a space between parts. */
void block_model_append(char model[BLOCK_MODEL_LENGTH], const char *text, uint32_t length);
/* Copies the description into a new device, self-tests sector 0 and scans partitions; NULL unless the sector size is 512, 1024, 2048 or 4096. */
block_device_t *block_device_register(const block_device_t *description);
/* Hot-unplug: drains the disk's queue, marks the disk and its partitions removed and frees their registry slots (see docs/drivers/storage.md). */
void block_device_unregister(block_device_t *device);
/* A mount, swap area or open request keeps its device alive with a reference; a removed device stays allocated but fails every request. */
void block_device_retain(block_device_t *device);
void block_device_release(block_device_t *device);
/* One filesystem or swap area at a time: 1 if the caller got the device, 0 while another holds it (Linux bd_prepare_to_claim). */
int  block_device_claim(block_device_t *device);
void block_device_unclaim(block_device_t *device);
block_device_t *block_device_find(const char *name);
/* The GPT partition with this unique GUID (bytes as stored on disk), or NULL. */
block_device_t *block_device_find_by_partition_guid(const uint8_t guid[BLOCK_GUID_SIZE]);

/* Registry slots: index 0 .. block_device_count() - 1 (NULL for a free slot). */
int             block_device_count(void);
block_device_t *block_device_at(int index);

/* Writes prefix plus the first free letter ("sda", "sdb", ...) into name. */
void block_device_name_with_letter(char name[BLOCK_DEVICE_NAME_LENGTH], const char *prefix);

/* The cgroup io controller; every hook gets the device number of the whole disk. */
typedef struct {
    /* Runs (and may sleep) before a transfer; 1 when the request now holds the disk, so finish must follow. */
    int  (*throttle)(uint32_t disk_number, int is_write, uint64_t bytes);
    /* After each successful transfer. */
    void (*charge)(uint32_t disk_number, int is_write, uint64_t bytes);
    /* After every transfer of a request throttle returned 1 for, successful or not: the next queued request may start. */
    void (*finish)(uint32_t disk_number);
} block_accounting_hooks_t;
void block_set_accounting_hooks(const block_accounting_hooks_t *hooks);

/* Return 0 on success, -1 on a range or device error. */
int block_read(block_device_t *device, uint64_t first_sector, uint32_t sector_count, void *buffer);
int block_write(block_device_t *device, uint64_t first_sector, uint32_t sector_count, const void *buffer);
int block_flush(block_device_t *device);
/* Discards a sector range (the whole disk or a partition) in requests of the driver's size; -1 on error, BLOCK_DISCARD_UNSUPPORTED without driver support. */
#define BLOCK_DISCARD_UNSUPPORTED (-2)
int block_discard(block_device_t *device, uint64_t first_sector, uint64_t sector_count);
/* Power-off and reboot: drains, flushes and shuts down every disk, then refuses all further I/O. */
void block_shutdown_all(void);
/* System suspend: stop every queue, wait until it drains and flush the disk; requests wait until block_io_resume. */
void block_io_suspend(void);
void block_io_resume(void);

/* request_queue.c: drivers end a request from any context, interrupt handlers included. */
void block_request_complete(block_request_t *request, int status);
int  block_request_completed(const block_request_t *request);

#define BLOCK_COMMAND_TIMEOUT_TICKS (30 * SYSTEM_TIMER_TICKS_PER_SECOND)   /* Linux blk-mq rq_timeout: a cache flush after a large write needs seconds */

/* Drivers' own synchronous commands: sleeps until condition(context), at most 30 s; polled re-checks every tick (no interrupt). 0 = timed out. */
int block_command_wait(wait_queue_t *queue, int (*condition)(void *context), void *context, int polled);

/* Reads the MBR or GPT of a whole disk and registers one device per partition; returns the partition count. */
int block_partitions_scan(block_device_t *disk);
/* Drops the disk's partitions and scans again; returns -1 while one of them is mounted. */
int block_partitions_rescan(block_device_t *disk);
