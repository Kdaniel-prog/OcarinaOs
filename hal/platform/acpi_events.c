/* hal/platform/acpi_events.c — ACPI fixed events, GPEs and the power and sleep buttons as evdev keys (see docs/drivers/platform.md). */
#include "acpi_interpreter.h"
#include "serial.h"
#include "input/evdev.h"
#include "../../kernel/core/system_power.h"
#include <uacpi/acpi.h>
#include <uacpi/event.h>
#include <uacpi/notify.h>
#include <uacpi/tables.h>
#include <uacpi/utilities.h>
#include <stddef.h>

#define KEY_POWER                    116
#define KEY_SLEEP                    142
#define BUS_HOST                     0x19
#define ACPI_BUTTON_TYPE_POWER       0x01     /* Linux drivers/acpi/button.c: the input product id */
#define ACPI_BUTTON_TYPE_SLEEP       0x03
#define ACPI_BUTTON_NOTIFY_STATUS    0x80     /* ACPI 6.5 section 4.8.2.2.1: the button was pressed */

typedef struct {
    const char     *name;
    const char     *log_line;
    uint16_t        key;
    uint16_t        product;
    evdev_device_t *input;
    acpi_work_t     press_work;           // a fixed event hands the press from the SCI to the ACPI thread
    uint32_t        press_pending;
} acpi_button_t;

static acpi_button_t power_button = { .name = "Power Button", .log_line = "[ACPI] power button pressed\n", .key = KEY_POWER, .product = ACPI_BUTTON_TYPE_POWER };
static acpi_button_t sleep_button = { .name = "Sleep Button", .log_line = "[ACPI] sleep button pressed\n", .key = KEY_SLEEP, .product = ACPI_BUTTON_TYPE_SLEEP };

/* One device per button, like Linux: a fixed button and a PNP0C0C device are never both present. */
static int button_input_create(acpi_button_t *button) {
    if (button->input) return 1;
    evdev_device_t *input = evdev_create(button->name, BUS_HOST, 0, button->product);
    if (!input) return 0;
    evdev_set_capability(input, EV_KEY, button->key);
    if (evdev_register(input) < 0) return 0;
    button->input = input;
    return 1;
}

static void button_press(acpi_button_t *button) {
    serial_puts(button->log_line);
    evdev_emit(button->input, EV_KEY, button->key, 1);
    evdev_emit(button->input, EV_SYN, SYN_REPORT, 0);
    evdev_emit(button->input, EV_KEY, button->key, 0);
    evdev_emit(button->input, EV_SYN, SYN_REPORT, 0);
    if (button == &power_button && !evdev_has_readers(button->input)) system_power_key_fallback();
}

static void button_press_work(void *context) {
    acpi_button_t *button = context;
    __atomic_store_n(&button->press_pending, 0, __ATOMIC_RELEASE);
    button_press(button);
}

/* Interrupt context: uACPI already cleared the status bit, the press itself goes to thread context. */
static uacpi_interrupt_ret fixed_button_event(uacpi_handle context) {
    acpi_button_t *button = context;
    if (!__atomic_exchange_n(&button->press_pending, 1, __ATOMIC_ACQ_REL)) acpi_work_schedule(&button->press_work);
    return UACPI_INTERRUPT_HANDLED;
}

static void fixed_button_install(acpi_button_t *button, uacpi_fixed_event event) {
    button->press_work = (acpi_work_t){ NULL, button_press_work, button };
    if (!button_input_create(button)) return;
    if (uacpi_install_fixed_event_handler(event, fixed_button_event, button) != UACPI_STATUS_OK)
        serial_puts("[ACPI] fixed button event refused\n");
}

/* Notify handlers already run on the ACPI thread. */
static uacpi_status button_notify(uacpi_handle context, uacpi_namespace_node *node, uacpi_u64 value) {
    (void)node;
    if (value == ACPI_BUTTON_NOTIFY_STATUS) button_press(context);
    return UACPI_STATUS_OK;
}

static uacpi_iteration_decision method_button_found(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)depth;
    acpi_button_t *button = user;
    if (button_input_create(button)) uacpi_install_notify_handler(node, button_notify, button);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

/* FADT flags PWR_BUTTON and SLP_BUTTON mean "control-method button" (ACPI 6.5 table 5.10); clear means a fixed button. */
static void buttons_initialize(void) {
    struct acpi_fadt *fadt;
    uint32_t flags = uacpi_table_fadt(&fadt) == UACPI_STATUS_OK ? fadt->flags : 0;
    if (!(flags & ACPI_PWR_BUTTON)) fixed_button_install(&power_button, UACPI_FIXED_EVENT_POWER_BUTTON);
    if (!(flags & ACPI_SLP_BUTTON)) fixed_button_install(&sleep_button, UACPI_FIXED_EVENT_SLEEP_BUTTON);
    uacpi_find_devices("PNP0C0C", method_button_found, &power_button);
    uacpi_find_devices("PNP0C0E", method_button_found, &sleep_button);
}

void acpi_events_initialize(void) {
    if (!acpi_interpreter_ready()) return;
    buttons_initialize();
    // GPEs with an _Lxx/_Exx method start now; nothing is polled, so idle costs nothing.
    if (uacpi_finalize_gpe_initialization() != UACPI_STATUS_OK) serial_puts("[ACPI] GPE initialization failed\n");
    serial_puts(power_button.input ? "[ACPI] events enabled, power button on /dev/input\n" : "[ACPI] events enabled, no power button\n");
}
