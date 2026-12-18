/* kernel/drivers/usb/hid/hid_report.c — HID report descriptor parser and hid-generic style evdev mapping (see docs/drivers/input.md). */
#include "hid_report.h"
#include "drivers/input/evdev/evdev.h"
#include <stddef.h>

#define ITEM_TYPE_MAIN            0
#define ITEM_TYPE_GLOBAL          1
#define ITEM_TYPE_LOCAL           2
#define ITEM_LONG                 0xFE
#define MAIN_INPUT                0x8
#define MAIN_COLLECTION           0xA
#define MAIN_END_COLLECTION       0xC
#define GLOBAL_USAGE_PAGE         0x0
#define GLOBAL_LOGICAL_MINIMUM    0x1
#define GLOBAL_LOGICAL_MAXIMUM    0x2
#define GLOBAL_REPORT_SIZE        0x7
#define GLOBAL_REPORT_ID          0x8
#define GLOBAL_REPORT_COUNT       0x9
#define GLOBAL_PUSH               0xA
#define GLOBAL_POP                0xB
#define LOCAL_USAGE               0x0
#define LOCAL_USAGE_MINIMUM       0x1
#define LOCAL_USAGE_MAXIMUM       0x2
#define INPUT_CONSTANT            0x01
#define INPUT_VARIABLE            0x02
#define INPUT_RELATIVE            0x04
#define COLLECTION_APPLICATION    0x01
#define LOCAL_USAGE_MAXIMUM_COUNT 16
#define GLOBAL_STACK_DEPTH        4

#define PAGE_GENERIC_DESKTOP      0x01
#define PAGE_SIMULATION           0x02
#define PAGE_BUTTON               0x09
#define PAGE_DIGITIZER            0x0D
#define DESKTOP_POINTER           0x01
#define DESKTOP_MOUSE             0x02
#define DESKTOP_JOYSTICK          0x04
#define DESKTOP_GAMEPAD           0x05
#define DESKTOP_X                 0x30
#define DESKTOP_WHEEL             0x38
#define DESKTOP_HAT_SWITCH        0x39
#define SIMULATION_RUDDER         0xBA
#define SIMULATION_THROTTLE       0xBB
#define SIMULATION_ACCELERATOR    0xC4
#define SIMULATION_BRAKE          0xC5
#define SIMULATION_STEERING       0xC8
#define DIGITIZER_TIP_PRESSURE    0x30
#define DIGITIZER_IN_RANGE        0x32
#define DIGITIZER_TIP_SWITCH      0x42
#define DIGITIZER_BARREL_SWITCH   0x44

/* Linux input-event-codes.h */
#define ABS_THROTTLE              0x06
#define ABS_RUDDER                0x07
#define ABS_WHEEL                 0x08
#define ABS_GAS                   0x09
#define ABS_BRAKE                 0x0A
#define ABS_HAT0X                 0x10
#define ABS_HAT0Y                 0x11
#define ABS_PRESSURE              0x18
#define ABS_MAXIMUM               0x3F
#define REL_MAXIMUM               0x0F
#define KEY_MAXIMUM               0x2FF
#define BTN_MISC                  0x100
#define BTN_MOUSE                 0x110
#define BTN_JOYSTICK              0x120
#define BTN_GAMEPAD               0x130
#define BTN_TOOL_PEN              0x140
#define BTN_TOUCH                 0x14A
#define BTN_STYLUS                0x14B
#define BTN_TRIGGER_HAPPY         0x2C0
#define HAT_SWITCH_CODE         0xFFFF   /* codes[] marker: the slot is a hat switch, emitted as HAT0X + HAT0Y */

typedef struct {
    uint16_t usage_page;
    int32_t  logical_minimum;
    int32_t  logical_maximum;
    uint32_t report_size;
    uint32_t report_count;
    uint8_t  report_id;
} global_state_t;

typedef struct {
    uint32_t usages[LOCAL_USAGE_MAXIMUM_COUNT];
    int      usage_count;
    uint32_t usage_minimum;
    uint32_t usage_maximum;
    int      has_range;
} local_state_t;

typedef struct {
    hid_report_t          *report;
    hid_capability_sink_t  sink;
    void                  *context;
    uint8_t                claimed_keys[(KEY_MAXIMUM + 1) / 8];
    uint64_t               claimed_axes;
    uint16_t               claimed_relative;
    int                    mapped;
} mapping_state_t;

