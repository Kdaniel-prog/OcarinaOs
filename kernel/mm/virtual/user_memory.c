/* kernel/mm/virtual/user_memory.c — range checks in front of the fault-tolerant copies in kernel/arch/x86_64/user_copy.asm. */
#include "user_memory.h"
#include "hal/cpu/gdt.h"
#include "hal/cpu/trap_frame.h"

#define ERRNO_FAULT 14

uint64_t user_copy_bytes(void *destination, const void *source, uint64_t length);
uint64_t user_clear_bytes(void *destination, uint64_t length);
int64_t  user_copy_string(char *destination, const char *source, uint64_t capacity);
int      user_compare_exchange_bytes4(uint32_t *word, uint32_t *expected, uint32_t desired);

int user_range_valid(uint64_t address, uint64_t length) {
    return address != 0 && address + length >= address && address + length <= USER_SPACE_END;
}

/* IRETQ to a non-canonical RIP faults in ring 0 after SWAPGS, so callers end the program instead. */
int user_register_state_valid(const trap_frame_t *frame) {
    return frame->rip < USER_SPACE_END && frame->cs == (GDT_USER_CS | 3) && frame->ss == (GDT_USER_SS | 3);
}

int copy_from_user(void *destination, uint64_t user_source, uint64_t length) {
    if (!length) return 0;
    if (!user_range_valid(user_source, length)) return -ERRNO_FAULT;
    return user_copy_bytes(destination, (const void *)user_source, length) ? -ERRNO_FAULT : 0;
}

int copy_to_user(uint64_t user_destination, const void *source, uint64_t length) {
    if (!length) return 0;
    if (!user_range_valid(user_destination, length)) return -ERRNO_FAULT;
    return user_copy_bytes((void *)user_destination, source, length) ? -ERRNO_FAULT : 0;
}

int clear_user(uint64_t user_destination, uint64_t length) {
    if (!length) return 0;
    if (!user_range_valid(user_destination, length)) return -ERRNO_FAULT;
    return user_clear_bytes((void *)user_destination, length) ? -ERRNO_FAULT : 0;
}

/* The string may end before the end of user space, so only its first byte is range-checked up front. */
int64_t copy_string_from_user(char *destination, uint64_t user_source, uint64_t capacity) {
    if (!user_range_valid(user_source, 1)) return -ERRNO_FAULT;
    uint64_t available = USER_SPACE_END - user_source;
    int64_t length = user_copy_string(destination, (const char *)user_source, capacity < available ? capacity : available);
    if (length < 0) return -ERRNO_FAULT;
    if ((uint64_t)length == available && available < capacity) return -ERRNO_FAULT;   /* ran into the end of user space */
    return length;
}

int user_compare_exchange_uint32(uint64_t user_address, uint32_t *expected, uint32_t desired) {
    if ((user_address & (sizeof(uint32_t) - 1)) || !user_range_valid(user_address, sizeof(uint32_t))) return -ERRNO_FAULT;
    return user_compare_exchange_bytes4((uint32_t *)user_address, expected, desired) ? -ERRNO_FAULT : 0;
}
