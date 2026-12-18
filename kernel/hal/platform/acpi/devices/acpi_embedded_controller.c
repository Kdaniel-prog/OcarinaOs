/* kernel/hal/platform/acpi/devices/acpi_embedded_controller.c — ACPI embedded controller: EC address space and _Qxx queries driven by its GPE (see docs/drivers/platform.md). */
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "hal/cpu/port_io.h"
#include "lib/locks/sleep_lock.h"
#include <uacpi/acpi.h>
#include <uacpi/event.h>
#include <uacpi/namespace.h>
#include <uacpi/opregion.h>
#include <uacpi/resources.h>
#include <uacpi/tables.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <stddef.h>

/* ACPI 6.5 section 12.2.1: status register bits and section 12.3: commands. */
#define EC_STATUS_OUTPUT_FULL    0x01
#define EC_STATUS_INPUT_FULL     0x02
#define EC_STATUS_EVENT_PENDING  0x20
#define EC_COMMAND_READ          0x80
#define EC_COMMAND_WRITE         0x81
#define EC_COMMAND_QUERY         0x84
#define EC_ADDRESS_SPACE_SIZE    256
#define EC_TIMEOUT_TICKS         50       /* 500 ms, Linux ACPI_EC_DELAY */
#define EC_QUERY_LIMIT           32       /* queries drained per event; a stuck SCI_EVT cannot keep the thread busy */
#define EC_GLOBAL_LOCK_TIMEOUT_MILLISECONDS 1000   /* Linux ACPI_EC_UDELAY_GLK */
#define EC_PORT_HEX_DIGITS       4
#define EC_GPE_HEX_DIGITS        2
#define BITS_PER_BYTE            8
#define HEX_DIGIT_BITS           4
#define HEX_DIGIT_MASK           0xF

typedef struct {
    uacpi_namespace_node *node;
    uint16_t              data_port;
    uint16_t              command_port;
    uint16_t              gpe;
    int                   has_gpe;
    int                   needs_global_lock;   // _GLK: the firmware shares the controller with SMM
    sleep_lock_t          lock;                // one transaction at a time
    wait_queue_t          status_changed;      // the GPE fires when IBF clears or OBF sets
    acpi_work_t           query_work;
    uint32_t              query_pending;
} embedded_controller_t;

typedef struct {
    uint16_t ports[2];   // _CRS lists the data port first, then the command/status port
    int      count;
} port_search_t;

static embedded_controller_t controller = { .lock = SLEEP_LOCK_INITIALIZER, .status_changed = WAIT_QUEUE_INITIALIZER };

static uint8_t status_read(void) { return port_read8(controller.command_port); }

static int input_empty(void *context) {
    (void)context;
    return !(status_read() & EC_STATUS_INPUT_FULL);
}

static int output_full(void *context) {
    (void)context;
    return (status_read() & EC_STATUS_OUTPUT_FULL) != 0;
}

/* The GPE wakes the waiter on each status change; the one-tick timeout covers controllers that raise none (Linux polls too). */
static int wait_for(int (*condition)(void *context)) {
    uint64_t deadline = tick_count + EC_TIMEOUT_TICKS;
    while (!condition(NULL)) {
        if (tick_count >= deadline) return -1;
        wait_queue_wait_timeout(&controller.status_changed, condition, NULL, tick_count + 1);
    }
    return 0;
}

static int write_command(uint8_t command) {
    if (wait_for(input_empty) < 0) return -1;
    port_write8(controller.command_port, command);
    return 0;
}

static int write_data(uint8_t value) {
    if (wait_for(input_empty) < 0) return -1;
    port_write8(controller.data_port, value);
    return 0;
}

static int read_data(uint8_t *value) {
    if (wait_for(output_full) < 0) return -1;
    *value = port_read8(controller.data_port);
    return 0;
}

static int controller_read(uint8_t address, uint8_t *value) {
    if (write_command(EC_COMMAND_READ) < 0 || write_data(address) < 0) return -1;
    return read_data(value);
}

static int controller_write(uint8_t address, uint8_t value) {
    if (write_command(EC_COMMAND_WRITE) < 0 || write_data(address) < 0 || write_data(value) < 0) return -1;
    return wait_for(input_empty);
}

