/* kernel/mm/physical/page_owner.h — which memory cgroup a user or page-cache page is charged to; see docs/kernel/memory.md ("Memory cgroups"). */
#pragma once
#include <stdint.h>
#include "mm/heap/memory_tag.h"

#define PAGE_OWNER_NONE     0u            /* not charged: kernel memory, or a process in the root cgroup */
#define PAGE_OWNER_REFUSED  UINT32_MAX    /* charge: the cgroup is over its limit and nothing could be freed or killed */

struct reclaim_scope;

/* Registered by the Linux personality's memory controller; without it no page is charged. */
typedef struct page_owner_hooks {
    /* Before a page is allocated for the calling process: may reclaim, throttle or kill inside the cgroup; the owner to record. */
    uint32_t (*charge)(memory_tag_t tag);
    /* Same without reclaim, throttling or killing: PAGE_OWNER_REFUSED when only that would make room. */
    uint32_t (*charge_without_waiting)(memory_tag_t tag);
    /* The page of owner is freed (any context; counters only). */
    void     (*uncharge)(uint32_t owner, memory_tag_t tag);
    /* Whether reclaim working for scope may take a page of owner (inside the scope's cgroup, and not protected). */
    int      (*reclaimable)(uint32_t owner, struct reclaim_scope *scope);
} page_owner_hooks_t;

void     page_owner_set_hooks(const page_owner_hooks_t *hooks);
uint32_t page_owner_charge(memory_tag_t tag);
uint32_t page_owner_charge_without_waiting(memory_tag_t tag);
void     page_owner_uncharge(uint32_t owner, memory_tag_t tag);
/* The page at physical may be reclaimed for scope; always 1 without hooks. */
int      page_owner_reclaimable(uint64_t physical, struct reclaim_scope *scope);
