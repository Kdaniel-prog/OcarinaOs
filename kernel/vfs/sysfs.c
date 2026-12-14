/* kernel/vfs/sysfs.c — /sys as a ramfs tree with Linux paths and attribute formats. See docs/filesystems.md (sysfs). */
#include "sysfs.h"
#include "ramfs.h"
#include "mm/heap.h"
#include <stddef.h>

#define SYSFS_ATTRIBUTE_SIZE        256
#define SYSFS_FILE_PERMISSIONS      0444
#define PCI_ROOT_DIRECTORY          "pci0000:00"
#define PCI_DOMAIN                  0
#define PCI_SUBSYSTEM_VENDOR_OFFSET 0x2C
#define PCI_SUBSYSTEM_ID_OFFSET     0x2E
#define HEX_DIGITS_BYTE             2
#define HEX_DIGITS_WORD             4
#define HEX_DIGITS_CLASS            6
#define HEX_DIGITS_ID               8
#define DECIMAL_BASE                10
#define HEX_BASE                    16
#define BITS_PER_HEX_DIGIT          4

static vnode_t *sys_root;

/* Bounded text builder for attribute contents and paths; output is cut at the capacity. */
typedef struct {
    char    *buffer;
    uint32_t length;
    uint32_t capacity;
} text_t;

static void text_append(text_t *text, const char *string) {
    while (*string && text->length + 1 < text->capacity) text->buffer[text->length++] = *string++;
    text->buffer[text->length] = '\0';
}

static void text_append_hex(text_t *text, uint64_t value, int digits, int uppercase) {
    const char *alphabet = uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
    char digits_text[HEX_BASE + 1];
    for (int digit = 0; digit < digits; digit++)
        digits_text[digit] = alphabet[(value >> ((digits - 1 - digit) * BITS_PER_HEX_DIGIT)) & (HEX_BASE - 1)];
    digits_text[digits] = '\0';
    text_append(text, digits_text);
}

/* "%x" without leading zeros, as Linux's PCI_CLASS uevent line prints it. */
static void text_append_hex_short(text_t *text, uint64_t value) {
    int digits = 1;
    while (digits < HEX_BASE && (value >> (digits * BITS_PER_HEX_DIGIT))) digits++;
    text_append_hex(text, value, digits, 1);
}

static void text_append_decimal(text_t *text, uint64_t value) {
    char reversed[DECIMAL_BASE * 2];
    int count = 0;
    do { reversed[count++] = (char)('0' + value % DECIMAL_BASE); value /= DECIMAL_BASE; } while (value);
    char digits_text[DECIMAL_BASE * 2 + 1];
    for (int index = 0; index < count; index++) digits_text[index] = reversed[count - 1 - index];
    digits_text[count] = '\0';
    text_append(text, digits_text);
}

static uint32_t string_length(const char *string) {
    uint32_t length = 0;
    while (string[length]) length++;
    return length;
}

static vnode_t *directory_ensure(vnode_t *parent, const char *name) {
    if (!parent) return NULL;
    vnode_t *existing = ramfs_child(parent, name);
    return existing ? existing : ramfs_mkdir(parent, name);
}

static int attribute_add(vnode_t *directory, const char *name, const char *contents) {
    vnode_t *file = ramfs_create_file(directory, name, contents, string_length(contents));
    if (!file) return 0;
    file->permissions = SYSFS_FILE_PERMISSIONS;
    return 1;
}

/* Attribute holding "0x" + value in lowercase hex and a newline, like the PCI vendor/device files. */
static int hex_attribute_add(vnode_t *directory, const char *name, uint64_t value, int digits) {
    char buffer[SYSFS_ATTRIBUTE_SIZE];
    text_t text = { buffer, 0, sizeof(buffer) };
    text_append(&text, "0x");
    text_append_hex(&text, value, digits, 0);
    text_append(&text, "\n");
    return attribute_add(directory, name, buffer);
}

static int link_add(vnode_t *directory, const char *name, const char *target) {
    return directory && ramfs_create_symlink(directory, name, target) == 0;
}

static vnode_t *bus_directory(const char *bus_name, const char *child_name) {
    return directory_ensure(directory_ensure(directory_ensure(sys_root, "bus"), bus_name), child_name);
}

