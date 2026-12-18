/* kernel/hal/platform/acpi/devices/acpi_processor.c — ACPI processor objects: OS capabilities (_OSC/_PDC), C-states from _CST, and the processor UID to CPU index mapping (see docs/kernel/scheduler.md, "Idle states"). */
#include "acpi_processor.h"
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"
#include "hal/cpu/smp/per_cpu.h"
#include "hal/cpu/cpuid.h"
#include <uacpi/namespace.h>
#include <uacpi/acpi.h>
#include <uacpi/tables.h>
#include <uacpi/types.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include <stddef.h>

/* Linux include/acpi/pdc_intel.h: what the OS supports, so the firmware hands out FFH C-states and P-states. */
#define ACPI_PROC_CAP_P_FFH              0x0001
#define ACPI_PROC_CAP_C_C1_HALT          0x0002
#define ACPI_PROC_CAP_T_FFH              0x0004
#define ACPI_PROC_CAP_SMP_C1PT           0x0008
#define ACPI_PROC_CAP_SMP_C2C3           0x0010
#define ACPI_PROC_CAP_SMP_P_SWCOORD      0x0020
#define ACPI_PROC_CAP_SMP_T_SWCOORD      0x0080
#define ACPI_PROC_CAP_C_C1_FFH           0x0100
#define ACPI_PROC_CAP_C_C2C3_FFH         0x0200
#define ACPI_PROC_CAP_COLLAB_PROC_PERF   0x1000
#define ACPI_PROC_CAP_C_CAPABILITY_SMP   (ACPI_PROC_CAP_SMP_C1PT | ACPI_PROC_CAP_C_C1_HALT | ACPI_PROC_CAP_SMP_C2C3 | \
                                          ACPI_PROC_CAP_C_C1_FFH | ACPI_PROC_CAP_C_C2C3_FFH)
#define ACPI_PROC_CAP_EST_CAPABILITY_SWSMP (ACPI_PROC_CAP_SMP_P_SWCOORD | ACPI_PROC_CAP_P_FFH)
#define CPUID_FEATURES                   0x1
#define CPUID_ECX_EST                    (1u << 7)
#define CPUID_EDX_ACPI                   (1u << 22)
#define CPUID_POWER_MANAGEMENT           0x6
#define CPUID_EAX_HWP                    (1u << 7)
#define OSC_REVISION                     1
#define PDC_REVISION                     1
#define UUID_LENGTH                      16
/* ACPI 6.5 section 8.4.1.1: _CST entries are {Register, Type, Latency, Power}; the register is a Generic Register descriptor. */
#define CST_ENTRY_FIELDS                 4
#define GENERIC_REGISTER_TAG             0x82
#define GENERIC_REGISTER_LENGTH          15
#define GENERIC_REGISTER_SPACE           3
#define GENERIC_REGISTER_BIT_WIDTH       4
#define GENERIC_REGISTER_BIT_OFFSET      5
#define GENERIC_REGISTER_ADDRESS         7
#define ADDRESS_SPACE_SYSTEM_IO          1
#define ADDRESS_SPACE_FIXED_HARDWARE     0x7F
#define FFH_VENDOR_INTEL                 1      /* bit width field of an FFH C-state register */
#define FFH_CLASS_NATIVE_BEYOND_HALT     2      /* bit offset: MWAIT with the hint in the address (Linux NATIVE_CSTATE_BEYOND_HALT) */
#define ACPI_STATE_C1                    1
#define ACPI_STATE_C2                    2
#define ACPI_STATE_C3                    3
#define HEX_DIGIT_BITS                   4
#define HEX_DIGIT_MASK                   0xF

/* 4077A616-290C-47BE-9EBD-D87058713953 in ACPI ToUUID byte order. */
static const uint8_t processor_osc_uuid[UUID_LENGTH] = {
    0x16, 0xA6, 0x77, 0x40, 0x0C, 0x29, 0xBE, 0x47, 0x9E, 0xBD, 0xD8, 0x70, 0x58, 0x71, 0x39, 0x53,
};

typedef struct {
    cpu_idle_state_t     *states;
    int                   capacity;
    int                   count;
    uacpi_namespace_node *first_processor;
} processor_walk_t;