static uint32_t item_unsigned(const uint8_t *data, int size) {
    uint32_t value = 0;
    for (int index = 0; index < size; index++) value |= (uint32_t)data[index] << (8 * index);
    return value;
}

static int32_t item_signed(const uint8_t *data, int size) {
    uint32_t value = item_unsigned(data, size);
    if (size == 1) return (int8_t)value;
    if (size == 2) return (int16_t)value;
    return (int32_t)value;
}

/* Claims a code once per device, as hid-input does without HID_QUIRK_INCREMENT_USAGE_ON_DUPLICATE. */
static int claim(mapping_state_t *state, uint16_t type, uint16_t code) {
    if (type == EV_KEY) {
        if (code > KEY_MAXIMUM || (state->claimed_keys[code / 8] & (1u << (code % 8)))) return 0;
        state->claimed_keys[code / 8] |= (uint8_t)(1u << (code % 8));
    } else if (type == EV_ABS) {
        if (code > ABS_MAXIMUM || (state->claimed_axes & (1ull << code))) return 0;
        state->claimed_axes |= 1ull << code;
    } else {
        if (code > REL_MAXIMUM || (state->claimed_relative & (1u << code))) return 0;
        state->claimed_relative |= (uint16_t)(1u << code);
    }
    return 1;
}

static uint16_t button_code(uint32_t application, uint16_t button) {
    uint16_t index = (uint16_t)(button - 1);
    switch (application) {
    case (PAGE_GENERIC_DESKTOP << 16) | DESKTOP_GAMEPAD:  return index <= 0xF ? BTN_GAMEPAD + index : BTN_TRIGGER_HAPPY + index - 0x10;
    case (PAGE_GENERIC_DESKTOP << 16) | DESKTOP_JOYSTICK: return index <= 0xF ? BTN_JOYSTICK + index : BTN_TRIGGER_HAPPY + index - 0x10;
    case (PAGE_GENERIC_DESKTOP << 16) | DESKTOP_MOUSE:
    case (PAGE_GENERIC_DESKTOP << 16) | DESKTOP_POINTER:  return BTN_MOUSE + index;
    default:                                              return BTN_MISC + index;
    }
}

/* Linux hid-input mapping for one usage; returns 0 when the usage stays unmapped. */
static int usage_map(uint32_t application, uint32_t usage, int is_relative, uint16_t *type, uint16_t *code) {
    uint16_t page = (uint16_t)(usage >> 16), id = (uint16_t)usage;
    if (page == PAGE_BUTTON && id) { *type = EV_KEY; *code = button_code(application, id); return 1; }
    if (page == PAGE_GENERIC_DESKTOP && id >= DESKTOP_X && id <= DESKTOP_WHEEL) {
        *type = is_relative ? EV_REL : EV_ABS;
        *code = (uint16_t)(id & 0xF);
        return 1;
    }
    if (page == PAGE_GENERIC_DESKTOP && id == DESKTOP_HAT_SWITCH) { *type = EV_ABS; *code = HAT_SWITCH_CODE; return 1; }
    if (page == PAGE_SIMULATION) {
        *type = EV_ABS;
        switch (id) {
        case SIMULATION_RUDDER:      *code = ABS_RUDDER; return 1;
        case SIMULATION_THROTTLE:    *code = ABS_THROTTLE; return 1;
        case SIMULATION_ACCELERATOR: *code = ABS_GAS; return 1;
        case SIMULATION_BRAKE:       *code = ABS_BRAKE; return 1;
        case SIMULATION_STEERING:    *code = ABS_WHEEL; return 1;
        default:                     return 0;
        }
    }
    if (page == PAGE_DIGITIZER) {
        switch (id) {
        case DIGITIZER_TIP_SWITCH:    *type = EV_KEY; *code = BTN_TOUCH; return 1;
        case DIGITIZER_IN_RANGE:      *type = EV_KEY; *code = BTN_TOOL_PEN; return 1;
        case DIGITIZER_BARREL_SWITCH: *type = EV_KEY; *code = BTN_STYLUS; return 1;
        case DIGITIZER_TIP_PRESSURE:  *type = EV_ABS; *code = ABS_PRESSURE; return 1;
        default:                      return 0;
        }
    }
    return 0;
}

static int is_joystick_like(uint32_t application) {
    return application == ((PAGE_GENERIC_DESKTOP << 16) | DESKTOP_JOYSTICK) ||
           application == ((PAGE_GENERIC_DESKTOP << 16) | DESKTOP_GAMEPAD);
}