static void path_join(char *destination, const char *base, const char *name) {
    text_t text = { destination, 0, SYSFS_PATH_MAX };
    text_append(&text, base);
    text_append(&text, "/");
    text_append(&text, name);
}

/* Links <device>/subsystem to /sys/bus/<bus>, <device>/driver to its driver and lists the device on the bus. */
static int bus_links_add(const sysfs_device_t *device, const char *device_name, const char *bus_name, const char *driver_name) {
    char path[SYSFS_PATH_MAX];
    path_join(path, "/sys/bus", bus_name);
    if (!link_add(device->directory, "subsystem", path)) return 0;
    vnode_t *drivers = bus_directory(bus_name, "drivers");
    if (!directory_ensure(drivers, driver_name)) return 0;
    char driver_path[SYSFS_PATH_MAX];
    path_join(driver_path, path, "drivers");
    path_join(path, driver_path, driver_name);
    return link_add(device->directory, "driver", path) && link_add(bus_directory(bus_name, "devices"), device_name, device->path);
}

void sysfs_initialize(vnode_t *sys_directory) {
    sys_root = sys_directory;
    directory_ensure(directory_ensure(sys_root, "devices"), PCI_ROOT_DIRECTORY);
    directory_ensure(directory_ensure(sys_root, "dev"), "char");
    directory_ensure(sys_root, "class");
}

static void pci_slot_name(const pci_device_t *device, char *name, uint32_t capacity) {
    text_t text = { name, 0, capacity };
    text_append_hex(&text, PCI_DOMAIN, HEX_DIGITS_WORD, 0);
    text_append(&text, ":");
    text_append_hex(&text, device->bus, HEX_DIGITS_BYTE, 0);
    text_append(&text, ":");
    text_append_hex(&text, device->device, HEX_DIGITS_BYTE, 0);
    text_append(&text, ".");
    text_append_decimal(&text, device->function);
}

/* Same keys and formats as Linux's pci_uevent (drivers/pci/pci-driver.c). */
static int pci_uevent_add(vnode_t *directory, const pci_device_t *device, const char *slot, const char *driver_name,
                          uint32_t class_value, uint16_t subsystem_vendor, uint16_t subsystem_id) {
    char buffer[SYSFS_ATTRIBUTE_SIZE];
    text_t text = { buffer, 0, sizeof(buffer) };
    text_append(&text, "DRIVER=");
    text_append(&text, driver_name);
    text_append(&text, "\nPCI_CLASS=");
    text_append_hex_short(&text, class_value);
    text_append(&text, "\nPCI_ID=");
    text_append_hex(&text, device->vendor_id, HEX_DIGITS_WORD, 1);
    text_append(&text, ":");
    text_append_hex(&text, device->device_id, HEX_DIGITS_WORD, 1);
    text_append(&text, "\nPCI_SUBSYS_ID=");
    text_append_hex(&text, subsystem_vendor, HEX_DIGITS_WORD, 1);
    text_append(&text, ":");
    text_append_hex(&text, subsystem_id, HEX_DIGITS_WORD, 1);
    text_append(&text, "\nPCI_SLOT_NAME=");
    text_append(&text, slot);
    text_append(&text, "\nMODALIAS=pci:v");
    text_append_hex(&text, device->vendor_id, HEX_DIGITS_ID, 1);
    text_append(&text, "d");
    text_append_hex(&text, device->device_id, HEX_DIGITS_ID, 1);
    text_append(&text, "sv");
    text_append_hex(&text, subsystem_vendor, HEX_DIGITS_ID, 1);
    text_append(&text, "sd");
    text_append_hex(&text, subsystem_id, HEX_DIGITS_ID, 1);
    text_append(&text, "bc");
    text_append_hex(&text, device->class_code, HEX_DIGITS_BYTE, 1);
    text_append(&text, "sc");
    text_append_hex(&text, device->subclass, HEX_DIGITS_BYTE, 1);
    text_append(&text, "i");
    text_append_hex(&text, device->programming_interface, HEX_DIGITS_BYTE, 1);
    text_append(&text, "\n");
    return attribute_add(directory, "uevent", buffer);
}

