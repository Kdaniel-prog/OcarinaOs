# Storage drivers

Phase H3. Code: `kernel/block/`, `kernel/drivers/storage/`. Status matrix: [../hardware.md](../hardware.md).

## Block device layer (`kernel/block/block.c`)
Every disk driver fills a `block_device_t` (name, driver name, sector size, sector count, the `submit` callback and,
for drivers that complete by interrupt, `poll` and `timeout`; `queue_depth`, `hardware_queue_count`,
`volatile_write_cache`, `discard_supported`, `read_only`, optional `maximum_sectors_per_transfer`) and calls
`block_device_register`. The layer:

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
- `block_read` / `block_write` take any kernel buffer. They check the range, split it into requests of at most 64 KiB
  (or the driver's limit) and copy through each request's own DMA bounce buffer, so drivers always get a physically
  contiguous, page-aligned buffer below 4 GiB; see [Request queues](#request-queues-h25);
- runs a self-test at registration: reads sector 0 and prints its leading printable text
  (`[NVMe] sector 0: OCARINA-TEST-DISK-nvme`). Only when sector 0 starts with `OCARINA-TEST-DISK-` (the `make test`
  disks) it also writes a pattern to sector 1 and reads it back (`sector 1 write verified`), then fills 64 KiB from byte
  64 KiB on, discards it and expects zeros (`discard verified`, or `discard not supported`). Real disks never get written;
- `block_discard` (MEM-10) tells a disk that a sector range holds no data (SSD TRIM, thin-provisioned images). A partition
  discards through its disk with the partition offset added; the driver's `maximum_discard_sectors` splits long ranges;
  `BLOCK_DISCARD_UNSUPPORTED` means the driver did not set `discard_supported` (or the disk is read-only). Drivers: AHCI sends DATA SET MANAGEMENT with
  the TRIM feature (one 512-byte block of up to 64 ranges of 65535 sectors, when IDENTIFY word 169 bit 0 is set), NVMe
  sends Dataset Management with the Deallocate attribute (one range per command, when ONCS bit 2 is set), virtio-blk
  sends `VIRTIO_BLK_T_DISCARD` (when `VIRTIO_BLK_F_DISCARD` is negotiated and the disk is writable). The block device
  nodes accept `BLKDISCARD` (byte range, sector aligned, `EINVAL` outside the device, `EOPNOTSUPP` without driver support);

- `block_flush` makes completed writes durable: one flush request through the disk's queue (a partition flushes its
  disk). It covers every write that completed before it was issued, like Linux `REQ_PREFLUSH`, and `block_write`
  returns only after its requests completed, so "write, flush, write the commit record" is ordered without a queue
  barrier. Drivers: ATA `FLUSH CACHE` (0xE7), AHCI `FLUSH CACHE EXT` (0xEA, a non-queued command, so the NCQ queue
  drains first), NVMe Flush when Identify Controller reports a volatile write cache (VWC bit 0), virtio-blk
  `VIRTIO_BLK_T_FLUSH` (a two-descriptor chain) when `VIRTIO_BLK_F_FLUSH` is negotiated. Without
  `volatile_write_cache` a flush succeeds at once;
- scans partition tables when a disk registers, see below;
- publishes block nodes in the boot device directory, including late arrivals. Partition rescans use the same path;
- `block_device_unregister` (USB hot-unplug) removes the disk and its partitions, see below.

Not yet: FUA writes (every durable write is a write plus a flush), more than one request in flight on virtio-blk,
USB mass storage and ATA PIO (their `submit` completes the request before it returns).

### Request queues (H25)
Code: `kernel/block/queue/request_queue.c`, like Linux blk-mq with one tag set per disk.

- **Tags.** Each whole disk has a `block_request_queue_t` with `queue_depth` tags (at most 32: an AHCI NCQ queue, the
  NVMe queue size divided among the namespaces). Free tags are one bitmap word taken with a compare-and-swap of its
  lowest set bit (`O(1)`); a submitter that finds none sleeps on the queue's `tag_wait_queue`. Tag `n` owns the
  `block_request_t` `n`, allocated on its first use, and its bounce buffer (grow-only; tags 0-3 keep theirs between
  requests, the others give it back, so an idle disk holds at most 256 KiB of bounce pages).
- **Asynchrony.** `block_read` / `block_write` keep up to four requests of one call in flight (a window: more start
  while tags are free, the oldest is waited for, and only an empty window sleeps for a tag, so no thread holds tags
  while it waits for more). Many threads at once fill the whole depth. The driver's `submit` hands the request to the
  hardware and returns; the interrupt handler ends it with `block_request_complete`, which wakes the one thread
  sleeping on that request. `[block] sdb: 16 requests in flight` logs each new power of two reached.
- **Hardware queues.** `request->hardware_queue` is the submitting CPU modulo the disk's `hardware_queue_count`; NVMe
  uses it to pick its per-CPU queue pair. `/sys/block/<disk>/mq/<n>/{cpu_list,nr_tags}` and
  `/sys/block/<disk>/queue/nr_requests` show the mapping like Linux.
- **Timeouts.** A waiter that reaches `queue/io_timeout` (30 s by default, writable in milliseconds like Linux) first
  lets the driver `poll` (a lost interrupt), then calls its `timeout`, which recovers until the device no longer owns
  the buffer and completes or reissues the request. `/sys/block/<disk>/io-timeout-fail` takes a count of read and
  write commands the driver must drop (never ring the doorbell), the fault injection steps 33 and 17 use.
- **Stop, drain, kill.** `block_queue_stop` makes new requests wait (suspend, power-off, partition rescan),
  `block_queue_drain` sleeps until every tag is free, `block_queue_kill` (removal) fails waiting submitters and drains.
  A suspend stops every disk's queue, drains it and flushes the cache through the stopped queue (Linux
  `blk_mq_freeze_queue`); `block_io_resume` starts the same disks again. Power-off does the same and never restarts.
