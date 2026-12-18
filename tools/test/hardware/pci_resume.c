/* Host fault injection for PCI resume, with no access to the host PCI bus. */
#include <assert.h>
#include "hal/bus/pci_bus.c"

#define TEST_ID 0x12348086u
#define TEST_POWER 0x50
#define TEST_MSIX 0x60

volatile uint64_t tick_count;
static uint32_t identity;
static uint16_t power_control, command;
static unsigned writes, releases;
static int missing_power, stuck, missing_table;
static uint32_t table[MSIX_ENTRY_DWORDS], snapshot[MSIX_ENTRY_DWORDS];

void kfree(void *pointer) {
    assert(pointer == snapshot);
    releases++;
}

void sched_sleep_until(uint64_t deadline) { assert(deadline > tick_count); }

uint8_t pci_find_capability(const pci_device_t *pci, uint8_t id, uint8_t start) {
    (void)pci;
    assert(!start);
    if (id == PCI_CAPABILITY_POWER && !missing_power) return TEST_POWER;
    if (id == PCI_CAPABILITY_MSIX) return TEST_MSIX;
    return 0;
}

uint16_t pci_configuration_read16(const pci_device_t *pci, uint16_t offset) {
    (void)pci;
    assert(offset == TEST_POWER + PCI_POWER_CONTROL_OFFSET);
    return power_control;
}

void pci_configuration_write16(const pci_device_t *pci, uint16_t offset, uint16_t value) {
    (void)pci;
    writes++;
    if (offset == TEST_POWER + PCI_POWER_CONTROL_OFFSET) {
        assert(!(value & PCI_POWER_PME_STATUS));
        if (!stuck) power_control = value;
    } else if (offset == PCI_OFFSET_COMMAND) command = value;
    else assert(offset == TEST_MSIX + 2);
}

uint32_t pci_configuration_read32(const pci_device_t *pci, uint16_t offset) {
    (void)pci;
    return offset ? 0 : identity;
}

void pci_configuration_write32(const pci_device_t *pci, uint16_t offset, uint32_t value) {
    (void)pci;
    (void)value;
    assert(offset > PCI_OFFSET_COMMAND);
    writes++;
}

volatile uint32_t *pci_msix_table_mapped(const pci_device_t *pci) {
    (void)pci;
    return missing_table ? NULL : table;
}

uint16_t pci_msix_table_size(const pci_device_t *pci) { (void)pci; return 1; }

static int resume_test(void) {
    pci_device_t pci = { .vendor_id = 0x8086, .device_id = 0x1234 };
    pci_function_t function = {0};
    function.device.bus_data = &pci;
    function.saved.header[0] = TEST_ID;
    function.saved.header[1] = PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER;
    function.saved.entered_d3_hot = 1;
    function.saved.msix_entries = snapshot;
    function.saved.msix_entry_count = 1;
    power_control = PCI_POWER_PME_STATUS | PCI_POWER_STATE_D3_HOT;
    writes = releases = command = 0;
    int result = pci_resume(&function.device);
    assert(releases == 1 && !function.saved.msix_entries);
    return result;
}

int main(void) {
    identity = TEST_ID;
    snapshot[0] = 123;
    assert(resume_test() == 0 && table[0] == 123 && command == 6);
    identity = UINT32_MAX;
    assert(resume_test() == -ENODEV && !writes);
    identity = TEST_ID;
    missing_power = 1;
    assert(resume_test() == -EIO && !writes);
    missing_power = 0;
    stuck = 1;
    assert(resume_test() == -EIO && writes == 1 && !command);
    stuck = 0;
    missing_table = 1;
    assert(resume_test() == -EIO && !(command & PCI_COMMAND_BUS_MASTER));
    return 0;
}
