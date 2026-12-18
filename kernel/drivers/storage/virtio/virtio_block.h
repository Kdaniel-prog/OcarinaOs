/* kernel/drivers/storage/virtio/virtio_block.h — virtio-blk driver over the modern virtio-pci transport. */
#pragma once

/* Initializes every virtio-blk device and registers it as a block device ("vda", "vdb", ...). */
void virtio_block_initialize(void);