- **Locking.** No global lock and never the kernel lock: the tag bitmap, `stop_count`, `dead` and the injected-fault
  count are atomics; the wait queues have their own spinlocks; a request belongs to the thread that took its tag
  until it completes. Completion runs in interrupt context and only stores the status, sets `completed` and wakes; it
  holds a queue reference (`references`) across the wake, so a waiter that frees the tag, or a removal that frees the
  queue, never frees memory the completer still touches. The registry has a sleeping lock (`block_registry_lock`, thread context, nothing sleeps under it) for
  its slots; device reference counts are atomic.
- **cgroup io.** `block_read` / `block_write` call the io controller's `throttle` before and `charge` / `finish` after
  each call, as before, so `io.max` and `io.weight` keep working (step 9, CGROUP-2).
- **Block device files** (`/dev/sdX`, `/dev/nvmeXnY`) are `lock_free` (KLOCK-1): `read`, `write`, `pread64`, `pwrite64`
  and `poll` never take the kernel lock. A node's device pointer is read and retained under `block_file_lock` (a leaf
  spinlock), which removal also takes to clear it, so a descriptor of an unplugged disk gets EIO and never a freed
  device. The position of a shared descriptor races like Linux's for block devices. They send inotify access, modify,
  open and close events like other files (inotify takes its own locks). The cgroup io hooks take
  the controller's own lock ([linux-abi.md](../kernel/linux-abi.md), "cgroup v2").