static void slot_map(mapping_state_t *state, hid_field_t *field, int slot, uint32_t usage) {
    uint16_t type, code;
    if (!usage_map(state->report->application, usage, field->is_relative, &type, &code)) return;
    if (code == HAT_SWITCH_CODE) {
        if (!claim(state, EV_ABS, ABS_HAT0X) || !claim(state, EV_ABS, ABS_HAT0Y)) return;
        if (state->sink) {
            state->sink(state->context, EV_ABS, ABS_HAT0X, -1, 1, 0, 0);
            state->sink(state->context, EV_ABS, ABS_HAT0Y, -1, 1, 0, 0);
        }
        field->previous[slot] = INT32_MIN;
    } else {
        if (!claim(state, type, code)) return;
        int32_t minimum = field->logical_minimum, maximum = field->logical_maximum;
        int joystick = type == EV_ABS && is_joystick_like(state->report->application);
        int64_t span = (int64_t)maximum - minimum;
        int32_t fuzz = joystick ? (int32_t)(span >> 8) : 0, flat = joystick ? (int32_t)(span >> 4) : 0;
        if (state->sink) state->sink(state->context, type, code, minimum, maximum, fuzz, flat);
    }
    field->types[slot] = type;
    field->codes[slot] = code;
    state->mapped++;
}

static void input_item(mapping_state_t *state, const global_state_t *global, local_state_t *local,
                       uint32_t flags, uint16_t bit_offsets[256]) {
    hid_report_t *report = state->report;
    uint32_t bits = global->report_size * global->report_count;
    uint16_t offset = bit_offsets[global->report_id];
    bit_offsets[global->report_id] = (uint16_t)(offset + bits);
    if ((flags & INPUT_CONSTANT) || !global->report_size || global->report_size > 32 || report->field_count == HID_FIELD_MAXIMUM) return;
    hid_field_t *field = &report->fields[report->field_count++];
    *field = (hid_field_t){ 0 };
    field->report_id = global->report_id;
    field->is_variable = (flags & INPUT_VARIABLE) != 0;
    field->is_relative = (flags & INPUT_RELATIVE) != 0;
    field->bit_size = (uint8_t)global->report_size;
    field->bit_offset = offset;
    field->count = (uint16_t)global->report_count;
    field->usage_page = global->usage_page;
    field->logical_minimum = global->logical_minimum;
    field->logical_maximum = global->logical_maximum;
    uint32_t first_usage = local->usage_count ? local->usages[0] : local->usage_minimum;
    field->usage_minimum = (uint16_t)first_usage;
    field->usage_page = (uint16_t)(first_usage >> 16);
    if (!field->is_variable) {
        // Array of buttons: every usage the logical range can select is a key.
        if (field->usage_page != PAGE_BUTTON) return;
        // The device sets the range; buttons past KEY_MAXIMUM cannot become keys, so the loop stops there.
        int64_t last = field->logical_maximum;
        if (last - field->logical_minimum > KEY_MAXIMUM) last = (int64_t)field->logical_minimum + KEY_MAXIMUM;
        for (int64_t value = field->logical_minimum; value <= last; value++) {
            uint16_t button = (uint16_t)(field->usage_minimum + (value - field->logical_minimum));
            uint16_t code = button_code(report->application, button);
            if (button && claim(state, EV_KEY, code) && state->sink) state->sink(state->context, EV_KEY, code, 0, 1, 0, 0);
        }
        return;
    }
    for (int slot = 0; slot < field->count && slot < HID_SLOT_MAXIMUM; slot++) {
        uint32_t usage;
        if (slot < local->usage_count) usage = local->usages[slot];
        else if (local->has_range) {
            uint32_t ranged = local->usage_minimum + (uint32_t)(slot - local->usage_count);
            usage = ranged > local->usage_maximum ? local->usage_maximum : ranged;
        } else if (local->usage_count) usage = local->usages[local->usage_count - 1];
        else break;
        slot_map(state, field, slot, usage);
    }
}

