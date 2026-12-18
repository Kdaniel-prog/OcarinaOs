/* kernel/hal/platform/acpi/acpi_pci_routing.c — PCI INTx pin to IOAPIC input through the ACPI _PRT tables and interrupt link devices (see docs/drivers/platform.md). */
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"
#include <uacpi/acpi.h>
#include <uacpi/namespace.h>
#include <uacpi/resources.h>
#include <uacpi/tables.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include "hal/platform/serial.h"
#include <stddef.h>

#define PCI_INTX_PIN_COUNT      4
#define ACPI_ADDRESS_SLOT_SHIFT 16
#define ACPI_ISA_IRQ_COUNT      16
#define LINK_IRQ_LIMIT          256      /* link devices name ISA IRQs or low GSIs; higher ones are never chosen */
/* Linux drivers/acpi/pci_link.c penalties: the link takes the possible IRQ with the lowest one. */
#define PIRQ_PENALTY_PCI_USING  (16u * 16 * 16)
#define PIRQ_PENALTY_ISA_TYPICAL (16u * 16 * 16 * 16 * 16)
#define PIRQ_PENALTY_ISA_USED   (16u * 16 * 16 * 16 * 16 * 16)
#define PIRQ_PENALTY_ISA_ALWAYS (16u * 16 * 16 * 16 * 16 * 16 * 16)

static const uacpi_char *const pci_root_bridge_identifiers[] = { "PNP0A03", "PNP0A08", UACPI_NULL };

typedef struct {
    uint64_t              wanted;     /* _BBN of a host bridge, or _ADR of a device */
    uacpi_namespace_node *found;
} acpi_node_search_t;

static const uint32_t isa_irq_penalty[ACPI_ISA_IRQ_COUNT] = {
    PIRQ_PENALTY_ISA_ALWAYS, PIRQ_PENALTY_ISA_ALWAYS, PIRQ_PENALTY_ISA_ALWAYS,     // timer, keyboard, cascade
    PIRQ_PENALTY_ISA_TYPICAL, PIRQ_PENALTY_ISA_TYPICAL, PIRQ_PENALTY_ISA_TYPICAL,  // serial, serial, sound
    PIRQ_PENALTY_ISA_TYPICAL, PIRQ_PENALTY_ISA_TYPICAL, PIRQ_PENALTY_ISA_TYPICAL,  // floppy, parallel, RTC
    0, 0, 0,                                                                       // the usual PCI IRQs
    PIRQ_PENALTY_ISA_USED, PIRQ_PENALTY_ISA_USED, PIRQ_PENALTY_ISA_USED, PIRQ_PENALTY_ISA_USED,   // mouse, FPU, IDE
};
static uint8_t link_irq_users[LINK_IRQ_LIMIT];

typedef struct {
    uint32_t        descriptor_index;  /* the _PRT source index: which interrupt descriptor of the link device */
    io_apic_line_t *line;
    int             found;
} link_search_t;

/* A host bridge without _BBN decodes bus 0. */
static uacpi_iteration_decision root_bridge_match(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)depth;
    acpi_node_search_t *search = user;
    uint64_t bus = 0;
    if (uacpi_eval_simple_integer(node, "_BBN", &bus) != UACPI_STATUS_OK) bus = 0;
    if (bus != search->wanted) return UACPI_ITERATION_DECISION_CONTINUE;
    search->found = node;
    return UACPI_ITERATION_DECISION_BREAK;
}

static uacpi_namespace_node *root_bridge_node(uint8_t bus) {
    acpi_node_search_t search = { bus, NULL };
    uacpi_find_devices_at(uacpi_namespace_root(), pci_root_bridge_identifiers, root_bridge_match, &search);
    return search.found;
}