- **What still takes the kernel lock:** `ioctl` (the system call takes it; the block ioctls do not need it, except
  `BLKRRPART`, whose partition rescan adds and removes driver-model devices and `/dev` nodes), and disk registration
  and removal (driver model, sysfs and `/dev` nodes; they run in the drivers' kernel threads, which hold it).
- **Guarantees for file systems:** `block_read`, `block_write`, `block_flush` and `block_discard` may be called from
  any thread at once, with or without the kernel lock, but never from an interrupt handler or under a spinlock (they
  sleep). Each call is complete when it returns; a flush covers every write that returned before it was called; a
  removed disk fails every call with -1 and its device stays valid while the caller holds a reference.
- **Throughput** (step 33, QEMU TCG with 4 CPUs while the desktop starts; the figures vary by about a third between
  runs). Before the queues (one synchronous request at a time): 0.8 MiB/s NCQ SATA, 1.1 non-NCQ SATA, 0.6 NVMe, 1.0
  on all three at once for reads and writes. With the queues and the kernel lock still on block files: 16.6 MiB/s
  non-NCQ SATA and 25.7 NVMe alone. With lock-free block files: 51.6 non-NCQ SATA and 34.7 NVMe alone. The NCQ disk
  runs behind a 4 MiB/s QEMU throttle so that 16 commands queue on a loaded host, and the three-disk phases (12.1 MiB/s
  reading, 11.7 writing) wait on it.

### Removal and device lifetime
A `block_device_t` is allocated by `block_device_register` (or by the partition scan) and freed only after its last
reference, like a Linux `gendisk` marked dead. The count lives in the embedded driver-model `device_t`
(`block_device_retain` / `block_device_release`; its `release` frees the device). References are held by the registry
until removal, by every mount (`disk_mount_at`; there is no unmount yet, so a mount keeps an unplugged disk's few
hundred bytes until power-off), by a swap area, by each partition on its disk, and for the duration of every
`block_read`, `block_write`, `block_flush`, `block_discard` and block-node read, write or ioctl (they sleep).

`block_device_unregister` first removes the sysfs and `/dev` entries (open descriptors keep their old node, whose
private pointer is cleared), then kills the disk's queue, so waiting submitters fail and the requests in flight finish
(the driver fails them once the device is gone), marks the disk and every
partition `removed`, clears their driver callbacks and `driver_data`, frees their registry slots and drops the registry
references. From then on every request through an old pointer (a mount, a swap area, an open descriptor) fails with
`EIO` before it reaches a driver. The next disk can take the same registry slot, name and device number (`sdb`, 8:16),
but it is a new object, so an old pointer never names it. A partition rescan (`BLKRRPART`) removes the old partitions
the same way, with the queue stopped and drained around it. `make test` step 28 checks this with a mounted USB disk
([testing.md](../testing.md#storage-step-27)), step 35 with a mounted SATA disk.

## Partitions (`kernel/block/partition.c`)
`block_partitions_scan` runs for every whole disk at registration. Each partition becomes its own `block_device_t`
with `parent` and `parent_first_sector` set and no queue of its own: its requests add the offset and go through the
disk's queue, so tags, flush and hot-unplug work unchanged. Names follow Linux: `sda1`, `vda5`, and `nvme0n1p1`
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
  fails with `EBUSY` while one of them is mounted or swap (`block_device_t.mounted`, set by `block_device_claim`).
- `/dev/<name>` nodes for disks and partitions are created by `kernel/vfs/block_device/block_device_files.c`
  ([../filesystems.md](../kernel/filesystems.md#block-devices-and-partitions)). File data is cached above this layer by the page cache
([../memory.md](../kernel/memory.md#user-memory-copy-on-write-and-the-page-cache)).

## Interrupts (S7)
AHCI, NVMe and virtio-blk get their interrupt from `pci_attach_interrupt` or `virtio_transport_attach_interrupt`
([platform.md](platform.md#msi-and-msi-x-for-drivers)); NVMe adds one MSI-X vector per I/O queue
(`pci_enable_msix_on_cpu`). Block requests complete by interrupt (above). The drivers' own synchronous commands (AHCI
internal commands, NVMe admin commands, virtio-blk requests) submit the command, then call the shared
`block_command_wait`, which computes the 30 s deadline (Linux blk-mq's default `rq_timeout`; a cache flush after a large write needs seconds on a busy host, and 5 s once took a virtio-blk disk offline in the middle of a 1 GiB ext4 write) from the same monotonic clock as the wait queue.
A delayed timer interrupt can leave the cached tick counter behind that clock. Interrupt-driven commands
also check completion every 100 ms in case an interrupt was lost. The final check precedes device recovery. The interrupt handler acknowledges the device (AHCI `IS`/`PxIS`
collected per port, NVMe masks vector 0 through `INTMS` when it is not on MSI-X, virtio reads nothing on MSI-X and the
ISR register on INTx) and wakes the queue. Without any interrupt (`PCI_INTERRUPT_NONE`) the waiter re-checks once per
tick instead.

## Command timeouts
A command that times out may still be owned by the device, which could later DMA into a buffer that has been
reused. So a driver never returns from a timeout while the device can still touch the buffer:

- **AHCI:** error handling (see [AHCI](#ahci-kerneldriversstorageahci)) stops the port's command list (`PxCMD.ST`
  cleared, wait for `CR` to clear), resets the link with a COMRESET (`PxSCTL.DET`) when the device stays busy or the
  failed command is unknown, starts the port again and reissues the interrupted commands one by one.
- **NVMe:** completions are matched by command identifier, and stale ones from an earlier command are skipped. On a
  timeout the controller is reset (`CC.EN = 0` ends every outstanding command), every per-CPU I/O queue is created
  again (`[NVMe] controller reset done, queues rebuilt`), and every outstanding command of every queue is issued again
  at the new tail, at most three times in all, like Linux `nvme_retry_req` does for commands a reset cancelled. A
  request remembers the reset it was issued after (`driver_generation`), so a waiter whose request was already
  reissued waits again instead of resetting a second time. If the reset fails, the controller is disabled and later
  commands fail at once. `make test` step 17 boots with `ocarina.self_test=faults`: the driver writes the first I/O
  command to the queue without ringing the doorbell, so the controller never sees it, the command times out after
  30 s, and the retried read after the reset must return the disk's signature; step 33 does the same through
  `io-timeout-fail` under load and checks the data.
- **virtio-blk:** the device is reset (status 0, which stops all queue access) and the disk goes offline.
- **ATA PIO:** after the soft reset at boot the driver sleeps until the drive leaves BSY (up to 31 s, the ATA limit),
  because QEMU finishes the reset later and drops an IDENTIFY sent before. Data transfers poll with a 1 s limit. `FLUSH CACHE` sleeps a tick between status checks for up to
  30 s (Linux's command timeout), because the drive (or QEMU's host `fdatasync`) may write back a large cache.
- If a device cannot be stopped, the driver completes the request with `BLOCK_TRANSFER_DEVICE_STUCK`. The block layer
  then leaves that request's bounce buffer to the device (the tag allocates a new one), and the driver fails every
  later request at once.

USB mass storage does the same through xHCI: a timed-out transfer stops its endpoint and moves the dequeue pointer
past it before the buffer is released, and a timed-out command aborts the command ring
([usb.md](usb.md)).

Slow state changes that raise no interrupt (controller reset, port spin-up, BIOS handoff) use `SLEEP_UNTIL` from
`kernel/hal/cpu/poll.h`, which sleeps one tick between checks. `POLL_UNTIL` (port 0x80 delays, about 1 µs each) is left only
for short register handshakes and for code that runs before the scheduler.

DMA memory comes from `dma_allocate` (`kernel/mm/physical/dma.c`): zeroed, physically contiguous pages below the controller's
address limit (AHCI reads `CAP.S64A`; the bounce buffers stay below 4 GiB for every driver), reached through the
HHDM. Descriptor writes are ordered before the doorbell with `dma_memory_barrier`. Never hand a stack buffer to a
device or to `virt_to_phys`: kernel stacks live outside the HHDM ([../kernel-hardening.md](../kernel/kernel-hardening.md#kernel-stacks-sec-7)).
`block_read` and `block_write` accept any kernel buffer, stack included, because they copy through the bounce buffer.

## Power (driver model hooks)
A system suspend (`/sys/power/state`) syncs the filesystems, then `block_io_suspend()` stops every disk's queue,
waits until it drained and flushes the disk, so no request is in flight when the drivers' `suspend` runs and none
starts until `block_io_resume()`. AHCI suspend stops every command
engine and masks the HBA interrupt; resume resets the HBA, spins the ports up, waits for the link and starts the engines
again on the kept command-list memory. NVMe suspend is a normal shutdown (`CC.SHN`), resume disables the controller and
rebuilds the admin and I/O queues as the command-timeout recovery does. `shutdown` hooks of both stop the controller
once the disks were flushed. ATA PIO and virtio-blk have no `resume` yet. Step 20 reads a sector from an AHCI and an NVMe
disk after the cycle.

## ATA PIO (`kernel/drivers/storage/ata/ata.c`)
Primary legacy IDE channel (ports 0x1F0/0x3F6), master and slave, 28-bit LBA, 512-byte sectors, at most 255
sectors per command. `ata_identify_parse` decodes IDENTIFY data (model, LBA28/LBA48 sector count, logical sector
size, serial number, NCQ depth from words 75/76) and is shared with AHCI. Requests run one at a time: `ata_submit`
does the PIO transfer and completes the request before it returns, with a sleeping lock for the channel that master
and slave share. On q35 there is no legacy IDE channel and the probe finds nothing.

## AHCI (`kernel/drivers/storage/ahci/`)
Files: `ahci.c` (probe, block callbacks, service thread, power), `ahci_command.c` (slots, completion, engine, internal
commands), `ahci_error.c` (error handling), `ahci_hotplug.c` (attach, detach, hot-plug), `ahci_sysfs.c` (SCSI host and
device entries), `ahci_port.h` (registers and port state).

1. Finds PCI class 01/06 interface 01, maps ABAR (BAR5), enables memory space and bus mastering.
2. BIOS/OS handoff when `CAP2.BOH` is set, then HBA reset (`GHC.HR`) and `GHC.AE`.
3. Every implemented port gets a SCSI host (`/sys/class/scsi_host/hostN`) and the hot-plug interrupts at once. A port
   with a link (`SSTS.DET = 3`) gets four pages of DMA memory, kept after an unplug: command list at 0, received FIS
   at 1024, 32 command tables of 256 bytes from 2048, one data page at 12288 (IDENTIFY, log pages, SMART data, TRIM
   ranges). The signature tells ATA (0x00000101) from ATAPI; only ATA disks are started. IDENTIFY gives model,
   serial number and NCQ depth; the disk sits under the SCSI device `/sys/block/sdX/device` (`<host>:0:0:0`).

**NCQ (H26).** With `CAP.SNCQ` and an NCQ depth of at least 2 (IDENTIFY word 76 bit 8, word 75), reads and writes are
`READ/WRITE FPDMA QUEUED` on up to 32 slots (the smaller of `CAP.NCS` and the drive's depth); the block tag is the slot
and the NCQ tag (count bits 7:3, sector count in the features field). `PxSACT` is set before `PxCI` (AHCI 1.3.1
section 5.6.4.1). The interrupt handler completes every slot whose `PxSACT` and `PxCI` bits cleared, in any order
(`[AHCI] port 1: NCQ commands completed out of order`). Flush, TRIM and pass-through commands are non-queued: a
request that needs the idle port waits in the port's FIFO and holds back the requests behind it until the queued ones
drained, so a flush still covers every write completed before it. `libata.force=[PORT[.DEVICE]:]noncq` (1-based ATA
port, like Linux) and writing 1 to `/sys/block/sdX/device/queue_depth` turn NCQ off (one READ/WRITE DMA EXT at a
time); writing the drive's depth turns it back on. Port lock: a spinlock taken with interrupts off for the slots, the
FIFO and the owner; the error lock (sleeping) for error handling, internal commands, attach and detach.

**Error handling** runs in the driver's service thread (an error interrupt) or in the waiter of a timed-out request,
like Linux `ata_eh`: stop the command list, complete the NCQ slots the device already finished, then find the failed
command. A device error is the `PxIS.TFES` interrupt, not `PxTFD.ERR`, which a later Set Device Bits FIS may have cleared. With NCQ commands out, `READ LOG EXT` page 10h names the failed tag and clears the device's error state (ACS-4
section 9.13); without NCQ it is the one non-queued command. When the log is unavailable (QEMU has none) or the device
stays busy, a COMRESET cancels everything. Then every interrupted command runs again alone, non-queued, in slot 0;
a media error (`UNC`) on the failed command or a third failure ends it with EIO. A timed-out slot gets the same
recovery. If the command list cannot be stopped, the port goes offline and its requests end with
`BLOCK_TRANSFER_DEVICE_STUCK`.

**Hot-plug (H27).** `PxIS.PCS` (COMINIT, a device appeared) and `PxIS.PRCS` (PhyRdy changed) raise a hot-plug event
for the service thread. It looks at the link: no link detaches the disk (`[AHCI] port 1: device unplugged, removing
sdb`): the port goes offline, the engine stops, every queued and issued request fails with EIO, and
`block_device_unregister` removes the disk, its partitions and their nodes. A link on an empty port attaches a new
disk. A link change on a port with a disk compares the serial number from a new IDENTIFY: the same drive stays, another
one replaces the old disk, so an old descriptor never reaches the new drive. `/sys/block/sdX/device/delete` and
`/sys/class/scsi_host/hostN/scan` (`- - -`) run the same detach and attach, as on Linux. QEMU cannot hot-plug `ide-hd`
on AHCI, so step 35 uses the sysfs path; the interrupt path needs a hot-swap bay.

Not yet: ATAPI (CD-ROM), port multipliers, aggressive link power management.

## NVMe (`kernel/drivers/storage/nvme/nvme.c`)
1. Finds PCI class 01/08 interface 02, maps BAR0.
2. Reset: clear `CC.EN`, wait for `CSTS.RDY = 0` (timeout from `CAP.TO`), program `AQA`/`ASQ`/`ACQ` with a 16-entry
   admin queue pair, set `CC` (enable, 64-byte SQ entries, 16-byte CQ entries, 4 KiB pages), wait for `RDY`.
3. Identify Controller (model, MDTS, namespace count, volatile write cache, Dataset Management), Set Features
   (Number of Queues), then one I/O queue pair per online CPU (H28), bounded by 16, the controller's grant and its
   MSI-X table: Create I/O Completion Queue and Create I/O Submission Queue for each, 32 entries (or `CAP.MQES` + 1),
   physically contiguous (`[NVMe] controller 0: 4 I/O queue pairs of 32 entries, one MSI-X vector per queue`).
4. Identify Namespace for each namespace up to 8: size and the active LBA format give sector count and size
   (`LBADS` outside 9..31 is rejected; the block layer then rejects any size other than 512 to 4096).
5. READ/WRITE use PRP1/PRP2; a transfer longer than two pages uses the command identifier's own 128-byte PRP list in
   the queue's PRP page. The transfer limit is the smaller of MDTS and 64 KiB.
6. Dataset Management (Deallocate) builds its one range in the command identifier's PRP list slot.

**Queues (H28).** CPU `n` submits on queue `n % count` (`request->hardware_queue`), so CPUs do not share a submission
lock: each queue has its own spinlock (interrupts off) for its tail, head, phase and command identifiers, a bitmap of
free identifiers, and `requests[identifier]`. With MSI-X, queue `n`'s completion queue interrupts on its own vector
(entry `n`, the admin queue keeps entry 0), routed to the local APIC of CPU `n - 1` (`pci_enable_msix_on_cpu`), so a
completion is handled on the CPU that submitted it; with MSI or INTx every queue shares the controller's vector. The
handler consumes entries while the phase bit matches, completes each request by identifier, flips the expected phase
when the head wraps (`[NVMe] controller 0: I/O queue 1 wrapped, entries: 32`) and moves the head doorbell once. The
namespaces' queue depths add up to at most `entries - 1`, so a queue never overflows. A controller reset first makes
new submitters wait on `reset_wait_queue`. Admin commands are serialized by a sleeping lock and use one Identify page.

## Disk health (H29)
Code: `kernel/vfs/block_device/block_passthrough.c` (the Linux ioctl ABI) and the drivers' `ata_command` and
`nvme_admin_command` callbacks (`kernel/block/passthrough.h`). Only commands that read are allowed, so `smartctl` and
`nvme smart-log` work and nothing can change the drive:

- **SATA** (`/dev/sdX`, like libata's SCSI translation): `SG_GET_VERSION_NUM`, `SG_IO` (v3 header, data from the
  device or none) with TEST UNIT READY, INQUIRY (vendor `ATA`, the model as product), READ CAPACITY (10) and (16), and
  ATA PASS-THROUGH (12) and (16) (SAT-5; PIO data-in or non-data). The ATA commands allowed are IDENTIFY DEVICE,
  CHECK POWER MODE, READ LOG EXT and SMART READ DATA, READ THRESHOLDS, READ LOG and RETURN STATUS; anything else ends in
  CHECK CONDITION, ILLEGAL REQUEST. With `CK_COND` or an error the result registers come back in an ATA Status Return
  sense descriptor (`SMART RETURN STATUS` answers in LBA mid/high). `HDIO_DRIVE_CMD` runs the same subset
  (`EPERM` for others). Both need `CAP_SYS_RAWIO` (and `HDIO_DRIVE_CMD` `CAP_SYS_ADMIN`), as on Linux. AHCI runs each
  command alone on the drained port.
- **NVMe** (`/dev/nvmeXnY`): `NVME_IOCTL_ID` and `NVME_IOCTL_ADMIN_CMD` with Identify (Controller and Namespace for
  anyone, like Linux), Get Log Page and Get Features (`CAP_SYS_ADMIN`), at most 4 KiB of data; other opcodes get
  `EPERM`. The ioctl returns the NVMe status field and stores completion dword 0 in `result`.
- The other ioctls on the other disk type return `ENOTTY`, so tools pick the right path.

Step 33 checks SMART data and thresholds (QEMU's temperature attribute 190), the status descriptor, HDIO, the NVMe
health log before and after a critical warning set over QMP, and the refused writes.

## virtio-blk (`kernel/drivers/storage/virtio/virtio_block.c`)
Matches 1AF4:1042 (modern) and 1AF4:1001 (transitional, as on QEMU's q35 root bus) and uses only the modern
transport: walks the vendor-specific capabilities (`pci_find_capability(..., PCI_CAPABILITY_VENDOR, ...)`) and maps
the common, notify and device configuration regions. Negotiates `VIRTIO_F_VERSION_1` (plus `VIRTIO_BLK_F_RO` when
offered, which makes the disk read-only), sets up queue 0 with up to 16 entries in one page and reads the capacity
from the device configuration. Each request is a three-descriptor chain: header, data, status byte. A flush
(`VIRTIO_BLK_F_FLUSH`, negotiated when offered) has no data descriptor. A discard (`VIRTIO_BLK_F_DISCARD`) is header,
one 16-byte segment, status; the segment sits in the request page after the status byte. Requests run one at a time:
`virtio_block_submit` completes the request before it returns.

The transport (capability walk, status handshake, split virtqueue) lives in `kernel/hal/bus/virtio.c`, shared with virtio-net,
virtio-snd and virtio-gpu.