int hid_report_parse(hid_report_t *report, const uint8_t *descriptor, uint32_t length,
                     hid_capability_sink_t capability_sink, void *context) {
    mapping_state_t state = { .report = report, .sink = capability_sink, .context = context };
    uint16_t bit_offsets[256] = { 0 };
    global_state_t global = { 0 }, stack[GLOBAL_STACK_DEPTH];
    local_state_t local = { 0 };
    int stack_depth = 0, collection_depth = 0;
    report->application = 0;
    report->uses_report_ids = 0;
    report->field_count = 0;
    report->input_report_bytes = 0;

    for (uint32_t position = 0; position < length;) {
        uint8_t prefix = descriptor[position];
        if (prefix == ITEM_LONG) {
            if (position + 1 >= length) return -1;
            position += 3u + descriptor[position + 1];
            continue;
        }
        int size = (prefix & 3) == 3 ? 4 : (prefix & 3);
        int type = (prefix >> 2) & 3, tag = prefix >> 4;
        if (position + 1 + (uint32_t)size > length) return -1;
        const uint8_t *data = &descriptor[position + 1];
        position += 1u + (uint32_t)size;
        uint32_t value = item_unsigned(data, size);
        if (type == ITEM_TYPE_GLOBAL) {
            switch (tag) {
            case GLOBAL_USAGE_PAGE:      global.usage_page = (uint16_t)value; break;
            case GLOBAL_LOGICAL_MINIMUM: global.logical_minimum = item_signed(data, size); break;
            case GLOBAL_LOGICAL_MAXIMUM:
                // A non-negative minimum means the maximum is unsigned (0..255 is written as 26 FF 00 or 25 FF).
                global.logical_maximum = global.logical_minimum >= 0 ? (int32_t)value : item_signed(data, size);
                break;
            case GLOBAL_REPORT_SIZE:     global.report_size = value; break;
            case GLOBAL_REPORT_ID:       global.report_id = (uint8_t)value; report->uses_report_ids = 1; break;
            case GLOBAL_REPORT_COUNT:    global.report_count = value; break;
            case GLOBAL_PUSH:            if (stack_depth < GLOBAL_STACK_DEPTH) stack[stack_depth++] = global; break;
            case GLOBAL_POP:             if (stack_depth) global = stack[--stack_depth]; break;
            default: break;
            }
        } else if (type == ITEM_TYPE_LOCAL) {
            uint32_t usage = size == 4 ? value : ((uint32_t)global.usage_page << 16) | value;
            if (tag == LOCAL_USAGE && local.usage_count < LOCAL_USAGE_MAXIMUM_COUNT) local.usages[local.usage_count++] = usage;
            if (tag == LOCAL_USAGE_MINIMUM) { local.usage_minimum = usage; local.has_range = 1; }
            if (tag == LOCAL_USAGE_MAXIMUM) local.usage_maximum = usage;
        } else if (type == ITEM_TYPE_MAIN) {
            if (tag == MAIN_COLLECTION) {
                if (value == COLLECTION_APPLICATION && !report->application && local.usage_count) report->application = local.usages[0];
                collection_depth++;
            } else if (tag == MAIN_END_COLLECTION) {
                collection_depth--;
            } else if (tag == MAIN_INPUT) {
                input_item(&state, &global, &local, value, bit_offsets);
            }
            local = (local_state_t){ 0 };
        }
    }
    for (int report_id = 0; report_id < 256; report_id++) {
        uint32_t bytes = (bit_offsets[report_id] + 7u) / 8u + (report->uses_report_ids ? 1u : 0u);
        if (bit_offsets[report_id] && bytes > report->input_report_bytes) report->input_report_bytes = bytes;
    }
    return collection_depth == 0 ? state.mapped : -1;
}

static uint32_t bits_extract(const uint8_t *data, uint32_t length, uint32_t bit_offset, uint32_t bit_size) {
    uint32_t value = 0;
    for (uint32_t bit = 0; bit < bit_size; bit++) {
        uint32_t position = bit_offset + bit;
        if (position / 8 >= length) break;
        value |= (uint32_t)((data[position / 8] >> (position % 8)) & 1) << bit;
    }
    return value;
}

static int32_t field_value(const hid_field_t *field, uint32_t raw) {
    if (field->logical_minimum < 0 && field->bit_size < 32 && (raw & (1u << (field->bit_size - 1))))
        return (int32_t)(raw | ~((1u << field->bit_size) - 1));
    return (int32_t)raw;
}

