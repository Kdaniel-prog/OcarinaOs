/* kernel/driver_compatibility/linux/kernel_bridge.h — the only door from the Linux shim into OcarinaOs kernel services (see docs/drivers/linux-driver-compatibility.md). */
#pragma once

/* Plain C types only: Linux's <linux/types.h> and the kernel's <stdint.h> disagree on what uint64_t is. */

typedef struct {
    unsigned char bus;
    unsigned char device;
    unsigned char function;
} linux_compatibility_pci_location_t;

typedef struct {
    unsigned long address;
    unsigned long size;
    int           is_io_space;
    int           is_64_bit;
} linux_compatibility_pci_bar_t;

/* Small objects come from the kernel heap, large ones are PMM blocks that remember their length. */
void         *linux_compatibility_heap_allocate(unsigned long size);
void          linux_compatibility_heap_free(void *address);
void         *linux_compatibility_block_allocate(unsigned long page_count);
unsigned long linux_compatibility_block_pages(const void *address);
void          linux_compatibility_block_free(void *address);
/* Page-API frames (struct page owned by the Linux refcount): a block below address_limit, NULL when none is free; free returns the block length, 0 for other memory. */
void         *linux_compatibility_frames_allocate(unsigned long page_count, unsigned long long address_limit);
unsigned long linux_compatibility_frames_free(void *address);
void          linux_compatibility_frames_split(void *address);
void          linux_compatibility_memory_pages(unsigned long *total_pages, unsigned long *free_pages);
/* System reclaim calls linux_compatibility_shrink (shim, memory/shrinker.c) from now on. */
void          linux_compatibility_reclaim_register(void);
unsigned long linux_compatibility_shrink(unsigned long target);
/* Block, frame and DMA allocations also map the vmemmap pages that cover them; the array reserves its virtual range at boot. */
unsigned long linux_compatibility_vmemmap_base(void);
unsigned long linux_compatibility_vmemmap_backing_pages(void);
/* The initcalls are done (or never ran): linux_compatibility_wait_for_drivers returns. */
void          linux_compatibility_drivers_ready(void);
/* Pages currently owned by the Linux page API (boot self-test leak check). */
unsigned long linux_compatibility_frame_pages(void);
void          linux_compatibility_pages_free(void *address, unsigned long page_count);
/* Zeroed coherent DMA pages whose last byte lies at or below address_limit (the device mask); NULL when none are free. */
void         *linux_compatibility_dma_pages_allocate(unsigned long page_count, unsigned long long address_limit);
unsigned long linux_compatibility_direct_map_offset(void);
unsigned long linux_compatibility_kernel_physical_base(void);
/* Shim pages mapped with memory_type's PTE bits (_PAGE_CACHE_MASK of a pgprot; 0 = write-back). */
void         *linux_compatibility_map_frames(const unsigned long *frames, unsigned int count, unsigned long memory_type);
unsigned long linux_compatibility_mapped_frame(const void *address);
/* Uncached, or write-combining when write_combining != 0; NULL when the window or memory is exhausted. */
void         *linux_compatibility_map_mmio(unsigned long physical_address, unsigned long size, int write_combining);
void          linux_compatibility_unmap_mmio(volatile void *address);

/* Text for the kernel log at a Linux LOGLEVEL_*; a line takes the level of its first part (KERN_CONT). */
void          linux_compatibility_log_write(unsigned int level, const char *text);
/* Linux panic() and BUG(): the OcarinaOs kernel panic with registers and a call trace. */
void          linux_compatibility_panic(const char *reason) __attribute__((noreturn));
void          linux_compatibility_delay_microseconds(unsigned long microseconds);
unsigned long linux_compatibility_monotonic_nanoseconds(void);
void          linux_compatibility_random_bytes(void *buffer, unsigned long length);
void          linux_compatibility_random_add_hardware(const void *data, unsigned long length);
long          linux_compatibility_realtime_offset_nanoseconds(void);

/* Starts a kernel thread that runs linux_compatibility_task_main(task) (scheduling.c); NULL when out of memory. */
void         *linux_compatibility_thread_start(void *task);
void         *linux_compatibility_thread_current(void);
/* The Linux task the calling thread runs as, NULL for a kernel thread that never entered Linux code. */
void         *linux_compatibility_thread_task(void);
void          linux_compatibility_thread_set_task(void *task);
/* Sleeps until woken or until monotonic nanosecond wake_time (0 = none); callers drop the Linux lock first, so other Linux code runs. */
void          linux_compatibility_thread_block(unsigned long long wake_time);
void          linux_compatibility_thread_wake(void *thread);
void          linux_compatibility_thread_yield(void);
/* The Linux lock: held by every thread while it runs Linux code, dropped while it sleeps (docs/drivers/linux-driver-compatibility.md). */
void          linux_compatibility_lock_acquire(void);
void          linux_compatibility_lock_release(void);
/* Takes the Linux lock only if no thread holds it; 1 when taken. */
int           linux_compatibility_lock_try_acquire(void);
int           linux_compatibility_lock_held(void);
/* Nice value -20..19 of a thread (EEVDF weight; there are no real-time classes). */
void          linux_compatibility_thread_set_nice(void *thread, int nice);

