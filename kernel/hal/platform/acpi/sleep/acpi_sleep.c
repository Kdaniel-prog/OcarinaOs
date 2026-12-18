/* kernel/hal/platform/acpi/sleep/acpi_sleep.c — ACPI S3, wake GPEs, the RTC wake event and the LPS0 _DSM of s2idle through uACPI (see docs/drivers/sleep.md). */
#include "acpi_sleep.h"
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"
#include "hal/platform/serial.h"
#include "core/log/log.h"
#include "hal/cpu/cpuid.h"
#include <uacpi/acpi.h>
#include <uacpi/event.h>
#include <uacpi/registers.h>
#include <uacpi/sleep.h>
#include <uacpi/tables.h>
#include <uacpi/utilities.h>
#include <stddef.h>

#define EIO                     5
#define ENODEV                  19
#define UUID_BYTES              16
#define LPS0_ENUMERATE          0
#define LPS0_SCREEN_OFF         3
#define LPS0_SCREEN_ON          4
#define LPS0_ENTRY              5
#define LPS0_EXIT               6
#define LPS0_MODERN_STANDBY_ENTRY 7
#define LPS0_MODERN_STANDBY_EXIT  8
#define LPS0_AMD_ENTRY          2   /* Linux drivers/acpi/x86/s2idle.c: AMD numbers its functions differently */
#define LPS0_AMD_EXIT           3
#define LPS0_AMD_SCREEN_OFF     4
#define LPS0_AMD_SCREEN_ON      5
#define CPUID_VENDOR_AMD_EBX    0x68747541   /* "Auth" of AuthenticAMD */
#define CPUID_VENDOR_HYGON_EBX  0x6F677948   /* "Hygo" of HygonGenuine */

/* ToUUID byte order: the first three fields little-endian (ACPI 6.5 section 19.6.142). */
typedef struct {
    const char   *name;
    uint8_t       uuid[UUID_BYTES];
    uint32_t      functions;          /* bit n: function n is implemented (function 0's answer) */
} lps0_interface_t;

static lps0_interface_t lps0_vendor = { "Intel", { 0xA0, 0x40, 0xEB, 0xC4, 0xD2, 0x6C, 0xE2, 0x11, 0xBC, 0xFD, 0x08, 0x00, 0x20, 0x0C, 0x9A, 0x66 }, 0 };
static lps0_interface_t lps0_microsoft = { "Microsoft", { 0x56, 0x0D, 0xE0, 0x11, 0x64, 0xCE, 0xCE, 0x47, 0x83, 0x7B, 0x1F, 0x89, 0x8F, 0x9A, 0xA4, 0x61 }, 0 };
static const uint8_t lps0_amd_uuid[UUID_BYTES] = { 0x52, 0x24, 0xF3, 0xE3, 0xBC, 0xFE, 0xCE, 0x43, 0x90, 0x39, 0x93, 0x21, 0x22, 0xD3, 0x77, 0x21 };
static uacpi_namespace_node *lps0_device;
static int vendor_is_amd;
static int memory_sleep_prepared;

/* Fixed hardware: PM1 registers, GPE blocks and the FACS waking vector (hardware-reduced platforms have none of them). */
static int fixed_hardware(void) {
    struct acpi_fadt *fadt;
    return acpi_interpreter_ready() && uacpi_table_fadt(&fadt) == UACPI_STATUS_OK && !(fadt->flags & ACPI_HW_REDUCED_ACPI);
}

int acpi_sleep_memory_supported(void) {
    uacpi_namespace_node *node;
    return fixed_hardware() && uacpi_namespace_node_find(NULL, "\\_S3", &node) == UACPI_STATUS_OK;
}

/* \_TTS(state) is optional: ACPI 6.5 section 7.4.1, Linux acpi_sleep_tts_switch. */
static void transition_to_state(uint64_t state) {
    uacpi_object *argument = uacpi_object_create_integer(state);
    if (!argument) return;
    uacpi_object_array arguments = { &argument, 1 };
    uacpi_execute(NULL, "\\_TTS", &arguments);
    uacpi_object_unref(argument);
}

void acpi_sleep_begin(void) { if (acpi_interpreter_ready()) transition_to_state(UACPI_SLEEP_STATE_S3); }

void acpi_sleep_end(void) { if (acpi_interpreter_ready()) transition_to_state(UACPI_SLEEP_STATE_S0); }

int acpi_sleep_prepare(void) {
    uacpi_status status = uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S3);
    memory_sleep_prepared = status == UACPI_STATUS_OK;
    if (memory_sleep_prepared) return 0;
    serial_puts("[ACPI] S3 preparation failed: ");
    serial_puts(uacpi_status_to_string(status));
    serial_puts("\n");
    return -ENODEV;
}

