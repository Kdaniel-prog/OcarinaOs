/* hal/platform/acpi_processor.c — processor UID to CPU index: Processor() ids and ACPI0007 _UID, matched to MADT local APIC entries (ACPI 6.5 section 8.4). */
#include "acpi_processor.h"
#include "acpi_interpreter.h"
#include "cpu/per_cpu.h"
#include <uacpi/acpi.h>
#include <uacpi/tables.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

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