int sysfs_pci_device_add(const pci_device_t *device, const char *driver_name, sysfs_device_t *added) {
    char slot[SYSFS_PATH_MAX];
    pci_slot_name(device, slot, sizeof(slot));
    vnode_t *root = directory_ensure(directory_ensure(sys_root, "devices"), PCI_ROOT_DIRECTORY);
    added->directory = root ? ramfs_mkdir(root, slot) : NULL;
    if (!added->directory) return 0;
    path_join(added->path, "/sys/devices/" PCI_ROOT_DIRECTORY, slot);
    uint16_t subsystem_vendor = pci_configuration_read16(device, PCI_SUBSYSTEM_VENDOR_OFFSET);
    uint16_t subsystem_id = pci_configuration_read16(device, PCI_SUBSYSTEM_ID_OFFSET);
    uint32_t class_value = (uint32_t)device->class_code << 16 | (uint32_t)device->subclass << 8 | device->programming_interface;
    return hex_attribute_add(added->directory, "vendor", device->vendor_id, HEX_DIGITS_WORD) &&
           hex_attribute_add(added->directory, "device", device->device_id, HEX_DIGITS_WORD) &&
           hex_attribute_add(added->directory, "subsystem_vendor", subsystem_vendor, HEX_DIGITS_WORD) &&
           hex_attribute_add(added->directory, "subsystem_device", subsystem_id, HEX_DIGITS_WORD) &&
           hex_attribute_add(added->directory, "revision", device->revision, HEX_DIGITS_BYTE) &&
           hex_attribute_add(added->directory, "class", class_value, HEX_DIGITS_CLASS) &&
           pci_uevent_add(added->directory, device, slot, driver_name, class_value, subsystem_vendor, subsystem_id) &&
           bus_links_add(added, slot, "pci", driver_name);
}

int sysfs_child_device_add(const sysfs_device_t *parent, const char *name, const char *bus_name, const char *driver_name,
                           sysfs_device_t *added) {
    added->directory = ramfs_mkdir(parent->directory, name);
    if (!added->directory) return 0;
    path_join(added->path, parent->path, name);
    char uevent[SYSFS_ATTRIBUTE_SIZE];
    text_t text = { uevent, 0, sizeof(uevent) };
    text_append(&text, "DRIVER=");
    text_append(&text, driver_name);
    text_append(&text, "\n");
    return attribute_add(added->directory, "uevent", uevent) && bus_links_add(added, name, bus_name, driver_name);
}

int sysfs_character_device_add(const sysfs_device_t *device, const char *class_name, const char *name,
                               const char *device_node_name, uint32_t major, uint32_t minor) {
    vnode_t *node = ramfs_mkdir(directory_ensure(device->directory, class_name), name);
    if (!node) return 0;
    char node_path[SYSFS_PATH_MAX], class_path[SYSFS_PATH_MAX];
    path_join(class_path, device->path, class_name);
    path_join(node_path, class_path, name);

    char device_number[SYSFS_ATTRIBUTE_SIZE];
    text_t number_text = { device_number, 0, sizeof(device_number) };
    text_append_decimal(&number_text, major);
    text_append(&number_text, ":");
    text_append_decimal(&number_text, minor);
    char device_number_line[SYSFS_ATTRIBUTE_SIZE], uevent[SYSFS_ATTRIBUTE_SIZE];
    text_t line_text = { device_number_line, 0, sizeof(device_number_line) };
    text_append(&line_text, device_number);
    text_append(&line_text, "\n");
    text_t uevent_text = { uevent, 0, sizeof(uevent) };
    text_append(&uevent_text, "MAJOR=");
    text_append_decimal(&uevent_text, major);
    text_append(&uevent_text, "\nMINOR=");
    text_append_decimal(&uevent_text, minor);
    text_append(&uevent_text, "\nDEVNAME=");
    text_append(&uevent_text, device_node_name);
    text_append(&uevent_text, "\n");

    path_join(class_path, "/sys/class", class_name);
    return attribute_add(node, "dev", device_number_line) && attribute_add(node, "uevent", uevent) &&
           link_add(node, "device", device->path) && link_add(node, "subsystem", class_path) &&
           link_add(directory_ensure(directory_ensure(sys_root, "class"), class_name), name, node_path) &&
           link_add(directory_ensure(directory_ensure(sys_root, "dev"), "char"), device_number, node_path);
}

