/* kernel/drivers/storage/ahci/ahci_sysfs.c — SCSI hosts and devices of AHCI ports: scan, delete and queue_depth, as libata has them (see docs/drivers/storage.md). */
#include "ahci_port.h"
#include "compatibility/linux/linux_uapi.h"
#include "lib/memory.h"
#include "lib/text/text.h"
#include "mm/heap/heap.h"
#include "hal/platform/serial.h"
#include <stddef.h>

static ahci_port_t *ahci_port_of_host(void *object) { return (ahci_port_t *)((char *)object - offsetof(ahci_port_t, host_device)); }

/* Linux scsi_scan: "- - -" or "<channel> <id> <lun>"; a SATA port has one device, so any of them scans it. */
static int ahci_host_scan_store(void *object, const char *buffer, uint64_t length) {
    if (!length) return -EINVAL;
    (void)buffer;
    ahci_event_raise(ahci_port_of_host(object), AHCI_EVENT_SCAN);
    return 0;
}

static int ahci_scsi_delete_store(void *object, const char *buffer, uint64_t length) {
    (void)buffer;
    (void)length;
    ahci_event_raise(((ahci_scsi_device_t *)object)->port, AHCI_EVENT_DELETE);
    return 0;
}

static int ahci_queue_depth_show(void *object, text_t *text) {
    return text_append_decimal_line(text, ((ahci_scsi_device_t *)object)->port->queue_limit);
}

/* libata: a depth of 1 turns NCQ off, up to the drive's depth turns it back on. */
static int ahci_queue_depth_store(void *object, const char *buffer, uint64_t length) {
    ahci_port_t *port = ((ahci_scsi_device_t *)object)->port;
    uint64_t depth;
    uint32_t maximum = port->ncq_depth ? port->ncq_depth : 1;
    if (!text_parse_decimal(buffer, length, &depth) || depth < 1 || depth > maximum) return -EINVAL;
    uint64_t flags = spinlock_acquire_save(&port->lock);
    port->queue_limit = (uint32_t)depth;
    ahci_port_dispatch(port);
    spinlock_release_restore(&port->lock, flags);
    return 0;
}

static const device_attribute_t ahci_scan_attribute = { "scan", SYSFS_WRITE_ONLY, NULL, ahci_host_scan_store };
static const device_attribute_t ahci_delete_attribute = { "delete", SYSFS_WRITE_ONLY, NULL, ahci_scsi_delete_store };
static const device_attribute_t ahci_queue_depth_attribute = { "queue_depth", SYSFS_READ_WRITE, ahci_queue_depth_show, ahci_queue_depth_store };
static const device_attribute_t *const ahci_host_attributes[] = { &ahci_scan_attribute, NULL };
static const device_attribute_t *const ahci_scsi_device_attributes[] = { &ahci_delete_attribute, &ahci_queue_depth_attribute, NULL };
static const device_class_t scsi_host_class = { .name = "scsi_host" };

static void ahci_scsi_device_release(device_t *device) { kfree(device); }

ahci_scsi_device_t *ahci_scsi_device_add(ahci_port_t *port) {
    ahci_scsi_device_t *scsi = kmalloc(sizeof(*scsi));
    if (!scsi) return NULL;
    memory_zero(scsi, sizeof(*scsi));
    scsi->port = port;
    text_t name = TEXT_INITIALIZER(scsi->device.name);
    text_append_decimal(&name, port->host_number);
    text_append(&name, ":0:0:0");
    scsi->device.parent = &port->host_device;
    scsi->device.type_name = "scsi_device";
    scsi->device.attributes = ahci_scsi_device_attributes;
    scsi->device.release = ahci_scsi_device_release;
    if (!device_add(&scsi->device)) serial_puts("[AHCI] SCSI device sysfs entries not created\n");
    port->scsi_device = scsi;
    return scsi;
}

void ahci_host_add(ahci_port_t *port) {
    text_t name = TEXT_INITIALIZER(port->host_device.name);
    text_append(&name, "host");
    text_append_decimal(&name, port->host_number);
    port->host_device.parent = port->controller->model_device;
    port->host_device.class = &scsi_host_class;
    port->host_device.type_name = "scsi_host";
    port->host_device.attributes = ahci_host_attributes;
    if (!device_add(&port->host_device)) serial_puts("[AHCI] SCSI host sysfs entries not created\n");
}
