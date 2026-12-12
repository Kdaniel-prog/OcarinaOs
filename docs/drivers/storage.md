# Storage drivers

Phase H3. Code: `kernel/block/`, `hal/storage/`. Status matrix: [../hardware.md](../hardware.md).

## Block device layer (`kernel/block/block.c`)
Every disk driver fills a `block_device_t` (name, driver name, sector size, sector count, read/write callbacks,
optional `maximum_sectors_per_transfer`) and calls `block_device_register`. The layer:

- keeps up to 16 devices and finds them by name (`block_device_find`), which also rejects duplicate names;
- names disks like Linux: `sda`, `sdb` (ATA and AHCI), `nvme0n1` (NVMe controller 0, namespace 1), `vda` (virtio-blk).
  `block_device_name_with_letter` picks the first free letter;
- `block_read` / `block_write` take any kernel buffer. They check the range, split the request into chunks and copy
  through one 64 KiB DMA bounce buffer, so driver callbacks always get a physically contiguous, page-aligned buffer;
- runs a self-test at registration: reads sector 0 and prints its leading printable text
  (`[NVMe] sector 0: OCARINA-TEST-DISK-nvme`). Only when sector 0 starts with `OCARINA-TEST-DISK-` (the `make test`
  disks) it also writes a pattern to sector 1 and reads it back (`sector 1 write verified`). Real disks never get written.

Not yet: `/dev/sdX` nodes in devfs, partitions (MBR/GPT), a page cache, locking. The bounce buffer is shared, so
block I/O must stay single-threaded until wait queues and spinlocks exist (phase H1).

## Polling instead of interrupts
There is no interrupt infrastructure for PCI devices yet (MSI/MSI-X comes with phase H1). Every driver submits one
command and polls its completion with `POLL_UNTIL(condition, timeout)` from `hal/cpu/poll.h`. The delay unit is a
write to port 0x80, about 1 µs on real chipsets and shorter under QEMU TCG, so timeouts are generous upper bounds.
Each driver has exactly one place that waits for a completion (`ahci_issue`, `nvme_execute`, `virtio_block_request`),
so moving to MSI means replacing that wait with a wait queue woken by the interrupt handler. Device interrupts are
masked or not enabled: AHCI `GHC.IE` and `PxIE` are 0, NVMe queues are created without `IEN` and `INTMS` masks
everything, virtio sets `VIRTQ_AVAIL_F_NO_INTERRUPT` and no MSI-X vector.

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

Completion: the driver polls the phase bit of the next completion entry, then advances the CQ head doorbell.

## virtio-blk (`hal/storage/virtio_block.c`)
Matches 1AF4:1042 (modern) and 1AF4:1001 (transitional, as on QEMU's q35 root bus) and uses only the modern
transport: walks the vendor-specific capabilities (`pci_find_capability(..., PCI_CAPABILITY_VENDOR, ...)`) and maps
the common, notify and device configuration regions. Negotiates `VIRTIO_F_VERSION_1` (plus `VIRTIO_BLK_F_RO` when
offered, which drops the write callback), sets up queue 0 with up to 16 entries in one page and reads the capacity
from the device configuration. Each request is a three-descriptor chain: header, data, status byte.

The transport (capability walk, status handshake, split virtqueue) lives in `hal/bus/virtio.c`, shared with virtio-net.
`hal/display/virtio_gpu.c` still has its own copy (with a legacy fallback) and should move onto it too.
