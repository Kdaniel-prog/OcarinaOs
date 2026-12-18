# Storage drivers

Phase H3. Code: `kernel/block/`, `kernel/drivers/storage/`. Status matrix: [../hardware.md](../hardware.md).

## Block device layer (`kernel/block/block.c`)
Every disk driver fills a `block_device_t` (name, driver name, sector size, sector count, read/write/flush callbacks,
optional `maximum_sectors_per_transfer`, optional `discard`) and calls `block_device_register`. The layer:

- rejects a disk whose sector size is not 512, 1024, 2048 or 4096 bytes (`[block] nvme2n1: sector size 65536 not
  supported, rejected`), so no file system or bounce-buffer split ever sees an odd size;
- keeps up to 64 live devices (disks and partitions) in a registry, finds them by name (`block_device_find`,
  which also rejects duplicate names) and lists them with `block_device_count` / `block_device_at`. Each device is its
  own reference-counted object (see [Removal and device lifetime](#removal-and-device-lifetime));
- names disks like Linux: `sda`, `sdb` (ATA, AHCI and USB mass storage), `nvme0n1` (NVMe controller 0, namespace 1),
  `vda` (virtio-blk).
  `block_device_name_with_letter` picks the first free letter;
- keeps the product name the drive reports (`block_model_append`: ATA IDENTIFY, NVMe Identify Controller MN, SCSI INQUIRY
  vendor and product) and the removable-medium bit of USB disks; registration logs both
  (`[block] sdb: 131072 sectors of 512 bytes, QEMU QEMU HARDDISK, removable`) and `/sys/block/<disk>/{model,removable}` show them;
- `block_read` / `block_write` take any kernel buffer. They check the range, split the request into chunks and copy
  through one 64 KiB DMA bounce buffer, so driver callbacks always get a physically contiguous, page-aligned buffer;
- runs a self-test at registration: reads sector 0 and prints its leading printable text
  (`[NVMe] sector 0: OCARINA-TEST-DISK-nvme`). Only when sector 0 starts with `OCARINA-TEST-DISK-` (the `make test`
  disks) it also writes a pattern to sector 1 and reads it back (`sector 1 write verified`), then fills 64 KiB from byte
  64 KiB on, discards it and expects zeros (`discard verified`, or `discard not supported`). Real disks never get written;
- `block_discard` (MEM-10) tells a disk that a sector range holds no data (SSD TRIM, thin-provisioned images). A partition
  discards through its disk with the partition offset added; the driver's `maximum_discard_sectors` splits long ranges;
  `BLOCK_DISCARD_UNSUPPORTED` means the driver has no `discard` function. Drivers: AHCI sends DATA SET MANAGEMENT with
  the TRIM feature (one 512-byte block of up to 64 ranges of 65535 sectors, when IDENTIFY word 169 bit 0 is set), NVMe
  sends Dataset Management with the Deallocate attribute (one range per command, when ONCS bit 2 is set), virtio-blk
  sends `VIRTIO_BLK_T_DISCARD` (when `VIRTIO_BLK_F_DISCARD` is negotiated and the disk is writable). The block device
  nodes accept `BLKDISCARD` (byte range, sector aligned, `EINVAL` outside the device, `EOPNOTSUPP` without driver support);

- serializes all I/O on the shared bounce buffer with a sleeping lock (`kernel/lib/locks/sleep_lock.h`), because
  drivers sleep mid-transfer;
- `block_flush` makes completed writes durable: it calls the disk's `flush` callback under the same lock (a partition
  flushes its disk). Drivers: ATA `FLUSH CACHE` (0xE7), AHCI `FLUSH CACHE EXT` (0xEA, a command without a PRDT
  entry), NVMe Flush when Identify Controller reports a volatile write cache (VWC bit 0), virtio-blk
  `VIRTIO_BLK_T_FLUSH` (a two-descriptor chain) when `VIRTIO_BLK_F_FLUSH` is negotiated. `NULL` means no write cache;
- scans partition tables when a disk registers, see below;
- publishes block nodes in the boot device directory, including late arrivals. Partition rescans use the same path;
- `block_device_unregister` (USB hot-unplug) removes the disk and its partitions, see below.

Not yet: per-device request queues (one bounce buffer serializes every disk), FUA writes.

### Removal and device lifetime
A `block_device_t` is allocated by `block_device_register` (or by the partition scan) and freed only after its last
reference, like a Linux `gendisk` marked dead. The count lives in the embedded driver-model `device_t`
(`block_device_retain` / `block_device_release`; its `release` frees the device). References are held by the registry
until removal, by every mount (`disk_mount_at`; there is no unmount yet, so a mount keeps an unplugged disk's few
hundred bytes until power-off), by a swap area, by each partition on its disk, and for the duration of every
`block_read`, `block_write`, `block_flush`, `block_discard` and block-node read, write or ioctl (they sleep).

`block_device_unregister` first removes the sysfs and `/dev` entries (open descriptors keep their old node, whose
private pointer is cleared), then takes the I/O lock, so the request in flight finishes, marks the disk and every
partition `removed`, clears their driver callbacks and `driver_data`, frees their registry slots and drops the registry
references. From then on every request through an old pointer (a mount, a swap area, an open descriptor) fails with
`EIO` before it reaches a driver. The next disk can take the same registry slot, name and device number (`sdb`, 8:16),
but it is a new object, so an old pointer never names it. A partition rescan (`BLKRRPART`) removes the old partitions
the same way. `make test` step 28 checks this with a mounted USB disk ([testing.md](../testing.md#storage-step-27)).

## Partitions (`kernel/block/partition.c`)
`block_partitions_scan` runs for every whole disk at registration. Each partition becomes its own `block_device_t`
with `parent` and `parent_first_sector` set; its read and write callbacks add the offset and call the disk's driver,
so the bounce buffer, flush and hot-unplug work unchanged. Names follow Linux: `sda1`, `vda5`, and `nvme0n1p1`
(a `p` when the disk name ends in a digit). Log line: `[virtio-blk] vda5: partition at sector 36864, 8192 sectors`.

- **MBR:** four primary entries; extended partitions (types 0x05, 0x0F, 0x85) are followed through their EBR chain,
  logical partitions are numbered from 5, at most 60 of them, every logical partition must lie inside the extended partition, and the EBR chain may only move forward (so it cannot loop).
  A sector 0 that is really a FAT, exFAT or NTFS boot sector (they also end in `55 AA`) is not taken for an MBR, so whole-disk
  filesystems keep working.
- **GPT:** a protective MBR (type 0xEE) leads to the GPT header at LBA 1. Header and entry array CRC32s are checked
  (`kernel/lib/checksum/crc32.c`); when the primary header or its entries are bad, the backup header in the last sector is
  used (`[part] nvme0n1: primary GPT damaged, using the backup header`). Entries must lie inside the usable range;
  unused entries (zero type GUID) are skipped, and partition numbers keep their table index.
- `block_partitions_rescan` (the `BLKRRPART` ioctl on `/dev/<disk>`) drops the disk's partitions and scans again; it
  fails with `EBUSY` while one of them is mounted (`block_device_t.mounted`).
- `/dev/<name>` nodes for disks and partitions are created by `kernel/vfs/block_device_files.c`
  ([../filesystems.md](../kernel/filesystems.md#block-devices-and-partitions)). File data is cached above this layer by the page cache
([../memory.md](../kernel/memory.md#user-memory-copy-on-write-and-the-page-cache)).

## Interrupts (S7)
AHCI, NVMe and virtio-blk get their interrupt from `pci_attach_interrupt` or `virtio_transport_attach_interrupt`
([platform.md](platform.md#msi-and-msi-x-for-drivers)). Each driver has one place that waits for a completion
(`ahci_issue`, `nvme_execute`, `virtio_block_request`). It submits the command, then calls the shared
`block_command_wait`, which computes the 30 s deadline (Linux blk-mq's default `rq_timeout`; a cache flush after a large write needs seconds on a busy host, and 5 s once took a virtio-blk disk offline in the middle of a 1 GiB ext4 write) from the same monotonic clock as the wait queue.
A delayed timer interrupt can leave the cached tick counter behind that clock. Interrupt-driven commands
also check completion every 100 ms in case an interrupt was lost. The final check precedes device recovery. The interrupt handler acknowledges the device (AHCI `IS`/`PxIS`
collected per port, NVMe masks vector 0 through `INTMS` when it is not on MSI-X, virtio reads nothing on MSI-X and the
ISR register on INTx) and wakes the queue. Without any interrupt (`PCI_INTERRUPT_NONE`) the waiter re-checks once per
tick instead.

## Command timeouts
A command that times out may still be owned by the device, which could later DMA into a buffer that has been
reused. So a driver never returns from a timeout while the device can still touch the buffer:

- **AHCI:** stops the port's command list (`PxCMD.ST` cleared, wait for `CR` to clear), resets the link with a
  COMRESET (`PxSCTL.DET`), and starts the port again. A device error (`TFES`) gets the same recovery.
- **NVMe:** completions are matched by command identifier, and stale ones from an earlier command are skipped. On a
  timeout the controller is reset (`CC.EN = 0` ends every outstanding command), the I/O queues are created again
  (`[NVMe] controller reset done, queues rebuilt`), and the command is retried once, like Linux `nvme_retry_req`
  does for commands a reset cancelled. If the reset fails, the controller is disabled and later commands fail at once.
  `make test` step 17 boots with `ocarina.self_test=faults`: the driver writes the first I/O command to the queue
  without ringing the doorbell, so the controller never sees it, the command times out after 30 s, and the retried
  read after the reset must return the disk's signature.
- **virtio-blk:** the device is reset (status 0, which stops all queue access) and the disk goes offline.
- **ATA PIO:** after the soft reset at boot the driver sleeps until the drive leaves BSY (up to 31 s, the ATA limit),
  because QEMU finishes the reset later and drops an IDENTIFY sent before. Data transfers poll with a 1 s limit. `FLUSH CACHE` sleeps a tick between status checks for up to
  30 s (Linux's command timeout), because the drive (or QEMU's host `fdatasync`) may write back a large cache.
- If a device cannot be stopped, the driver returns `BLOCK_TRANSFER_DEVICE_STUCK`. The block layer then leaves the
  64 KiB bounce buffer to the device and allocates a new one, and the driver fails every later request at once.

USB mass storage does the same through xHCI: a timed-out transfer stops its endpoint and moves the dequeue pointer
past it before the buffer is released, and a timed-out command aborts the command ring
([usb.md](usb.md)).

Slow state changes that raise no interrupt (controller reset, port spin-up, BIOS handoff) use `SLEEP_UNTIL` from
`kernel/hal/cpu/poll.h`, which sleeps one tick between checks. `POLL_UNTIL` (port 0x80 delays, about 1 µs each) is left only
for short register handshakes and for code that runs before the scheduler.

DMA memory comes from `dma_allocate` (`kernel/mm/physical/dma.c`): zeroed, physically contiguous pages below the controller's
address limit (AHCI reads `CAP.S64A`; the shared bounce buffer stays below 4 GiB for every driver), reached through the
HHDM. Descriptor writes are ordered before the doorbell with `dma_memory_barrier`. Never hand a stack buffer to a
device or to `virt_to_phys`: kernel stacks live outside the HHDM ([../kernel-hardening.md](../kernel/kernel-hardening.md#kernel-stacks-sec-7)).
`block_read` and `block_write` accept any kernel buffer, stack included, because they copy through the bounce buffer.

## Power (driver model hooks)
A system suspend (`/sys/power/state`) syncs the filesystems, then `block_io_suspend()` flushes every disk and holds the
block I/O lock until `block_io_resume()`, so no transfer reaches a suspended disk. AHCI suspend stops every command
engine and masks the HBA interrupt; resume resets the HBA, spins the ports up, waits for the link and starts the engines
again on the kept command-list memory. NVMe suspend is a normal shutdown (`CC.SHN`), resume disables the controller and
rebuilds the admin and I/O queues as the command-timeout recovery does. `shutdown` hooks of both stop the controller
once the disks were flushed. ATA PIO and virtio-blk have no `resume` yet. Step 20 reads a sector from an AHCI and an NVMe
disk after the cycle.

## ATA PIO (`kernel/drivers/storage/ata/ata.c`)
Primary legacy IDE channel (ports 0x1F0/0x3F6), master and slave, 28-bit LBA, 512-byte sectors, at most 255
sectors per command. `ata_identify_parse` decodes IDENTIFY data (model, LBA28/LBA48 sector count, logical sector
size) and is shared with AHCI. On q35 there is no legacy IDE channel and the probe finds nothing.

## AHCI (`kernel/drivers/storage/ahci/ahci.c`)
1. Finds PCI class 01/06 interface 01, maps ABAR (BAR5), enables memory space and bus mastering.
2. BIOS/OS handoff when `CAP2.BOH` is set, then HBA reset (`GHC.HR`) and `GHC.AE`.
3. For each implemented port: spin up and power on, wait for `SSTS.DET = 3`, stop the port, point `PxCLB`/`PxFB`
   at one page (command list at 0, received FIS at 1024, one command table at 2048, IDENTIFY buffer at 3072),
   enable FIS receive. The signature then tells ATA (0x00000101) from ATAPI; only ATA disks are started.
4. Commands use slot 0 and one PRDT entry: IDENTIFY, READ DMA EXT, WRITE DMA EXT (48-bit LBA); FLUSH CACHE EXT
   has no PRDT entry; DATA SET MANAGEMENT (TRIM) writes its range block into the IDENTIFY buffer, which is free after setup.

Not yet: ATAPI (CD-ROM), NCQ, multiple slots, port multipliers, hot plug.

## NVMe (`kernel/drivers/storage/nvme/nvme.c`)
1. Finds PCI class 01/08 interface 02, maps BAR0.
2. Reset: clear `CC.EN`, wait for `CSTS.RDY = 0` (timeout from `CAP.TO`), program `AQA`/`ASQ`/`ACQ` with a 16-entry
   admin queue pair, set `CC` (enable, 64-byte SQ entries, 16-byte CQ entries, 4 KiB pages), wait for `RDY`.
3. Identify Controller (model, MDTS, namespace count), then Create I/O Completion Queue and Create I/O Submission
   Queue (queue 1, 16 entries, physically contiguous).
4. Identify Namespace for each namespace up to 8: size and the active LBA format give sector count and size
   (`LBADS` outside 9..31 is rejected; the block layer then rejects any size other than 512 to 4096).
5. READ/WRITE use PRP1/PRP2; a transfer longer than two pages uses the controller's PRP list page. The transfer
   limit is the smaller of MDTS and one PRP list page.
6. Dataset Management (Deallocate) builds its one range in the PRP list page, which the block lock keeps free.

Completion: the I/O completion queue is created with interrupts enabled on vector 0. The waiter checks the phase bit
of the next completion entry after each wake-up, skips entries whose command identifier is not the one it waits for,
then advances the CQ head doorbell. On a shared INTx line the handler acts only when a completion is pending.

## virtio-blk (`kernel/drivers/storage/virtio/virtio_block.c`)
Matches 1AF4:1042 (modern) and 1AF4:1001 (transitional, as on QEMU's q35 root bus) and uses only the modern
transport: walks the vendor-specific capabilities (`pci_find_capability(..., PCI_CAPABILITY_VENDOR, ...)`) and maps
the common, notify and device configuration regions. Negotiates `VIRTIO_F_VERSION_1` (plus `VIRTIO_BLK_F_RO` when
offered, which drops the write callback), sets up queue 0 with up to 16 entries in one page and reads the capacity
from the device configuration. Each request is a three-descriptor chain: header, data, status byte. A flush
(`VIRTIO_BLK_F_FLUSH`, negotiated when offered) has no data descriptor. A discard (`VIRTIO_BLK_F_DISCARD`) is header,
one 16-byte segment, status; the segment sits in the request page after the status byte.

The transport (capability walk, status handshake, split virtqueue) lives in `kernel/hal/bus/virtio.c`, shared with virtio-net,
virtio-snd and virtio-gpu.