/* Fields wider than a byte are one transaction per byte, least significant first (ACPI 6.5 section 12.3). */
static int region_transfer(uacpi_region_op operation, uacpi_region_rw_data *access) {
    if (operation == UACPI_REGION_OP_READ) access->value = 0;
    sleep_lock_acquire(&controller.lock);
    int result = 0;
    for (uint8_t byte = 0; byte < access->byte_width && result == 0; byte++) {
        uint8_t address = (uint8_t)(access->offset + byte), value = 0;
        if (operation == UACPI_REGION_OP_READ) {
            result = controller_read(address, &value);
            access->value |= (uint64_t)value << (byte * BITS_PER_BYTE);
        } else {
            result = controller_write(address, (uint8_t)(access->value >> (byte * BITS_PER_BYTE)));
        }
    }
    sleep_lock_release(&controller.lock);
    return result;
}

/* AML that reaches the EC from a Lock field already holds the global lock, so only the query path takes it (_GLK). */
static uacpi_status controller_region(uacpi_region_op operation, uacpi_handle data) {
    if (operation == UACPI_REGION_OP_ATTACH || operation == UACPI_REGION_OP_DETACH) return UACPI_STATUS_OK;
    if (operation != UACPI_REGION_OP_READ && operation != UACPI_REGION_OP_WRITE) return UACPI_STATUS_INVALID_ARGUMENT;
    uacpi_region_rw_data *access = data;
    if (access->offset + access->byte_width > EC_ADDRESS_SPACE_SIZE) return UACPI_STATUS_INVALID_ARGUMENT;
    return region_transfer(operation, access) == 0 ? UACPI_STATUS_OK : UACPI_STATUS_HARDWARE_TIMEOUT;
}

static int query_read(uint8_t *query) {
    sleep_lock_acquire(&controller.lock);
    uint32_t sequence = 0;
    int locked = controller.needs_global_lock && uacpi_acquire_global_lock(EC_GLOBAL_LOCK_TIMEOUT_MILLISECONDS, &sequence) == UACPI_STATUS_OK;
    int result = controller.needs_global_lock && !locked ? -1 : write_command(EC_COMMAND_QUERY);
    if (result == 0) result = read_data(query);
    if (locked) uacpi_release_global_lock(sequence);
    sleep_lock_release(&controller.lock);
    return result;
}

/* The query value names the method: 0x1A runs _Q1A under the controller (ACPI 6.5 section 12.3.5). */
static void query_method_run(uint8_t query) {
    static const char digits[] = "0123456789ABCDEF";
    char name[] = { '_', 'Q', digits[query >> HEX_DIGIT_BITS], digits[query & HEX_DIGIT_MASK], '\0' };
    uacpi_status status = uacpi_eval(controller.node, name, NULL, NULL);
    if (status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND) {
        serial_puts("[ACPI] EC: ");
        serial_puts(name);
        serial_puts(" failed\n");
    }
}

static void query_schedule_if_pending(void) {
    if ((status_read() & EC_STATUS_EVENT_PENDING) && !__atomic_exchange_n(&controller.query_pending, 1, __ATOMIC_ACQ_REL))
        acpi_work_schedule(&controller.query_work);
}

static void query_work(void *context) {
    (void)context;
    uint8_t query = 0;
    for (int round = 0; round < EC_QUERY_LIMIT && query_read(&query) == 0 && query; round++) query_method_run(query);
    __atomic_store_n(&controller.query_pending, 0, __ATOMIC_RELEASE);
    query_schedule_if_pending();   // an event raised while draining saw query_pending set
}

static uacpi_interrupt_ret controller_gpe(uacpi_handle context, uacpi_namespace_node *gpe_device, uacpi_u16 index) {
    (void)context;
    (void)gpe_device;
    (void)index;
    wait_queue_wake_all(&controller.status_changed);
    query_schedule_if_pending();
    return UACPI_INTERRUPT_HANDLED | UACPI_GPE_REENABLE;
}