/* Linux arch_acpi_set_proc_cap_bits. */
static uint32_t processor_capabilities(void) {
    uint32_t capabilities = ACPI_PROC_CAP_C_CAPABILITY_SMP | ACPI_PROC_CAP_SMP_T_SWCOORD;
    cpuid_registers_t features = cpuid_query(CPUID_FEATURES, 0);
    if (features.ecx & CPUID_ECX_EST) capabilities |= ACPI_PROC_CAP_EST_CAPABILITY_SWSMP;
    if (features.edx & CPUID_EDX_ACPI) capabilities |= ACPI_PROC_CAP_T_FFH;
    if (cpuid_maximum_leaf(0) >= CPUID_POWER_MANAGEMENT && (cpuid_query(CPUID_POWER_MANAGEMENT, 0).eax & CPUID_EAX_HWP))
        capabilities |= ACPI_PROC_CAP_COLLAB_PROC_PERF;
    if (!cpu_idle_mwait_supported()) capabilities &= ~(uint32_t)(ACPI_PROC_CAP_C_C1_FFH | ACPI_PROC_CAP_C_C2C3_FFH);
    return capabilities;
}

static uacpi_status evaluate_with_buffers(uacpi_namespace_node *node, const char *method, uacpi_object **arguments, uacpi_size count) {
    uacpi_object_array array = { arguments, count };
    uacpi_status status = uacpi_eval(node, method, &array, NULL);
    for (uacpi_size index = 0; index < count; index++) uacpi_object_unref(arguments[index]);
    return status;
}

/* _OSC (ACPI 6.5 section 6.2.11) with the processor UUID, else the older _PDC; both are optional. */
static void capabilities_declare(uacpi_namespace_node *processor) {
    uint32_t capabilities = processor_capabilities();
    uint32_t osc_words[2] = { 0, capabilities };   // word 0 holds the query flag: clear, so the firmware applies them
    uacpi_object *osc_arguments[] = {
        uacpi_object_create_buffer((uacpi_data_view){ .const_bytes = processor_osc_uuid, .length = UUID_LENGTH }),
        uacpi_object_create_integer(OSC_REVISION),
        uacpi_object_create_integer(sizeof(osc_words) / sizeof(osc_words[0])),
        uacpi_object_create_buffer((uacpi_data_view){ .data = osc_words, .length = sizeof(osc_words) }),
    };
    if (evaluate_with_buffers(processor, "_OSC", osc_arguments, sizeof(osc_arguments) / sizeof(osc_arguments[0])) != UACPI_STATUS_NOT_FOUND) return;
    uint32_t pdc_words[3] = { PDC_REVISION, 1, capabilities };
    uacpi_object *pdc_arguments[] = { uacpi_object_create_buffer((uacpi_data_view){ .data = pdc_words, .length = sizeof(pdc_words) }) };
    evaluate_with_buffers(processor, "_PDC", pdc_arguments, 1);
}

static void text_copy(char *destination, const char *source, uint64_t capacity) {
    uint64_t index = 0;
    for (; source[index] && index + 1 < capacity; index++) destination[index] = source[index];
    destination[index] = '\0';
}

static void description_with_hex(cpu_idle_state_t *state, const char *prefix, uint32_t value) {
    static const char digits[] = "0123456789abcdef";
    char text[CPU_IDLE_DESCRIPTION_LENGTH];
    text_copy(text, prefix, sizeof(text));
    uint64_t length = 0;
    while (text[length]) length++;
    int shift = 28;
    while (shift > 0 && !((value >> shift) & HEX_DIGIT_MASK)) shift -= HEX_DIGIT_BITS;
    for (; shift >= 0 && length + 1 < sizeof(text); shift -= HEX_DIGIT_BITS) text[length++] = digits[(value >> shift) & HEX_DIGIT_MASK];
    text[length] = '\0';
    text_copy(state->description, text, sizeof(state->description));
}