int           linux_compatibility_pci_device_count(void);
void          linux_compatibility_pci_location(int index, linux_compatibility_pci_location_t *location);
unsigned int  linux_compatibility_pci_read32(int index, unsigned char offset);
unsigned short linux_compatibility_pci_read16(int index, unsigned char offset);
unsigned char linux_compatibility_pci_read8(int index, unsigned char offset);
void          linux_compatibility_pci_write32(int index, unsigned char offset, unsigned int value);
void          linux_compatibility_pci_write16(int index, unsigned char offset, unsigned short value);
int           linux_compatibility_pci_bar(int index, int bar_index, linux_compatibility_pci_bar_t *bar);
/* ocarina.drm=linux without nomodeset: GPUs go to Linux's DRM drivers instead of kernel/drm. */
int           linux_compatibility_graphics_enabled(void);
/* The laptop lid: 1 open, 0 closed, -ENODEV without one (GPU drivers drop a closed panel from their outputs). */
int           linux_compatibility_lid_state(void);
/* A Linux interrupt number's origin: a device's INTx line or one of its MSI/MSI-X vectors. */
#define LINUX_COMPATIBILITY_INTX (-1)
#define LINUX_COMPATIBILITY_MESSAGE_VECTORS_MAXIMUM 32   /* per device; the IDT has about 190 dynamic vectors for everyone */
typedef struct {
    int device_index;
    int vector_number;   /* LINUX_COMPATIBILITY_INTX, or the vector's number among the device's message vectors */
} linux_compatibility_interrupt_source_t;
/* signal(context) runs in interrupt context; INTx stays masked at the device until the shim calls unmask. */
int           linux_compatibility_pci_interrupt_attach(const linux_compatibility_interrupt_source_t *source,
                                                       void (*signal)(void *context), void *context);
void          linux_compatibility_pci_interrupt_detach(const linux_compatibility_interrupt_source_t *source);
void          linux_compatibility_pci_interrupt_unmask(const linux_compatibility_interrupt_source_t *source);
/* MSI-X entries 0..count-1, or one MSI vector when msix is 0; 1 on success, 0 when the device or the IDT cannot. */
int           linux_compatibility_pci_message_vectors_enable(int index, int count, int msix);
void          linux_compatibility_pci_message_vectors_disable(int index);
int           linux_compatibility_pci_message_vector_count(int index);
int           linux_compatibility_pci_msix_table_size(int index);

long          linux_compatibility_firmware_size(const char *path);
int           linux_compatibility_firmware_read(const char *path, void *buffer, unsigned long size);

/* Descriptors of Linux files (get_unused_fd_flags, fd_install, fget); install consumes one Linux file reference. */
int           linux_compatibility_descriptor_reserve(int close_on_exec);
void          linux_compatibility_descriptor_unreserve(int descriptor);
void          linux_compatibility_descriptor_install(int descriptor, void *linux_file, unsigned int status_flags);
void         *linux_compatibility_descriptor_file(int descriptor);
/* One Linux device attribute as a sysfs file; reads and writes run its show and store (docs: "Device attributes in sysfs"). */
typedef struct {
    const char  *name;
    unsigned int mode;        /* after the group's is_visible */
    void        *attribute;   /* the Linux struct device_attribute */
} linux_compatibility_attribute_t;
/* devtmpfs and sysfs for one Linux device (docs: "Files and device nodes"). */
typedef struct {
    const char  *path;         /* below /dev: "dri/card0"; NULL = no node (a class device such as a backlight) */
    const char  *name;         /* its sysfs name: "card0", "intel_backlight" */
    const char  *class_name;   /* its Linux class ("drm") for /sys/class and /sys/dev/char, NULL = none */
    unsigned int major, minor;
    int          pci_index;    /* the PCI function it sits on, its sysfs parent; -1 = none */
    int          kernel_locked;   /* its file calls take the kernel lock (uhid's reports reach native evdev) */
    int          native_backlight;   /* a GPU driver's own panel backlight: the ACPI video backlight steps aside */
    void        *device;       /* the Linux struct device the attributes' show and store receive */
    const linux_compatibility_attribute_t *attributes;   /* copied by the bridge */
    unsigned int attribute_count;
} linux_compatibility_device_node_t;
/* The node's handle for linux_compatibility_device_node_remove, NULL when neither the node nor its sysfs entry could be made. */
void         *linux_compatibility_device_node_create(const linux_compatibility_device_node_t *node);
void          linux_compatibility_device_node_remove(void *handle);
/* A file's text read at offset 0 and a write of text, for the backlight self-test; byte count or -errno. */
long          linux_compatibility_sysfs_read(const char *path, char *buffer, unsigned long size);
long          linux_compatibility_sysfs_write(const char *path, const char *text, unsigned long length);
/* Implemented by the shim (device/attribute.c): show writes at most size bytes; both return a byte count or -errno. */
long          linux_compatibility_attribute_show(void *device, void *attribute, char *buffer, unsigned long size);
long          linux_compatibility_attribute_store(void *device, void *attribute, const char *buffer, unsigned long length);
/* Implemented by the shim (file.c, mapping.c), called by the bridge; files are struct file pointers. */
int           linux_compatibility_character_open(unsigned int major, unsigned int minor, unsigned int flags, void **opened);
unsigned int  linux_compatibility_file_poll(void *file);
long          linux_compatibility_file_ioctl(void *file, unsigned int request, unsigned long argument);
long          linux_compatibility_file_read(void *file, void *buffer, unsigned long length, int nonblocking);
long          linux_compatibility_file_write(void *file, const void *buffer, unsigned long length, int nonblocking);
void          linux_compatibility_file_get(void *file);
void          linux_compatibility_file_put(void *file);
/* The slot the bridge keeps the poll queue of the file's descriptors in; the queue lives in the bridge's object of the file. */
void        **linux_compatibility_file_poll_queue(void *file);
/* The driver's mmap of length bytes at offset; the mapping gives the physical address of each page, 0 when none. */
int           linux_compatibility_file_mmap(void *file, unsigned long offset, unsigned long length, void **mapping);
unsigned long linux_compatibility_mapping_page(void *mapping, unsigned long page_index);
void          linux_compatibility_mapping_close(void *mapping);