/* Real mode at the trampoline page: no 64-bit vector, so firmware never starts the kernel in protected or long mode. */
int acpi_sleep_enter(uint64_t waking_vector) {
    if (uacpi_set_waking_vector(waking_vector, 0) != UACPI_STATUS_OK) return -EIO;
    serial_puts("[ACPI] entering S3\n");
    log_panic_flush();
    uacpi_status status = uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S3);
    return status == UACPI_STATUS_OK ? 0 : -EIO;
}

/* Linux acpi_leave_sleep_state_prep: S0 sleep type back, and SCI_EN, which firmware may leave clear after S3. */
void acpi_sleep_wake_prepare(void) {
    uacpi_prepare_for_wake_from_sleep_state(UACPI_SLEEP_STATE_S3);
    uacpi_write_register_field(UACPI_REGISTER_FIELD_SCI_EN, 1);
}

void acpi_sleep_wake(void) {
    if (!memory_sleep_prepared) return;
    memory_sleep_prepared = 0;
    uacpi_wake_from_sleep_state(UACPI_SLEEP_STATE_S3);
    uacpi_set_waking_vector(0, 0);
}

/* ── RTC alarm as a fixed wake event (Linux rtc-cmos acpi_rtc_event_setup) ── */

static uacpi_interrupt_ret rtc_fixed_event(uacpi_handle context) {
    (void)context;
    return UACPI_INTERRUPT_HANDLED;   // the alarm itself arrives on IRQ 8 (rtc.c)
}

void acpi_rtc_wake_initialize(void) {
    if (!fixed_hardware()) return;
    if (uacpi_install_fixed_event_handler(UACPI_FIXED_EVENT_RTC, rtc_fixed_event, NULL) == UACPI_STATUS_OK)
        uacpi_disable_fixed_event(UACPI_FIXED_EVENT_RTC);
}

void acpi_rtc_wake_enable(int enable) {
    if (!fixed_hardware()) return;
    uacpi_clear_fixed_event(UACPI_FIXED_EVENT_RTC);
    if (enable) uacpi_enable_fixed_event(UACPI_FIXED_EVENT_RTC);
    else uacpi_disable_fixed_event(UACPI_FIXED_EVENT_RTC);
}

/* ── Wake GPEs from _PRW (ACPI 6.5 section 7.3.13) ─────────────────────── */

/* Devices Linux lets wake the machine by default: buttons, lid, PS/2 keyboard and mouse. */
static const char *const wake_device_identifiers[] = { "PNP0C0C", "PNP0C0E", "PNP0C0D", "PNP0303", "PNP030B", "PNP0F13", UACPI_NULL };

static void wake_gpe_setup(uacpi_namespace_node *device, uacpi_object *gpe_object) {
    uacpi_namespace_node *gpe_device = NULL;
    uacpi_u64 index;
    uacpi_object_array reference;
    if (uacpi_object_get_package(gpe_object, &reference) == UACPI_STATUS_OK) {
        if (reference.count < 2 || uacpi_object_resolve_as_aml_namepath(reference.objects[0], device, &gpe_device) != UACPI_STATUS_OK ||
            uacpi_object_get_integer(reference.objects[1], &index) != UACPI_STATUS_OK) return;
    } else if (uacpi_object_get_integer(gpe_object, &index) != UACPI_STATUS_OK) {
        return;
    }
    if (uacpi_setup_gpe_for_wake(gpe_device, (uacpi_u16)index, device) != UACPI_STATUS_OK) return;
    if (uacpi_device_matches_pnp_id(device, wake_device_identifiers) && uacpi_enable_gpe_for_wake(gpe_device, (uacpi_u16)index) == UACPI_STATUS_OK) {
        const uacpi_char *path = uacpi_namespace_node_generate_absolute_path(device);
        serial_puts("[ACPI] wake GPE ");
        serial_put_hex(index, 2);
        serial_puts(" enabled for ");
        serial_puts(path ? path : "?");
        serial_puts("\n");
        uacpi_free_absolute_path(path);
    }
}

static uacpi_iteration_decision wake_device_found(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)user; (void)depth;
    uacpi_object *wake = NULL;
    uacpi_object_array elements;
    if (uacpi_eval_simple_typed(node, "_PRW", UACPI_OBJECT_PACKAGE_BIT, &wake) == UACPI_STATUS_OK &&
        uacpi_object_get_package(wake, &elements) == UACPI_STATUS_OK && elements.count >= 2)
        wake_gpe_setup(node, elements.objects[0]);
    if (wake) uacpi_object_unref(wake);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