/* The register says how to enter the state: MWAIT with a hint, a read of an I/O port, or HLT for C1. */
static int state_from_register(cpu_idle_state_t *state, const uint8_t *bytes, uint64_t length) {
    if (length < GENERIC_REGISTER_LENGTH || bytes[0] != GENERIC_REGISTER_TAG) return 0;
    uint32_t address = (uint32_t)bytes[GENERIC_REGISTER_ADDRESS] | (uint32_t)bytes[GENERIC_REGISTER_ADDRESS + 1] << 8 |
                       (uint32_t)bytes[GENERIC_REGISTER_ADDRESS + 2] << 16 | (uint32_t)bytes[GENERIC_REGISTER_ADDRESS + 3] << 24;
    int native = bytes[GENERIC_REGISTER_SPACE] == ADDRESS_SPACE_FIXED_HARDWARE && bytes[GENERIC_REGISTER_BIT_WIDTH] == FFH_VENDOR_INTEL &&
                 bytes[GENERIC_REGISTER_BIT_OFFSET] == FFH_CLASS_NATIVE_BEYOND_HALT;
    if (native && cpu_idle_mwait_supported()) {
        state->entry = CPU_IDLE_ENTRY_MWAIT;
        state->address = address;
        description_with_hex(state, "ACPI FFH MWAIT 0x", address);
        return 1;
    }
    if (state->acpi_type == ACPI_STATE_C1) {
        state->entry = CPU_IDLE_ENTRY_HALT;
        text_copy(state->description, "ACPI HLT", sizeof(state->description));
        return 1;
    }
    // C3 through an I/O port also needs bus-master arbitration control, which only pre-2008 chipsets use: skipped.
    if (bytes[GENERIC_REGISTER_SPACE] != ADDRESS_SPACE_SYSTEM_IO || state->acpi_type != ACPI_STATE_C2) return 0;
    state->entry = CPU_IDLE_ENTRY_IO_PORT;
    state->address = address;
    description_with_hex(state, "ACPI IOPORT 0x", address);
    return 1;
}

static int integer_at(uacpi_object_array *array, uacpi_size index, uint64_t *value) {
    return index < array->count && uacpi_object_get_integer(array->objects[index], value) == UACPI_STATUS_OK;
}

static void cst_entry_parse(processor_walk_t *walk, uacpi_object *entry) {
    uacpi_object_array fields;
    uacpi_data_view register_bytes;
    uint64_t type, latency;
    if (walk->count >= walk->capacity || uacpi_object_get_package(entry, &fields) != UACPI_STATUS_OK || fields.count < CST_ENTRY_FIELDS) return;
    if (uacpi_object_get_buffer(fields.objects[0], &register_bytes) != UACPI_STATUS_OK) return;
    if (!integer_at(&fields, 1, &type) || !integer_at(&fields, 2, &latency) || type < ACPI_STATE_C1 || type > ACPI_STATE_C3) return;
    cpu_idle_state_t *state = &walk->states[walk->count];
    *state = (cpu_idle_state_t){ .acpi_type = (uint8_t)type, .exit_latency_microseconds = (uint32_t)latency };
    if (walk->count && latency < walk->states[walk->count - 1].exit_latency_microseconds) return;   // Linux drops out-of-order states
    if (!state_from_register(state, register_bytes.const_bytes, register_bytes.length)) return;
    state->name[0] = 'C';
    state->name[1] = (char)('1' + walk->count);
    walk->count++;
}

static void cst_parse(processor_walk_t *walk) {
    uacpi_object *result;
    if (uacpi_eval_simple_typed(walk->first_processor, "_CST", UACPI_OBJECT_PACKAGE_BIT, &result) != UACPI_STATUS_OK) return;
    uacpi_object_array entries;
    if (uacpi_object_get_package(result, &entries) == UACPI_STATUS_OK)
        for (uacpi_size index = 1; index < entries.count; index++) cst_entry_parse(walk, entries.objects[index]);   // element 0 is the count
    uacpi_object_unref(result);
}

/* Processor objects (ACPI 1.0) and ACPI0007 devices both describe CPUs. */
static uacpi_iteration_decision processor_found(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)depth;
    static const uacpi_char *const processor_identifiers[] = { "ACPI0007", UACPI_NULL };
    uacpi_bool is_processor = UACPI_FALSE;
    uacpi_namespace_node_is(node, UACPI_OBJECT_PROCESSOR, &is_processor);
    if (!is_processor && !uacpi_device_matches_pnp_id(node, processor_identifiers)) return UACPI_ITERATION_DECISION_CONTINUE;
    processor_walk_t *walk = user;
    capabilities_declare(node);
    if (!walk->first_processor) walk->first_processor = node;
    return UACPI_ITERATION_DECISION_CONTINUE;
}

