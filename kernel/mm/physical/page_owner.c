/* kernel/mm/physical/page_owner.c — the hooks that charge pages to memory cgroups; see docs/kernel/memory.md ("Memory cgroups"). */
#include "page_owner.h"
#include "pmm.h"
#include "mm/reclaim/reclaim.h"

static page_owner_hooks_t hooks;

void page_owner_set_hooks(const page_owner_hooks_t *new_hooks) { hooks = *new_hooks; }

uint32_t page_owner_charge(memory_tag_t tag) { return hooks.charge ? hooks.charge(tag) : PAGE_OWNER_NONE; }

uint32_t page_owner_charge_without_waiting(memory_tag_t tag) {
    return hooks.charge_without_waiting ? hooks.charge_without_waiting(tag) : PAGE_OWNER_NONE;
}

void page_owner_uncharge(uint32_t owner, memory_tag_t tag) { hooks.uncharge(owner, tag); }

int page_owner_reclaimable(uint64_t physical, reclaim_scope_t *scope) {
    return !scope || !hooks.reclaimable || hooks.reclaimable(pmm_page_owner(physical), scope);
}