/* Linux hidinput_hat: the logical range is spread over 8 clockwise directions from north; outside it is the centre. */
static void hat_direction(const hid_field_t *field, int32_t value, int *x, int *y) {
    static const int8_t x_of[8] = { 0, 1, 1, 1, 0, -1, -1, -1 };
    static const int8_t y_of[8] = { -1, -1, 0, 1, 1, 1, 0, -1 };
    int64_t range = (int64_t)field->logical_maximum - field->logical_minimum + 1;
    *x = *y = 0;
    if (value == INT32_MIN || value < field->logical_minimum || value > field->logical_maximum || range <= 0) return;
    int64_t direction = ((int64_t)value - field->logical_minimum) * 8 / range;
    *x = x_of[direction & 7];
    *y = y_of[direction & 7];
}

static void hat_emit(const hid_field_t *field, int32_t previous, int32_t value, hid_event_sink_t sink, void *context, int *changed) {
    int old_x, old_y, new_x, new_y;
    hat_direction(field, previous, &old_x, &old_y);
    hat_direction(field, value, &new_x, &new_y);
    if (new_x != old_x) { sink(context, EV_ABS, ABS_HAT0X, new_x); *changed = 1; }
    if (new_y != old_y) { sink(context, EV_ABS, ABS_HAT0Y, new_y); *changed = 1; }
}

static int array_contains(const int32_t *values, int count, int32_t value) {
    for (int index = 0; index < count; index++) if (values[index] == value) return 1;
    return 0;
}

static void array_decode(hid_report_t *report, hid_field_t *field, const uint8_t *data, uint32_t length,
                         hid_event_sink_t sink, void *context, int *changed) {
    int count = field->count < HID_SLOT_MAXIMUM ? field->count : HID_SLOT_MAXIMUM;
    int32_t current[HID_SLOT_MAXIMUM];
    for (int slot = 0; slot < count; slot++) {
        int32_t value = field_value(field, bits_extract(data, length, field->bit_offset + (uint32_t)slot * field->bit_size, field->bit_size));
        current[slot] = (value >= field->logical_minimum && value <= field->logical_maximum && value != 0) ? value : 0;
    }
    for (int slot = 0; slot < count; slot++) {
        if (field->previous[slot] && !array_contains(current, count, field->previous[slot])) {
            sink(context, EV_KEY, button_code(report->application, (uint16_t)(field->usage_minimum + ((int64_t)field->previous[slot] - field->logical_minimum))), 0);
            *changed = 1;
        }
    }
    for (int slot = 0; slot < count; slot++) {
        if (current[slot] && !array_contains(field->previous, count, current[slot])) {
            sink(context, EV_KEY, button_code(report->application, (uint16_t)(field->usage_minimum + ((int64_t)current[slot] - field->logical_minimum))), 1);
            *changed = 1;
        }
    }
    for (int slot = 0; slot < count; slot++) field->previous[slot] = current[slot];
}

void hid_report_decode(hid_report_t *report, const uint8_t *data, uint32_t length, hid_event_sink_t sink, void *context) {
    uint8_t report_id = 0;
    if (report->uses_report_ids) {
        if (!length) return;
        report_id = data[0];
        data++;
        length--;
    }
    int changed = 0;
    for (int index = 0; index < report->field_count; index++) {
        hid_field_t *field = &report->fields[index];
        if (field->report_id != report_id) continue;
        if (!field->is_variable) {
            if (field->usage_page == PAGE_BUTTON) array_decode(report, field, data, length, sink, context, &changed);
            continue;
        }
        for (int slot = 0; slot < field->count && slot < HID_SLOT_MAXIMUM; slot++) {
            if (!field->types[slot]) continue;
            int32_t value = field_value(field, bits_extract(data, length, field->bit_offset + (uint32_t)slot * field->bit_size, field->bit_size));
            int32_t previous = field->previous[slot];
            if (field->codes[slot] == HAT_SWITCH_CODE) {
                if (value != previous) hat_emit(field, previous, value, sink, context, &changed);
            } else if (field->types[slot] == EV_REL) {
                if (value) { sink(context, EV_REL, field->codes[slot], value); changed = 1; }
            } else if (field->types[slot] == EV_KEY) {
                if ((value != 0) != (previous != 0)) { sink(context, EV_KEY, field->codes[slot], value != 0); changed = 1; }
            } else if (value != previous) {
                sink(context, EV_ABS, field->codes[slot], value);
                changed = 1;
            }
            field->previous[slot] = value;
        }
    }
    if (changed) sink(context, EV_SYN, SYN_REPORT, 0);
}

/* ── Self-test: a DragonRise generic USB joystick (0079:0006), as Linux hid-generic maps it ── */