/* Ethernet-framed Linux netdevs (Wi-Fi stations) become OcarinaOs network interfaces in kernel/net, named as the netdev. */
void         *linux_compatibility_network_register(const unsigned char *mac_address, void *netdev, const char *name);
/* The interface's ifindex; kernel and shim interfaces share one index space. */
int           linux_compatibility_network_index(const void *interface);
/* An ifindex for a netdev that is no kernel/net interface (a radiotap monitor); -1 when exhausted. */
int           linux_compatibility_network_index_allocate(void);
/* The netdev opened (1) or closed (0). */
void          linux_compatibility_network_set_administrative(void *interface, int up);
void          linux_compatibility_network_unregister(void *interface);
/* A netdev's carrier or up state changed: the network thread re-reads the link. */
void          linux_compatibility_network_link_changed(void);
void          linux_compatibility_network_receive(void *interface, const void *frame, unsigned int length);
/* Implemented by the shim (netdevice.c), called by the bridge. */
int           linux_compatibility_network_transmit(void *netdev, const void *frame, unsigned int length);
int           linux_compatibility_network_link_up(void *netdev);
/* dev_open (up = 1) or dev_close on the netdev with this ifindex; 0 or a negative errno. May sleep. */
int           linux_compatibility_network_open(int interface_index, int up);

/* Generic netlink families of the shim, listed by nlctrl and reached from NETLINK_GENERIC sockets. */
typedef struct {
    unsigned int command;
    unsigned int flags;   /* GENL_* operation flags plus GENL_CMD_CAP_DO, _DUMP and _HASPOL */
} linux_compatibility_generic_operation_t;

typedef struct {
    const char                                    *name;
    unsigned int                                   version;
    unsigned int                                   header_size;
    unsigned int                                   maximum_attribute;
    const linux_compatibility_generic_operation_t *operations;
    unsigned int                                   operation_count;
    const char *const                             *group_names;
    unsigned int                                   group_count;
    void                                          *family;        /* the shim's cookie, handed back with every request */
    unsigned int                                   id;            /* set by linux_compatibility_generic_register */
    unsigned int                                   first_group;   /* set by linux_compatibility_generic_register */
    void                                          *registration;  /* the kernel registry's entry */
} linux_compatibility_generic_family_t;

/* One request from a NETLINK_GENERIC socket: a complete netlink message with its genlmsghdr. */
typedef struct {
    const void   *message;
    unsigned int  length;
    unsigned int  port_id;
    int           privileged;   /* CAP_NET_ADMIN */
} linux_compatibility_netlink_request_t;

/* The description must stay valid until unregistered; 0 or a negative errno. */
int           linux_compatibility_generic_register(linux_compatibility_generic_family_t *family);
void          linux_compatibility_generic_unregister(linux_compatibility_generic_family_t *family);
/* 0, -ECONNREFUSED (no such socket) or -EAGAIN (its receive buffer is full). */
int           linux_compatibility_netlink_unicast(unsigned int port_id, const void *data, unsigned int length);
/* Returns how many sockets got the message. */
int           linux_compatibility_netlink_broadcast(unsigned int group, unsigned int excluded_port, const void *data,
                                                    unsigned int length);
/* Runs the dump as the reader drains its socket (linux_compatibility_generic_dump_next, then _finish); 0, -EBUSY or -ECONNREFUSED. */
int           linux_compatibility_netlink_dump_start(unsigned int port_id, void *dump);
/* Implemented by the shim (netlink.c), called by the bridge. */
int           linux_compatibility_generic_receive(void *family, const linux_compatibility_netlink_request_t *request);
/* Produces the next part; returns > 0 while more follows. */
int           linux_compatibility_generic_dump_next(void *dump);
void          linux_compatibility_generic_dump_finish(void *dump);
/* NETLINK_URELEASE: a bound NETLINK_GENERIC socket closed. */
void          linux_compatibility_netlink_released(unsigned int port_id);
