/* kernel/drivers/i2c/i2c_acpi.c — ACPI I2cSerialBus connections grouped by controller, like Linux drivers/i2c/i2c-core-acpi.c (see docs/drivers/i2c.md). */
#include "i2c_acpi.h"
#include "mm/heap/heap.h"
#include "lib/memory.h"
#include "lib/text/text.h"
#include "hal/platform/serial.h"
#include <uacpi/acpi.h>
#include <uacpi/namespace.h>
#include <uacpi/resources.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <stddef.h>

#define CONTROLLER_BUCKETS     16      /* laptops have 2-8 I2C controllers */
#define HERTZ_PER_KILOHERTZ    1000
#define ADDRESS_HEX_DIGITS     2
#define ACPI_PATH_LENGTH       48

typedef enum { I2C_INTERRUPT_NONE, I2C_INTERRUPT_GSI, I2C_INTERRUPT_GPIO } i2c_interrupt_kind_t;

/* One device found in the namespace; clients are created from it whenever its controller's adapter registers. */
typedef struct i2c_acpi_connection {
    uacpi_namespace_node       *node;
    uint16_t                    address;
    uint16_t                    flags;
    uint32_t                    speed_hertz;
    i2c_interrupt_kind_t        interrupt_kind;
    uint32_t                    interrupt_number;
    char                        interrupt_controller[ACPI_PATH_LENGTH];
    struct i2c_acpi_connection *next;
} i2c_acpi_connection_t;

typedef struct i2c_acpi_controller {
    uacpi_namespace_node       *node;
    i2c_acpi_connection_t      *connections;
    uint32_t                    count;
    uint32_t                    slowest_hertz;
    struct i2c_acpi_controller *next;
} i2c_acpi_controller_t;

typedef struct {
    i2c_acpi_connection_t connection;
    const char           *controller_path;
    int                   has_bus;
    int                   has_interrupt;
} resource_search_t;

static i2c_acpi_controller_t *controller_buckets[CONTROLLER_BUCKETS];
static uint32_t controller_count, connection_count;

static i2c_acpi_controller_t **controller_bucket(const void *node) {
    return &controller_buckets[((uintptr_t)node >> 4) % CONTROLLER_BUCKETS];
}

static i2c_acpi_controller_t *controller_find(const void *node) {
    for (i2c_acpi_controller_t *controller = *controller_bucket(node); controller; controller = controller->next)
        if (controller->node == node) return controller;
    return NULL;
}

static i2c_acpi_controller_t *controller_find_or_add(uacpi_namespace_node *node) {
    i2c_acpi_controller_t *controller = controller_find(node);
    if (controller) return controller;
    controller = kmalloc(sizeof(i2c_acpi_controller_t));
    if (!controller) return NULL;
    memset(controller, 0, sizeof(i2c_acpi_controller_t));
    controller->node = node;
    i2c_acpi_controller_t **bucket = controller_bucket(node);
    controller->next = *bucket;
    *bucket = controller;
    controller_count++;
    return controller;
}

static void resource_source_copy(const uacpi_resource_source *source, char *destination, uint32_t capacity) {
    text_t text = { destination, 0, capacity, 0 };
    if (source->string) text_append(&text, source->string);
}

static void bus_resource(resource_search_t *search, const uacpi_resource_i2c_connection *connection) {
    search->has_bus = 1;
    search->connection.address = connection->slave_address;
    search->connection.flags = connection->addressing_mode == UACPI_I2C_10BIT ? I2C_M_TEN : 0;
    search->connection.speed_hertz = connection->connection_speed;
    search->controller_path = connection->common.source.string;
}

/* Linux i2c_acpi_get_irq: the first Interrupt descriptor, else the first GpioInt. */
static void interrupt_resource(resource_search_t *search, const uacpi_resource *resource) {
    i2c_acpi_connection_t *connection = &search->connection;
    if (resource->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ && resource->extended_irq.num_irqs) {
        connection->interrupt_kind = I2C_INTERRUPT_GSI;
        connection->interrupt_number = resource->extended_irq.irqs[0];
    } else if (resource->type == UACPI_RESOURCE_TYPE_IRQ && resource->irq.num_irqs) {
        connection->interrupt_kind = I2C_INTERRUPT_GSI;
        connection->interrupt_number = resource->irq.irqs[0];
    } else if (resource->type == UACPI_RESOURCE_TYPE_GPIO_CONNECTION && resource->gpio_connection.type == UACPI_GPIO_CONNECTION_INTERRUPT &&
               resource->gpio_connection.pin_table_length) {
        if (connection->interrupt_kind == I2C_INTERRUPT_NONE) {
            connection->interrupt_kind = I2C_INTERRUPT_GPIO;
            connection->interrupt_number = resource->gpio_connection.pin_table[0];
            resource_source_copy(&resource->gpio_connection.source, connection->interrupt_controller, ACPI_PATH_LENGTH);
        }
        return;
    } else {
        return;
    }
    search->has_interrupt = 1;
}

