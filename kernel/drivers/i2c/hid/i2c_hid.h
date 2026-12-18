#pragma once
#include "drivers/i2c/i2c.h"

typedef struct {
    uint16_t length, version, report_length, report_register;
    uint16_t input_register, maximum_input, output_register, maximum_output;
    uint16_t command_register, data_register, vendor, product, revision;
    uint8_t reserved[4];
} i2c_hid_descriptor_t;

int i2c_hid_read_descriptor(i2c_client_t *client, uint16_t address, i2c_hid_descriptor_t *descriptor);
void i2c_hid_diagnose(i2c_client_t *client);