static uacpi_iteration_decision device_address_match(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
    (void)depth;
    acpi_node_search_t *search = user;
    uint64_t address;
    if (uacpi_eval_simple_integer(node, "_ADR", &address) != UACPI_STATUS_OK || address != search->wanted)
        return UACPI_ITERATION_DECISION_CONTINUE;
    search->found = node;
    return UACPI_ITERATION_DECISION_BREAK;
}

static uacpi_namespace_node *bus_node(const pci_device_t *device);

/* The child of the bus's node whose _ADR is device << 16 | function (ACPI 6.5 section 6.1.1). */
static uacpi_namespace_node *device_node(const pci_device_t *device) {
    uacpi_namespace_node *parent = bus_node(device);
    if (!parent) return NULL;
    acpi_node_search_t search = { ((uint64_t)device->device << ACPI_ADDRESS_SLOT_SHIFT) | device->function, NULL };
    uacpi_namespace_for_each_child(parent, device_address_match, NULL, UACPI_OBJECT_DEVICE_BIT, 1, &search);
    return search.found;
}

/* A root bus belongs to its host bridge, a secondary bus to the PCI-to-PCI bridge in front of it. */
static uacpi_namespace_node *bus_node(const pci_device_t *device) {
    return device->parent_bridge ? device_node(device->parent_bridge) : root_bridge_node(device->bus);
}

void *acpi_pci_device_node(const pci_device_t *device) { return device_node(device); }

static uacpi_iteration_decision link_resource_match(void *user, uacpi_resource *resource) {
    link_search_t *search = user;
    int is_irq = resource->type == UACPI_RESOURCE_TYPE_IRQ, is_extended = resource->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ;
    if (!is_irq && !is_extended) return UACPI_ITERATION_DECISION_CONTINUE;
    if (search->descriptor_index--) return UACPI_ITERATION_DECISION_CONTINUE;
    uint32_t count = is_irq ? resource->irq.num_irqs : resource->extended_irq.num_irqs;
    uint8_t triggering = is_irq ? resource->irq.triggering : resource->extended_irq.triggering;
    uint8_t polarity = is_irq ? resource->irq.polarity : resource->extended_irq.polarity;
    if (count) {
        search->line->global_interrupt = is_irq ? resource->irq.irqs[0] : resource->extended_irq.irqs[0];
        search->line->level_triggered = triggering == UACPI_TRIGGERING_LEVEL;
        search->line->active_low = polarity == UACPI_POLARITY_ACTIVE_LOW;
        search->found = 1;
    }
    return UACPI_ITERATION_DECISION_BREAK;
}

/* The SCI shares its line with PCI, so Linux counts it as one more user. */
static uint32_t link_irq_penalty(uint32_t irq) {
    struct acpi_fadt *fadt;
    uint32_t sci_users = uacpi_table_fadt(&fadt) == UACPI_STATUS_OK && fadt->sci_int == irq;
    return (irq < ACPI_ISA_IRQ_COUNT ? isa_irq_penalty[irq] : 0) + (link_irq_users[irq] + sci_users) * PIRQ_PENALTY_PCI_USING;
}

static uacpi_iteration_decision possible_resource_match(void *user, uacpi_resource *resource) {
    uacpi_resource **found = user;
    if (resource->type != UACPI_RESOURCE_TYPE_IRQ && resource->type != UACPI_RESOURCE_TYPE_EXTENDED_IRQ) return UACPI_ITERATION_DECISION_CONTINUE;
    *found = resource;
    return UACPI_ITERATION_DECISION_BREAK;
}

/* Lowest penalty wins, ties go to the later entry, as in Linux acpi_pci_link_allocate. */
static int link_irq_choose(uacpi_resource *resource) {
    int is_irq = resource->type == UACPI_RESOURCE_TYPE_IRQ;
    uint32_t count = is_irq ? resource->irq.num_irqs : resource->extended_irq.num_irqs;
    int chosen = -1;
    for (uint32_t index = count; index-- > 0;) {
        uint32_t irq = is_irq ? resource->irq.irqs[index] : resource->extended_irq.irqs[index];
        if (irq < LINK_IRQ_LIMIT && (chosen < 0 || link_irq_penalty(irq) < link_irq_penalty((uint32_t)chosen))) chosen = (int)irq;
    }
    if (chosen < 0) return -1;
    if (is_irq) { resource->irq.num_irqs = 1; resource->irq.irqs[0] = (uint8_t)chosen; }
    else { resource->extended_irq.num_irqs = 1; resource->extended_irq.irqs[0] = (uint32_t)chosen; resource->extended_irq.source.length = 0; }
    return chosen;
}

