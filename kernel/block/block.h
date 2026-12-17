/* kernel/block/block.h — block device registry and sector I/O shared by all disk drivers (see docs/drivers/storage.md). */
#pragma once
#include <stdint.h>
#include "sched/sched.h"
#include "device/device.h"

#define BLOCK_DEVICE_NAME_LENGTH 16
#define BLOCK_DEVICE_MAXIMUM     64   /* registry slots: disks and partitions together */

#define BLOCK_GUID_SIZE          16
#define BLOCK_MODEL_LENGTH       48

typedef struct block_device block_device_t;

/* A driver returns this when a command timed out and could not be aborted, so the device may still use the buffer. */
#define BLOCK_TRANSFER_DEVICE_STUCK (-2)

/* Drivers transfer sector_count sectors to or from a physically contiguous DMA buffer: 0, -1 or BLOCK_TRANSFER_DEVICE_STUCK. */
typedef int (*block_transfer_function_t)(block_device_t *device, uint64_t first_sector,
                                         uint32_t sector_count, uint64_t buffer_physical_address);
/* Makes every completed write durable (drains the device's volatile write cache). */
typedef int (*block_flush_function_t)(block_device_t *device);
/* Tells the device that sector_count sectors from first_sector hold no data anymore (TRIM, Deallocate, virtio discard). */
typedef int (*block_discard_function_t)(block_device_t *device, uint64_t first_sector, uint64_t sector_count);
/* Power-off: puts the device in a safe state (NVMe CC.SHN); no command follows. */
typedef void (*block_shutdown_function_t)(block_device_t *device);

struct block_device {
    char                      name[BLOCK_DEVICE_NAME_LENGTH];
    const char               *driver_name;
    uint32_t                  sector_size;
    uint64_t                  sector_count;
    uint32_t                  maximum_sectors_per_transfer;   /* 0 = limited only by the bounce buffer */
    block_transfer_function_t read;
    block_transfer_function_t write;
    block_flush_function_t    flush;                          /* NULL = no volatile write cache */
    block_discard_function_t  discard;                        /* NULL = the device cannot discard */
    uint64_t                  maximum_discard_sectors;        /* per discard call; 0 = unlimited */
    block_shutdown_function_t shutdown;                       /* NULL = nothing to do at power-off */
    void                     *driver_data;
    block_device_t           *parent;                         /* whole disk of a partition, NULL for a disk */
    uint64_t                  parent_first_sector;            /* partition start on the parent disk */
    uint32_t                  partition_number;               /* 1-based, 0 for a whole disk */
    uint8_t                   partition_guid[BLOCK_GUID_SIZE];  /* GPT unique partition GUID as stored on disk, zero without one */
    block_device_t           *first_partition;                /* the disk's registered partitions, newest first */
    block_device_t           *next_partition;                 /* the next partition of the same disk */
    char                      model[BLOCK_MODEL_LENGTH];      /* product name the disk reports, "" when unknown */
    int                       removable;                      /* removable medium (SCSI RMB bit): USB sticks, card readers */
    int                       mounted;                        /* a filesystem uses it, so no partition rescan */
    int                       removed;                        /* unplugged or rescanned away: every request fails */
    struct vnode             *file_node;                      /* held until unplug or partition rescan */
    device_t                  device;                         /* /sys/class/block/<name>, below the probing device; holds the reference count */
};

/* block_sysfs.c: the block class device of a registered disk or partition, and its removal before the slot is freed. */
void block_device_model_add(block_device_t *device);
void block_device_model_remove(block_device_t *device);

/* Appends text (length bytes at most, trailing spaces dropped) to a model name, a space between parts. */
void block_model_append(char model[BLOCK_MODEL_LENGTH], const char *text, uint32_t length);
/* Copies the description into a new device, self-tests sector 0 and scans partitions; NULL unless the sector size is 512, 1024, 2048 or 4096. */
block_device_t *block_device_register(const block_device_t *description);
/* Hot-unplug: waits for the transfer in flight, marks the disk and its partitions removed and frees their registry slots (see docs/drivers/storage.md). */
void block_device_unregister(block_device_t *device);
/* A mount, swap area or open request keeps its device alive with a reference; a removed device stays allocated but fails every request. */
void block_device_retain(block_device_t *device);
void block_device_release(block_device_t *device);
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
/* Discards a sector range (the whole disk or a partition) in calls of the driver's size; -1 on error, BLOCK_DISCARD_UNSUPPORTED without a driver function. */
#define BLOCK_DISCARD_UNSUPPORTED (-2)
int block_discard(block_device_t *device, uint64_t first_sector, uint64_t sector_count);
/* Power-off and reboot: flushes and shuts down every disk, then refuses all further I/O. */
void block_shutdown_all(void);
/* Flush every disk and block further transfers until block_io_resume (system suspend). */
void block_io_suspend(void);
void block_io_resume(void);

#define BLOCK_COMMAND_TIMEOUT_TICKS (30 * SYSTEM_TIMER_TICKS_PER_SECOND)   /* Linux blk-mq rq_timeout: a cache flush after a large write needs seconds */

/* Drivers' submit-and-wait: sleeps until condition(context), at most 30 s; polled re-checks every tick (no interrupt). 0 = timed out. */
int block_command_wait(wait_queue_t *queue, int (*condition)(void *context), void *context, int polled);

/* Reads the MBR or GPT of a whole disk and registers one device per partition; returns the partition count. */
int block_partitions_scan(block_device_t *disk);
/* Drops the disk's partitions and scans again; returns -1 while one of them is mounted. */
int block_partitions_rescan(block_device_t *disk);