static uacpi_iteration_decision resource_visit(void *user, uacpi_resource *resource) {
    resource_search_t *search = user;
    if (resource->type == UACPI_RESOURCE_TYPE_SERIAL_I2C_CONNECTION && !search->has_bus) bus_resource(search, &resource->i2c_connection);
    else if (!search->has_interrupt) interrupt_resource(search, resource);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static void log_path(uacpi_namespace_node *node) {
    const uacpi_char *path = uacpi_namespace_node_generate_absolute_path(node);
    serial_puts(path ? path : "?");
    if (path) uacpi_free_absolute_path(path);
}

static void connection_log(const i2c_acpi_connection_t *connection, uacpi_namespace_node *controller) {
    serial_puts("[I2C] ");
    log_path(connection->node);
    serial_puts(" on ");
    log_path(controller);
    serial_puts(connection->flags & I2C_M_TEN ? ": 10-bit address 0x" : ": address 0x");
    serial_put_hex(connection->address, ADDRESS_HEX_DIGITS);
    serial_puts(", ");
    serial_put_decimal(connection->speed_hertz / HERTZ_PER_KILOHERTZ);
    serial_puts(" kHz");
    if (connection->interrupt_kind == I2C_INTERRUPT_GSI) serial_puts(", interrupt GSI ");
    else if (connection->interrupt_kind == I2C_INTERRUPT_GPIO) serial_puts(", GpioInt pin ");
    if (connection->interrupt_kind != I2C_INTERRUPT_NONE) serial_put_decimal(connection->interrupt_number);
    if (connection->interrupt_kind == I2C_INTERRUPT_GPIO) {
        serial_puts(" of ");
        serial_puts(connection->interrupt_controller);
    }
    serial_puts("\n");
}

static void connection_add(const resource_search_t *search, uacpi_namespace_node *controller_node) {
    i2c_acpi_controller_t *controller = controller_find_or_add(controller_node);
    i2c_acpi_connection_t *connection = controller ? kmalloc(sizeof(i2c_acpi_connection_t)) : NULL;
    if (!connection) {
        serial_puts("[I2C] out of memory while scanning ACPI\n");
        return;
    }
    *connection = search->connection;
    connection->next = controller->connections;
    controller->connections = connection;
    controller->count++;
    if (!controller->slowest_hertz || connection->speed_hertz < controller->slowest_hertz) controller->slowest_hertz = connection->speed_hertz;
    connection_count++;
    connection_log(connection, controller_node);
}

/* Linux acpi_device_enumerated: a device that is neither present nor functioning has no client. */
static int device_enumerated(uacpi_namespace_node *node) {
    uacpi_u32 status = 0;
    if (uacpi_eval_sta(node, &status) != UACPI_STATUS_OK) return 0;
    return (status & (ACPI_STA_RESULT_DEVICE_PRESENT | ACPI_STA_RESULT_DEVICE_FUNCTIONING)) != 0;
}

static uacpi_iteration_decision device_visit(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)user;
    (void)depth;
    if (!device_enumerated(node)) return UACPI_ITERATION_DECISION_CONTINUE;
    resource_search_t search;
    memset(&search, 0, sizeof(search));
    search.connection.node = node;
    if (uacpi_for_each_device_resource(node, "_CRS", resource_visit, &search) != UACPI_STATUS_OK || !search.has_bus)
        return UACPI_ITERATION_DECISION_CONTINUE;
    uacpi_namespace_node *controller = NULL;
    if (!search.controller_path || uacpi_namespace_node_resolve_from_aml_namepath(node, search.controller_path, &controller) != UACPI_STATUS_OK) {
        serial_puts("[I2C] ");
        log_path(node);
        serial_puts(": I2cSerialBus names no known controller\n");
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    connection_add(&search, controller);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

void i2c_acpi_scan(void) {
    uacpi_namespace_for_each_child(uacpi_namespace_root(), device_visit, NULL, UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY, NULL);
    serial_puts("[I2C] ACPI: ");
    serial_put_decimal(connection_count);
    serial_puts(connection_count == 1 ? " device on " : " devices on ");
    serial_put_decimal(controller_count);
    serial_puts(controller_count == 1 ? " controller\n" : " controllers\n");
}

uint32_t i2c_acpi_bus_speed(void *controller_node) {
    const i2c_acpi_controller_t *controller = controller_node ? controller_find(controller_node) : NULL;
    return controller ? controller->slowest_hertz : 0;
}

static i2c_client_t *client_create(const i2c_acpi_connection_t *connection, i2c_adapter_t *adapter) {
    device_t *firmware_device = acpi_bus_device(connection->node);
    if (!firmware_device) return NULL;   // no _HID: Linux names clients after their ACPI device
    i2c_client_t *client = kmalloc(sizeof(i2c_client_t));
    if (!client) return NULL;
    memset(client, 0, sizeof(i2c_client_t));
    client->adapter = adapter;
    client->acpi_node = connection->node;
    client->address = connection->address;
    client->flags = connection->flags;
    client->firmware_device = firmware_device;
    text_t name = TEXT_INITIALIZER(client->device.name);
    text_append(&name, "i2c-");
    text_append(&name, firmware_device->name);
    return client;
}

i2c_client_t *i2c_acpi_clients_create(i2c_adapter_t *adapter) {
    const i2c_acpi_controller_t *controller = adapter->acpi_node ? controller_find(adapter->acpi_node) : NULL;
    i2c_client_t *clients = NULL;
    for (const i2c_acpi_connection_t *connection = controller ? controller->connections : NULL; connection; connection = connection->next) {
        i2c_client_t *client = client_create(connection, adapter);
        if (!client) continue;
        client->adapter_next = clients;
        clients = client;
    }
    return clients;
}
