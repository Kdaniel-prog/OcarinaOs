/* kernel/mm/virtual/user_memory.h — the only way kernel code reads or writes user memory (see docs/kernel/kernel-hardening.md). */
#pragma once
#include <stdint.h>

/* One past the highest user page: Linux's TASK_SIZE_MAX, so the last canonical page is never user memory. */
#define USER_SPACE_END 0x00007FFFFFFFF000ULL

/* 1 if [address, address + length) is a non-NULL range inside user space; touches nothing. */
int     user_range_valid(uint64_t address, uint64_t length);
/* 1 if IRETQ can return to the frame: user CS and SS, RIP inside user space. Checked last on every return (SEC-1). */
struct trap_frame;
int     user_register_state_valid(const struct trap_frame *frame);
/* The copies return 0, or -EFAULT (-14) when any byte is outside user space or unmapped. */
int     copy_from_user(void *destination, uint64_t user_source, uint64_t length);
int     copy_to_user(uint64_t user_destination, const void *source, uint64_t length);
int     clear_user(uint64_t user_destination, uint64_t length);
/* Copies a NUL-terminated string: its length, capacity when no NUL fits (destination not terminated), or -EFAULT. */
int64_t copy_string_from_user(char *destination, uint64_t user_source, uint64_t capacity);
/* Atomic compare-and-exchange of an aligned user word; *expected receives the old value. 0 or -EFAULT. */
int     user_compare_exchange_uint32(uint64_t user_address, uint32_t *expected, uint32_t desired);

/* One object of a fixed size, for example get_user(value, address) or put_user((uint32_t)0, address). */
#define get_user(variable, user_address) copy_from_user(&(variable), (uint64_t)(user_address), sizeof(variable))
#define put_user(value, user_address) \
    ({ __typeof__(value) put_user_value = (value); copy_to_user((uint64_t)(user_address), &put_user_value, sizeof(put_user_value)); })
