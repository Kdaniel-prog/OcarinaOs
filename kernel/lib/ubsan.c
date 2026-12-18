/* kernel/lib/ubsan.c — runtime of GCC -fsanitize=undefined: one "[UBSAN] <kind> at <file>:<line>" line per site, then execution continues (docs/testing.md). */
#include <stdint.h>
#include "hal/platform/serial.h"
#include "core/panic/panic.h"

#define REPORTED_BIT 0x80000000u   /* set in the site's column once it is printed, like Linux lib/ubsan.c */

struct source_location {
    const char *file;
    uint32_t    line;
    uint32_t    column;
};

struct ubsan_data {
    struct source_location location;
};

struct type_mismatch_data {
    struct source_location location;
    void                  *type;
    unsigned char          log_alignment;
    unsigned char          check_kind;
};

static void report(struct source_location *location, const char *kind) {
    if (__atomic_fetch_or(&location->column, REPORTED_BIT, __ATOMIC_RELAXED) & REPORTED_BIT) return;
    serial_puts("[UBSAN] ");
    serial_puts(kind);
    serial_puts(" at ");
    serial_puts(location->file);
    serial_putc(':');
    serial_put_decimal(location->line);
    serial_puts("\n");
}

/* The compiler calls these by name; the prototype first keeps Sparse from asking for static. */
#define UBSAN_HANDLER(name, kind) \
    void __ubsan_handle_##name(struct ubsan_data *data); \
    void __ubsan_handle_##name(struct ubsan_data *data) { report(&data->location, kind); }

UBSAN_HANDLER(add_overflow, "signed integer overflow in addition")
UBSAN_HANDLER(sub_overflow, "signed integer overflow in subtraction")
UBSAN_HANDLER(mul_overflow, "signed integer overflow in multiplication")
UBSAN_HANDLER(negate_overflow, "signed integer overflow in negation")
UBSAN_HANDLER(divrem_overflow, "division by zero or overflow")
UBSAN_HANDLER(shift_out_of_bounds, "shift exponent or value out of range")
UBSAN_HANDLER(out_of_bounds, "array index out of bounds")
UBSAN_HANDLER(load_invalid_value, "load of a value that is not valid for its type")
UBSAN_HANDLER(nonnull_arg, "null pointer passed as a nonnull argument")
UBSAN_HANDLER(pointer_overflow, "pointer arithmetic overflow")
UBSAN_HANDLER(vla_bound_not_positive, "variable length array bound not positive")
UBSAN_HANDLER(invalid_builtin, "builtin called with an invalid argument")
UBSAN_HANDLER(alignment_assumption, "alignment assumption violated")

void __ubsan_handle_type_mismatch_v1(struct type_mismatch_data *data, uintptr_t pointer);
void __ubsan_handle_type_mismatch_v1(struct type_mismatch_data *data, uintptr_t pointer) {
    const char *kind = "access with the wrong size";
    if (!pointer) kind = "null pointer dereference";
    else if (pointer & ((1ull << data->log_alignment) - 1)) kind = "misaligned access";
    report(&data->location, kind);
}

void __ubsan_handle_builtin_unreachable(struct ubsan_data *data);
void __ubsan_handle_builtin_unreachable(struct ubsan_data *data) {
    report(&data->location, "unreachable code reached");
    kernel_panic("UBSAN: unreachable code reached");
}