static uacpi_iteration_decision port_resource(void *user, uacpi_resource *resource) {
    port_search_t *search = user;
    if (resource->type == UACPI_RESOURCE_TYPE_IO) search->ports[search->count++] = resource->io.minimum;
    else if (resource->type == UACPI_RESOURCE_TYPE_FIXED_IO) search->ports[search->count++] = resource->fixed_io.address;
    return search->count == 2 ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_CONTINUE;
}

/* Linux supports one controller with an integer _GPE (drivers/acpi/ec.c, ec_parse_device). */
static uacpi_iteration_decision namespace_controller(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)user;
    (void)depth;
    port_search_t search = { { 0, 0 }, 0 };
    if (uacpi_for_each_device_resource(node, "_CRS", port_resource, &search) != UACPI_STATUS_OK) return UACPI_ITERATION_DECISION_CONTINUE;
    if (search.count < 2) return UACPI_ITERATION_DECISION_CONTINUE;
    uint64_t gpe = 0;
    controller.has_gpe = uacpi_eval_simple_integer(node, "_GPE", &gpe) == UACPI_STATUS_OK;
    controller.gpe = (uint16_t)gpe;
    controller.data_port = search.ports[0];
    controller.command_port = search.ports[1];
    controller.node = node;
    return UACPI_ITERATION_DECISION_BREAK;
}

/* The ECDT describes the boot controller before the namespace can (ACPI 6.5 section 5.2.16). */
static int table_controller(void) {
    uacpi_table table;
    if (uacpi_table_find_by_signature(ACPI_ECDT_SIGNATURE, &table) != UACPI_STATUS_OK) return 0;
    const struct acpi_ecdt *ecdt = table.ptr;
    int usable = ecdt->ec_control.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_IO && ecdt->ec_control.address &&
                 ecdt->ec_data.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_IO && ecdt->ec_data.address;
    if (usable) {
        uacpi_namespace_node *node = NULL;
        if (uacpi_namespace_node_find(NULL, ecdt->ec_id, &node) != UACPI_STATUS_OK) node = uacpi_namespace_root();
        controller.node = node;
        controller.command_port = (uint16_t)ecdt->ec_control.address;
        controller.data_port = (uint16_t)ecdt->ec_data.address;
        controller.gpe = ecdt->gpe_bit;
        controller.has_gpe = 1;
    }
    uacpi_table_unref(&table);
    return usable;
}

static void controller_log(const char *source) {
    serial_puts("[ACPI] embedded controller (");
    serial_puts(source);
    serial_puts(") ports 0x");
    serial_put_hex(controller.data_port, EC_PORT_HEX_DIGITS);
    serial_puts("/0x");
    serial_put_hex(controller.command_port, EC_PORT_HEX_DIGITS);
    if (controller.has_gpe) {
        serial_puts(", GPE 0x");
        serial_put_hex(controller.gpe, EC_GPE_HEX_DIGITS);
    }
    serial_puts(controller.needs_global_lock ? ", global lock\n" : "\n");
}

static void controller_enable_gpe(void) {
    if (!controller.has_gpe) return;
    if (uacpi_install_gpe_handler(NULL, controller.gpe, UACPI_GPE_TRIGGERING_EDGE, controller_gpe, NULL) == UACPI_STATUS_OK &&
        uacpi_enable_gpe(NULL, controller.gpe) == UACPI_STATUS_OK) return;
    controller.has_gpe = 0;   // the one-tick wait timeout still drives transactions
    serial_puts("[ACPI] EC: GPE unusable, polling the status register\n");
}

void acpi_embedded_controller_initialize(void) {
    const char *source = table_controller() ? "ECDT" : "PNP0C09";
    if (!controller.node) uacpi_find_devices("PNP0C09", namespace_controller, NULL);
    if (!controller.node) return;
    uint64_t global_lock = 0;
    controller.needs_global_lock = uacpi_eval_simple_integer(controller.node, "_GLK", &global_lock) == UACPI_STATUS_OK && global_lock;
    controller.query_work = (acpi_work_t){ NULL, query_work, NULL };
    if (uacpi_install_address_space_handler(controller.node, UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER, controller_region, NULL) != UACPI_STATUS_OK) {
        serial_puts("[ACPI] EC: address space handler refused\n");
        return;
    }
    controller_enable_gpe();
    controller_log(source);
}