/* ── Generated attributes (cpufreq, thermal) ───────────────────────────── */

#define SYSFS_WRITABLE_PERMISSIONS 0644
#define SYSFS_ROOT_PREFIX_LENGTH   5   /* "/sys/" */
#define ERROR_INVALID_ARGUMENT     (-22)

typedef struct {
    const sysfs_attribute_operations_t *operations;
    void                               *object;
} generated_attribute_t;

static int64_t generated_attribute_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    const generated_attribute_t *attribute = vnode->private;
    char text[SYSFS_ATTRIBUTE_SIZE];
    uint64_t total = attribute->operations->show(attribute->object, text, sizeof(text));
    if (offset >= total) return 0;
    if (length > total - offset) length = total - offset;
    for (uint64_t index = 0; index < length; index++) ((char *)buffer)[index] = text[offset + index];
    return (int64_t)length;
}

static int64_t generated_attribute_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    const generated_attribute_t *attribute = vnode->private;
    if (offset || length >= SYSFS_ATTRIBUTE_SIZE) return ERROR_INVALID_ARGUMENT;
    char text[SYSFS_ATTRIBUTE_SIZE];
    for (uint64_t index = 0; index < length; index++) text[index] = ((const char *)buffer)[index];
    text[length] = '\0';
    return attribute->operations->store(attribute->object, text, length);
}

/* Shells open with O_TRUNC; an attribute ignores it, as on Linux. */
static int generated_attribute_truncate(vnode_t *vnode, uint64_t size) { (void)vnode; (void)size; return 0; }

static vnode_ops_t generated_attribute_vnode_operations = {
    .read = generated_attribute_read, .write = generated_attribute_write, .truncate = generated_attribute_truncate,
};

vnode_t *sysfs_directory(const char *path) {
    vnode_t *directory = sys_root;
    const char *component = path + SYSFS_ROOT_PREFIX_LENGTH;
    while (*component && directory) {
        char name[VFS_NAME_MAX + 1];
        uint32_t length = 0;
        while (component[length] && component[length] != '/' && length < VFS_NAME_MAX) { name[length] = component[length]; length++; }
        name[length] = '\0';
        directory = directory_ensure(directory, name);
        component += length;
        if (*component == '/') component++;
    }
    return directory;
}

int sysfs_attribute_add(vnode_t *directory, const char *name, const sysfs_attribute_operations_t *operations, void *object) {
    generated_attribute_t *attribute = directory ? kmalloc(sizeof(generated_attribute_t)) : NULL;
    if (!attribute) return 0;
    *attribute = (generated_attribute_t){ operations, object };
    vnode_t *file = ramfs_create_node(directory, name, VFS_TYPE_REG, &generated_attribute_vnode_operations, attribute);
    if (!file) { kfree(attribute); return 0; }
    file->permissions = operations->store ? SYSFS_WRITABLE_PERMISSIONS : SYSFS_FILE_PERMISSIONS;
    return 1;
}

int sysfs_link_add(vnode_t *directory, const char *name, const char *target) { return link_add(directory, name, target); }

uint64_t sysfs_show_decimal(char *buffer, uint64_t capacity, uint64_t value) {
    text_t text = { buffer, 0, (uint32_t)capacity };
    text_append_decimal(&text, value);
    text_append(&text, "\n");
    return text.length;
}

uint64_t sysfs_show_text(char *buffer, uint64_t capacity, const char *string) {
    text_t text = { buffer, 0, (uint32_t)capacity };
    text_append(&text, string);
    text_append(&text, "\n");
    return text.length;
}

int sysfs_parse_decimal(const char *text, uint64_t *value) {
    uint64_t result = 0;
    const char *digit = text;
    for (; *digit >= '0' && *digit <= '9'; digit++) result = result * DECIMAL_BASE + (uint64_t)(*digit - '0');
    if (digit == text || (*digit && !(*digit == '\n' && !digit[1]))) return 0;
    *value = result;
    return 1;
}

void sysfs_numbered_path(char *path, const char *prefix, uint32_t number, const char *suffix) {
    text_t text = { path, 0, SYSFS_PATH_MAX };
    text_append(&text, prefix);
    text_append_decimal(&text, number);
    text_append(&text, suffix);
}