/* A link the firmware left disabled gets one IRQ from _PRS through _SRS (Linux acpi_pci_link_set). */
static void link_enable(uacpi_namespace_node *link) {
    uacpi_resources *possible;
    if (uacpi_get_possible_resources(link, &possible) != UACPI_STATUS_OK) return;
    uacpi_resource *descriptor = NULL;
    uacpi_for_each_resource(possible, possible_resource_match, &descriptor);
    int irq = descriptor ? link_irq_choose(descriptor) : -1;
    uacpi_resources setting = { descriptor ? descriptor->length : 0, descriptor };
    if (irq >= 0 && uacpi_set_resources(link, &setting) == UACPI_STATUS_OK) {
        link_irq_users[irq]++;
        serial_puts("[ACPI] interrupt link enabled through _SRS on IRQ ");
        serial_put_decimal((uint64_t)irq);
        serial_puts("\n");
    }
    uacpi_free_resources(possible);
}

/* A _PRT entry names either a GSI wired straight to the IOAPIC or an interrupt link device with the current setting in _CRS. */
static int routing_entry_line(const uacpi_pci_routing_table_entry *entry, io_apic_line_t *line) {
    if (!entry->source) {
        *line = (io_apic_line_t){ entry->index, 1, 1 };   // ACPI 6.5 section 6.2.13: level-triggered, active-low
        return 1;
    }
    link_search_t search = { entry->index, line, 0 };
    uacpi_for_each_device_resource(entry->source, "_CRS", link_resource_match, &search);
    if (search.found) return 1;
    link_enable(entry->source);
    search = (link_search_t){ entry->index, line, 0 };
    uacpi_for_each_device_resource(entry->source, "_CRS", link_resource_match, &search);
    return search.found;
}

/* A _PRT lists at most 32 slots x 4 pins of one bus, a fixed bound, and the scan runs once per INTx device. */
static int routing_table_lookup(uacpi_namespace_node *bus, uint8_t slot, uint8_t pin, io_apic_line_t *line) {
    uacpi_pci_routing_table *table;
    if (uacpi_get_pci_routing_table(bus, &table) != UACPI_STATUS_OK) return 0;
    int found = 0;
    for (uacpi_size index = 0; index < table->num_entries && !found; index++) {
        const uacpi_pci_routing_table_entry *entry = &table->entries[index];
        if ((entry->address >> ACPI_ADDRESS_SLOT_SHIFT) == slot && entry->pin == pin) found = routing_entry_line(entry, line);
    }
    uacpi_free_pci_routing_table(table);
    return found;
}

/* Up through PCI-to-PCI bridges, swizzling the pin at each one, until a bus whose _PRT names the slot (Linux acpi_pci_irq_lookup). */
int acpi_pci_interrupt_line(const pci_device_t *device, io_apic_line_t *line) {
    if (!acpi_interpreter_ready() || device->interrupt_pin == 0 || device->interrupt_pin > PCI_INTX_PIN_COUNT) return 0;
    uint8_t pin = (uint8_t)(device->interrupt_pin - 1);
    for (const pci_device_t *current = device; current; current = current->parent_bridge) {
        uacpi_namespace_node *node = bus_node(current);
        if (node && routing_table_lookup(node, current->device, pin, line)) return 1;
        pin = (uint8_t)((pin + current->device) % PCI_INTX_PIN_COUNT);
    }
    return 0;
}