void acpi_wake_devices_initialize(void) {
    if (!fixed_hardware()) return;
    uacpi_namespace_for_each_child(uacpi_namespace_root(), wake_device_found, UACPI_NULL, UACPI_OBJECT_DEVICE_BIT,
                                   UACPI_MAX_DEPTH_ANY, UACPI_NULL);
}

/* ── s2idle: the Low Power S0 Idle device's _DSM (Linux drivers/acpi/x86/s2idle.c) ── */

static uacpi_object *lps0_call(const uint8_t *uuid, uint64_t function) {
    uacpi_object *arguments[4] = {
        uacpi_object_create_buffer((uacpi_data_view){ .const_bytes = uuid, .length = UUID_BYTES }),
        uacpi_object_create_integer(0), uacpi_object_create_integer(function),
        uacpi_object_create_package((uacpi_object_array){ NULL, 0 }),
    };
    uacpi_object *result = NULL;
    if (arguments[0] && arguments[1] && arguments[2] && arguments[3])
        uacpi_eval(lps0_device, "_DSM", &(uacpi_object_array){ arguments, 4 }, &result);
    for (int index = 0; index < 4; index++) if (arguments[index]) uacpi_object_unref(arguments[index]);
    return result;
}

static uint32_t lps0_functions(const uint8_t *uuid) {
    uacpi_object *result = lps0_call(uuid, LPS0_ENUMERATE);
    uacpi_data_view view;
    uint32_t functions = 0;
    if (result && uacpi_object_get_buffer(result, &view) == UACPI_STATUS_OK && view.length && (view.bytes[0] & 1))
        functions = view.bytes[0];
    if (result) uacpi_object_unref(result);
    return functions;
}

static void lps0_run(const lps0_interface_t *interface, uint64_t function) {
    if (!(interface->functions & (1u << function))) return;
    uacpi_object *result = lps0_call(interface->uuid, function);
    if (result) uacpi_object_unref(result);
    serial_puts("[ACPI] LPS0 ");
    serial_puts(interface->name);
    serial_puts(" function ");
    serial_put_decimal(function);
    serial_puts("\n");
}

static uacpi_iteration_decision lps0_found(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)user; (void)depth;
    lps0_device = node;
    return UACPI_ITERATION_DECISION_BREAK;
}

void acpi_sleep_idle_initialize(void) {
    if (!acpi_interpreter_ready()) return;
    uacpi_find_devices("PNP0D80", lps0_found, NULL);
    if (!lps0_device) return;
    uint32_t vendor = cpuid_query(0, 0).ebx;
    vendor_is_amd = vendor == CPUID_VENDOR_AMD_EBX || vendor == CPUID_VENDOR_HYGON_EBX;
    if (vendor_is_amd) {
        for (int index = 0; index < UUID_BYTES; index++) lps0_vendor.uuid[index] = lps0_amd_uuid[index];
        lps0_vendor.name = "AMD";
    }
    lps0_vendor.functions = lps0_functions(lps0_vendor.uuid);
    lps0_microsoft.functions = lps0_functions(lps0_microsoft.uuid);
    serial_puts("[ACPI] Low Power S0 Idle device found\n");
}

void acpi_sleep_idle_prepare(void) {
    if (!lps0_device) return;
    lps0_run(&lps0_vendor, vendor_is_amd ? LPS0_AMD_SCREEN_OFF : LPS0_SCREEN_OFF);
    lps0_run(&lps0_microsoft, LPS0_SCREEN_OFF);
    if (vendor_is_amd) lps0_run(&lps0_vendor, LPS0_AMD_ENTRY);
    lps0_run(&lps0_microsoft, LPS0_MODERN_STANDBY_ENTRY);
    lps0_run(&lps0_microsoft, LPS0_ENTRY);
    if (!vendor_is_amd) lps0_run(&lps0_vendor, LPS0_ENTRY);
}

void acpi_sleep_idle_restore(void) {
    if (!lps0_device) return;
    lps0_run(&lps0_vendor, vendor_is_amd ? LPS0_AMD_EXIT : LPS0_EXIT);
    lps0_run(&lps0_microsoft, LPS0_EXIT);
    lps0_run(&lps0_microsoft, LPS0_MODERN_STANDBY_EXIT);
    lps0_run(&lps0_vendor, vendor_is_amd ? LPS0_AMD_SCREEN_ON : LPS0_SCREEN_ON);
    lps0_run(&lps0_microsoft, LPS0_SCREEN_ON);
}
