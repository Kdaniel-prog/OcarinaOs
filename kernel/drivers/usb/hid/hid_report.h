/* kernel/drivers/usb/hid/hid_report.h — HID report descriptor parser and hid-generic style evdev mapping (see docs/drivers/input.md). */
#pragma once
#include <stdint.h>

#define HID_FIELD_MAXIMUM   32
#define HID_SLOT_MAXIMUM    16      /* mapped usages per field; vendor padding beyond this is ignored */

typedef struct {
    uint8_t  report_id;
    uint8_t  is_variable;
    uint8_t  is_relative;
    uint8_t  bit_size;
    uint16_t bit_offset;            /* from the first byte after the report ID */
    uint16_t count;
    uint16_t usage_page;
    uint16_t usage_minimum;         /* array fields: logical value v selects usage_minimum + v - logical_minimum */
    int32_t  logical_minimum;
    int32_t  logical_maximum;
    uint16_t types[HID_SLOT_MAXIMUM];   /* evdev type per slot, 0 = unmapped */
    uint16_t codes[HID_SLOT_MAXIMUM];
    int32_t  previous[HID_SLOT_MAXIMUM];
} hid_field_t;

typedef struct {
    uint32_t    application;        /* usage page << 16 | usage of the first application collection */
    int         uses_report_ids;
    int         field_count;
    uint32_t    input_report_bytes;  /* longest Input report, report ID byte included */
    hid_field_t fields[HID_FIELD_MAXIMUM];
} hid_report_t;

typedef void (*hid_event_sink_t)(void *context, uint16_t type, uint16_t code, int32_t value);
/* Called once per mapped capability while the report is parsed; axes come with their absinfo range. */
typedef void (*hid_capability_sink_t)(void *context, uint16_t type, uint16_t code,
                                      int32_t minimum, int32_t maximum, int32_t fuzz, int32_t flat);

/* Parses the Input items and maps them like Linux hid-input; returns the number of mapped slots, or -1. */
int  hid_report_parse(hid_report_t *report, const uint8_t *descriptor, uint32_t length,
                      hid_capability_sink_t capability_sink, void *context);
/* Emits the changes one input report carries, then SYN_REPORT if anything changed. */
void hid_report_decode(hid_report_t *report, const uint8_t *data, uint32_t length, hid_event_sink_t sink, void *context);
/* Parses a recorded joystick descriptor and decodes a sample report; returns 1 when the mapping matches Linux. */
int  hid_report_self_test(void);