static const uint8_t joystick_descriptor[] = {
    0x05, 0x01, 0x09, 0x04, 0xA1, 0x01, 0xA1, 0x02, 0x75, 0x08, 0x95, 0x05, 0x15, 0x00, 0x26, 0xFF,
    0x00, 0x35, 0x00, 0x46, 0xFF, 0x00, 0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x32, 0x09, 0x35,
    0x81, 0x02, 0x75, 0x04, 0x95, 0x01, 0x25, 0x07, 0x46, 0x3B, 0x01, 0x65, 0x14, 0x09, 0x39, 0x81,
    0x42, 0x65, 0x00, 0x75, 0x01, 0x95, 0x0C, 0x25, 0x01, 0x45, 0x01, 0x05, 0x09, 0x19, 0x01, 0x29,
    0x0C, 0x81, 0x02, 0x06, 0x00, 0xFF, 0x75, 0x01, 0x95, 0x08, 0x25, 0x01, 0x45, 0x01, 0x09, 0x01,
    0x81, 0x02, 0xC0, 0xA1, 0x02, 0x75, 0x08, 0x95, 0x07, 0x46, 0xFF, 0x00, 0x26, 0xFF, 0x00, 0x09,
    0x02, 0x91, 0x02, 0xC0, 0xC0,
};

/* X left, Y down, hat east, button 1 and button 12 pressed. */
static const uint8_t joystick_sample_report[] = { 0x00, 0xFF, 0x80, 0x80, 0x80, 0x12, 0x80, 0x00 };

typedef struct {
    int axes, keys, x_range_ok, hat_range_ok;
    int x_left, y_down, hat_east, trigger, button_12, synchronised, events;
} self_test_result_t;

static void self_test_capability(void *context, uint16_t type, uint16_t code, int32_t minimum, int32_t maximum, int32_t fuzz, int32_t flat) {
    self_test_result_t *result = context;
    if (type == EV_ABS) result->axes++;
    if (type == EV_KEY) result->keys++;
    if (type == EV_ABS && code == 0 && minimum == 0 && maximum == 255 && fuzz == 0 && flat == 15) result->x_range_ok = 1;
    if (type == EV_ABS && code == ABS_HAT0X && minimum == -1 && maximum == 1) result->hat_range_ok = 1;
}

static void self_test_event(void *context, uint16_t type, uint16_t code, int32_t value) {
    self_test_result_t *result = context;
    result->events++;
    if (type == EV_ABS && code == 0 && value == 0) result->x_left = 1;
    if (type == EV_ABS && code == 1 && value == 255) result->y_down = 1;
    if (type == EV_ABS && code == ABS_HAT0X && value == 1) result->hat_east = 1;
    if (type == EV_KEY && code == BTN_JOYSTICK && value == 1) result->trigger = 1;
    if (type == EV_KEY && code == BTN_JOYSTICK + 11 && value == 1) result->button_12 = 1;
    if (type == EV_SYN && code == SYN_REPORT) result->synchronised = 1;
}

/* Hostile: a button array whose Logical Maximum is 0x7FFFFFFF; the parser must stop at KEY_MAXIMUM instead of looping 2^31 times. */
static const uint8_t hostile_descriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x09, 0x19, 0x01, 0x2A, 0xFF, 0xFF, 0x15, 0x00,
    0x27, 0xFF, 0xFF, 0xFF, 0x7F, 0x75, 0x08, 0x95, 0x06, 0x81, 0x00, 0xC0,
};

int hid_report_self_test(void) {
    static hid_report_t report;
    self_test_result_t result = { 0 };
    if (hid_report_parse(&report, hostile_descriptor, sizeof(hostile_descriptor), self_test_capability, &result) < 0 ||
        result.keys > KEY_MAXIMUM + 1) return 0;
    result = (self_test_result_t){ 0 };
    // X, Y, Z, Rz (the second Z is a duplicate and stays unmapped), the hat as HAT0X/HAT0Y, 12 buttons.
    if (hid_report_parse(&report, joystick_descriptor, sizeof(joystick_descriptor), self_test_capability, &result) != 17) return 0;
    hid_report_decode(&report, joystick_sample_report, sizeof(joystick_sample_report), self_test_event, &result);
    return result.axes == 6 && result.keys == 12 && result.x_range_ok && result.hat_range_ok && !result.x_left &&
           result.y_down && result.hat_east && result.trigger && result.button_12 && result.synchronised;
}