int acpi_processor_idle_states(cpu_idle_state_t *states, int capacity) {
    if (!acpi_interpreter_ready()) return 0;
    processor_walk_t walk = { states, capacity, 0, NULL };
    uacpi_namespace_for_each_child(uacpi_namespace_root(), processor_found, NULL, UACPI_OBJECT_PROCESSOR_BIT | UACPI_OBJECT_DEVICE_BIT,
                                   UACPI_MAX_DEPTH_ANY, &walk);
    if (walk.first_processor) cst_parse(&walk);
    return walk.count;
}

static const uacpi_char *const processor_device_identifiers[] = { "ACPI0007", UACPI_NULL };

static int processor_uid(uacpi_namespace_node *node, uint64_t *uid) {
    uacpi_object_type type;
    if (uacpi_namespace_node_type(node, &type) != UACPI_STATUS_OK) return 0;
    if (type != UACPI_OBJECT_PROCESSOR) return uacpi_eval_simple_integer(node, "_UID", uid) == UACPI_STATUS_OK;
    uacpi_object *object = NULL;
    uacpi_processor_info info;
    int found = uacpi_eval_simple(node, UACPI_NULL, &object) == UACPI_STATUS_OK &&
                uacpi_object_get_processor_info(object, &info) == UACPI_STATUS_OK;
    if (found) *uid = info.id;
    uacpi_object_unref(object);
    return found;
}

static int cpu_of_apic_id(uint32_t apic_id) {
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++)
        if ((per_cpu_online_mask & (1ULL << cpu)) && per_cpu_blocks[cpu].local_apic_id == apic_id) return (int)cpu;
    return ACPI_PROCESSOR_NONE;
}

/* Local APIC id of the MADT entry with this ACPI processor UID (type 0 or 9), or -1. */
static int64_t madt_apic_id(uint64_t uid) {
    uacpi_table table;
    if (uacpi_table_find_by_signature(ACPI_MADT_SIGNATURE, &table) != UACPI_STATUS_OK) return -1;
    const struct acpi_madt *madt = table.ptr;
    const uint8_t *entry = (const uint8_t *)madt->entries, *end = (const uint8_t *)madt + madt->hdr.length;
    int64_t apic_id = -1;
    for (; entry + sizeof(struct acpi_entry_hdr) <= end && ((const struct acpi_entry_hdr *)entry)->length; entry += entry[1]) {
        const struct acpi_entry_hdr *header = (const struct acpi_entry_hdr *)entry;
        if (header->type == ACPI_MADT_ENTRY_TYPE_LAPIC && ((const struct acpi_madt_lapic *)entry)->uid == uid)
            apic_id = ((const struct acpi_madt_lapic *)entry)->id;
        if (header->type == ACPI_MADT_ENTRY_TYPE_LOCAL_X2APIC && ((const struct acpi_madt_x2apic *)entry)->uid == uid)
            apic_id = ((const struct acpi_madt_x2apic *)entry)->id;
    }
    uacpi_table_unref(&table);
    return apic_id;
}

int acpi_processor_cpu_index(uacpi_namespace_node *node) {
    uint64_t uid;
    if (!processor_uid(node, &uid)) return ACPI_PROCESSOR_NONE;
    int64_t apic_id = madt_apic_id(uid);
    return apic_id < 0 ? ACPI_PROCESSOR_NONE : cpu_of_apic_id((uint32_t)apic_id);
}

typedef struct {
    uint32_t              cpu;
    uacpi_namespace_node *found;
} processor_search_t;

static uacpi_iteration_decision processor_match(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)depth;
    processor_search_t *search = user;
    if (acpi_processor_cpu_index(node) != (int)search->cpu) return UACPI_ITERATION_DECISION_CONTINUE;
    search->found = node;
    return UACPI_ITERATION_DECISION_BREAK;
}

uacpi_namespace_node *acpi_processor_node(uint32_t cpu) {
    if (!acpi_interpreter_ready()) return NULL;
    processor_search_t search = { cpu, NULL };
    uacpi_namespace_for_each_child(uacpi_namespace_root(), processor_match, NULL, UACPI_OBJECT_PROCESSOR_BIT,
                                   UACPI_MAX_DEPTH_ANY, &search);
    if (!search.found) uacpi_find_devices_at(uacpi_namespace_root(), processor_device_identifiers, processor_match, &search);
    return search.found;
}
