/* kernel/mm/virtual/kernel_stack.h — kernel stacks in their own virtual range, each below unmapped guard pages (see docs/kernel/memory.md). */
#pragma once
#include <stdint.h>

#define KERNEL_STACK_PAGES 4
#define KERNEL_STACK_SIZE  (KERNEL_STACK_PAGES * 4096ULL)

/* Reserves the range's top-level page-table entry; before the first page map is copied from kernel_pagemap. */
void  kernel_stack_initialize(void);
/* A mapped 16 KiB stack; returns its top (the initial RSP), or NULL when out of memory. */
void *kernel_stack_allocate(void);
/* Unmaps and frees a stack returned by kernel_stack_allocate; interrupts must be on (it may wait for a TLB shootdown). */
void  kernel_stack_free(void *stack_top);
/* Set by the stack self-test: the overflow report then also prints OCARINA-STACK-GUARD-OK. */
extern volatile int kernel_stack_overflow_expected;
/* 1 if address lies in the guard pages below some kernel stack: the stack overflowed. */
int   kernel_stack_guard_hit(uint64_t address);
