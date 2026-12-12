# Storage drivers

Phase H3. Code: `kernel/block/`, `hal/storage/`. Status matrix: [../hardware.md](../hardware.md).

## Block device layer (`kernel/block/block.c`)
Every disk driver fills a `block_device_t` (name, driver name, sector size, sector count, read/write callbacks,
optional `maximum_sectors_per_transfer`) and calls `block_device_register`. The layer:

- keeps up to 16 devices and finds them by name (`block_device_find`), which also rejects duplicate names;
- names disks like Linux: `sda`, `sdb` (ATA, AHCI and USB mass storage), `nvme0n1` (NVMe controller 0, namespace 1),
  `vda` (virtio-blk).
  `block_device_name_with_letter` picks the first free letter;
- `block_read` / `block_write` take any kernel buffer. They check the range, split the request into chunks and copy
  through one 64 KiB DMA bounce buffer, so driver callbacks always get a physically contiguous, page-aligned buffer;
- runs a self-test at registration: reads sector 0 and prints its leading printable text
  (`[NVMe] sector 0: OCARINA-TEST-DISK-nvme`). Only when sector 0 starts with `OCARINA-TEST-DISK-` (the `make test`
  disks) it also writes a pattern to sector 1 and reads it back (`sector 1 write verified`). Real disks never get written.

- serializes all I/O on the shared bounce buffer with a sleeping lock (a wait queue plus a busy flag), because
  drivers sleep mid-transfer;
- `block_device_unregister` (USB hot-unplug) takes that lock, so the request in flight finishes first, then zeroes
  the slot. Later I/O on the zeroed slot fails (it has no callbacks), and `block_device_register` reuses free slots.

Not yet: `/dev/sdX` nodes in devfs, partitions (MBR/GPT), per-device request queues (one bounce buffer serializes
every disk), unmounting a file system whose disk was unplugged. File data is cached above this layer by the page cache
([../memory.md](../memory.md#user-memory-copy-on-write-and-the-page-cache)).

## Interrupts (S7)
AHCI, NVMe and virtio-blk get their interrupt from `pci_attach_interrupt` or `virtio_transport_attach_interrupt`
([platform.md](platform.md#msi-and-msi-x-for-drivers)). Each driver has one place that waits for a completion
(`ahci_issue`, `nvme_execute`, `virtio_block_request`). It submits the command, then sleeps on the controller's wait
queue with the command timeout as the deadline. The interrupt handler acknowledges the device (AHCI `IS`/`PxIS`
collected per port, NVMe masks vector 0 through `INTMS` when it is not on MSI-X, virtio reads nothing on MSI-X and the
ISR register on INTx) and wakes the queue. Without any interrupt (`PCI_INTERRUPT_NONE`) the waiter re-checks once per
tick instead.

Slow state changes that raise no interrupt (controller reset, port spin-up, BIOS handoff) use `SLEEP_UNTIL` from
`hal/cpu/poll.h`, which sleeps one tick between checks. `POLL_UNTIL` (port 0x80 delays, about 1 µs each) is left only
for short register handshakes and for code that runs before the scheduler.

DMA memory comes from `dma_allocate` (`kernel/mm/dma.c`): zeroed, physically contiguous pages reached through the
HHDM. Descriptor writes are ordered before the doorbell with `dma_memory_barrier`.

## ATA PIO (`hal/storage/ata.c`)
Primary legacy IDE channel (ports 0x1F0/0x3F6), master and slave, 28-bit LBA, 512-byte sectors, at most 255
sectors per command. `ata_identify_parse` decodes IDENTIFY data (model, LBA28/LBA48 sector count, logical sector
size) and is shared with AHCI. On q35 there is no legacy IDE channel and the probe finds nothing.

## AHCI (`hal/storage/ahci.c`)
1. Finds PCI class 01/06 interface 01, maps ABAR (BAR5), enables memory space and bus mastering.
2. BIOS/OS handoff when `CAP2.BOH` is set, then HBA reset (`GHC.HR`) and `GHC.AE`.
3. For each implemented port: spin up and power on, wait for `SSTS.DET = 3`, stop the port, point `PxCLB`/`PxFB`
   at one page (command list at 0, received FIS at 1024, one command table at 2048, IDENTIFY buffer at 3072),
   enable FIS receive. The signature then tells ATA (0x00000101) from ATAPI; only ATA disks are started.
4. Commands use slot 0 and one PRDT entry: IDENTIFY, READ DMA EXT, WRITE DMA EXT (48-bit LBA).

Not yet: ATAPI (CD-ROM), NCQ, multiple slots, port multipliers, hot plug, 32-bit-only HBAs with DMA above 4 GiB.

## NVMe (`hal/storage/nvme.c`)
1. Finds PCI class 01/08 interface 02, maps BAR0.
2. Reset: clear `CC.EN`, wait for `CSTS.RDY = 0` (timeout from `CAP.TO`), program `AQA`/`ASQ`/`ACQ` with a 16-entry
   admin queue pair, set `CC` (enable, 64-byte SQ entries, 16-byte CQ entries, 4 KiB pages), wait for `RDY`.
3. Identify Controller (model, MDTS, namespace count), then Create I/O Completion Queue and Create I/O Submission
   Queue (queue 1, 16 entries, physically contiguous).
4. Identify Namespace for each namespace up to 8: size and the active LBA format give sector count and size.
5. READ/WRITE use PRP1/PRP2; a transfer longer than two pages uses the controller's PRP list page. The transfer
   limit is the smaller of MDTS and one PRP list page.

Completion: the I/O completion queue is created with interrupts enabled on vector 0. The waiter checks the phase bit
of the next completion entry after each wake-up, then advances the CQ head doorbell.

## virtio-blk (`hal/storage/virtio_block.c`)
Matches 1AF4:1042 (modern) and 1AF4:1001 (transitional, as on QEMU's q35 root bus) and uses only the modern
transport: walks the vendor-specific capabilities (`pci_find_capability(..., PCI_CAPABILITY_VENDOR, ...)`) and maps
the common, notify and device configuration regions. Negotiates `VIRTIO_F_VERSION_1` (plus `VIRTIO_BLK_F_RO` when
offered, which drops the write callback), sets up queue 0 with up to 16 entries in one page and reads the capacity
from the device configuration. Each request is a three-descriptor chain: header, data, status byte.

The transport (capability walk, status handshake, split virtqueue) lives in `hal/bus/virtio.c`, shared with virtio-net.
`hal/display/virtio_gpu.c` still has its own copy (with a legacy fallback) and should move onto it too.
