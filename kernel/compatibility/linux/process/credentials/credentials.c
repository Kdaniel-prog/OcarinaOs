#include "credentials.h"
#include "compatibility/linux/process/task.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define ROOT_UID 0
#define CAPABILITY_FILESYSTEM_MASK (CAPABILITY_BIT(CAP_CHOWN) | CAPABILITY_BIT(CAP_DAC_OVERRIDE) | \
    CAPABILITY_BIT(CAP_DAC_READ_SEARCH) | CAPABILITY_BIT(CAP_FOWNER) | CAPABILITY_BIT(CAP_FSETID) | \
    CAPABILITY_BIT(CAP_LINUX_IMMUTABLE) | CAPABILITY_BIT(CAP_MKNOD) | CAPABILITY_BIT(CAP_MAC_OVERRIDE))

static slab_cache_t credentials_cache = SLAB_CACHE(credentials_t);

static credential_groups_t *groups_get(credential_groups_t *groups) {
    if (groups) __atomic_add_fetch(&groups->reference_count, 1, __ATOMIC_RELAXED);
    return groups;
}

void credential_groups_put(credential_groups_t *groups) {
    if (groups && __atomic_sub_fetch(&groups->reference_count, 1, __ATOMIC_ACQ_REL) == 0) kfree(groups);
}

static void sift_down(uint32_t *values, uint32_t root, uint32_t count) {
    for (uint32_t child; (child = 2 * root + 1) < count; root = child) {
        if (child + 1 < count && values[child + 1] > values[child]) child++;
        if (values[root] >= values[child]) return;
        uint32_t swapped = values[root];
        values[root] = values[child];
        values[child] = swapped;
    }
}

/* Heap sort: O(n log n) without extra memory, like Linux groups_sort. */
static void identifiers_sort(uint32_t *values, uint32_t count) {
    for (uint32_t root = count / 2; root-- > 0; ) sift_down(values, root, count);
    for (uint32_t end = count; end-- > 1; ) {
        uint32_t largest = values[0];
        values[0] = values[end];
        values[end] = largest;
        sift_down(values, 0, end);
    }
}

credential_groups_t *credential_groups_create(const uint32_t *identifiers, uint32_t count) {
    credential_groups_t *groups = kmalloc(sizeof(credential_groups_t) + (uint64_t)count * sizeof(uint32_t));
    if (!groups) return NULL;
    groups->reference_count = 1;
    groups->count = count;
    memory_copy(groups->identifiers, identifiers, (uint64_t)count * sizeof(uint32_t));
    identifiers_sort(groups->identifiers, count);
    return groups;
}

credentials_t *credentials_create_root(void) {
    credentials_t *credentials = slab_allocate(&credentials_cache);
    if (!credentials) return NULL;
    memory_set(credentials, 0, sizeof(*credentials));
    credentials->reference_count = 1;
    credentials->permitted = credentials->effective = credentials->bounding = CAPABILITY_ALL;
    credentials->groups = credential_groups_create(NULL, 0);
    if (!credentials->groups) { kfree(credentials); return NULL; }
    return credentials;
}

credentials_t *credentials_get(credentials_t *credentials) {
    __atomic_add_fetch(&credentials->reference_count, 1, __ATOMIC_RELAXED);
    return credentials;
}

void credentials_put(credentials_t *credentials) {
    if (!credentials || __atomic_sub_fetch(&credentials->reference_count, 1, __ATOMIC_ACQ_REL) != 0) return;
    credential_groups_put(credentials->groups);
    kfree(credentials);
}

credentials_t *credentials_copy(const credentials_t *credentials) {
    credentials_t *copy = slab_allocate(&credentials_cache);
    if (!copy) return NULL;
    *copy = *credentials;
    copy->reference_count = 1;
    groups_get(copy->groups);
    return copy;
}

int credentials_capable(const credentials_t *credentials, int capability) {
    return (credentials->effective & CAPABILITY_BIT(capability)) != 0;
}

int credentials_in_group(const credentials_t *credentials, uint32_t gid) {
    if (credentials->fsgid == gid) return 1;
    const credential_groups_t *groups = credentials->groups;
    uint32_t low = 0, high = groups->count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (groups->identifiers[middle] == gid) return 1;
        if (groups->identifiers[middle] < gid) low = middle + 1;
        else high = middle;
    }
    return 0;
}

static int any_root_uid(const credentials_t *credentials) {
    return credentials->uid == ROOT_UID || credentials->euid == ROOT_UID || credentials->suid == ROOT_UID;
}

/* Linux cap_emulate_setxuid: leaving every root UID clears the capabilities, unless SECBIT_KEEP_CAPS keeps permitted. */
static void emulate_setxuid(credentials_t *new_credentials, const credentials_t *old) {
    if (any_root_uid(old) && !any_root_uid(new_credentials)) {
        if (!(new_credentials->securebits & SECBIT_KEEP_CAPS)) new_credentials->permitted = new_credentials->effective = 0;
        new_credentials->ambient = 0;
    }
    if (old->euid == ROOT_UID && new_credentials->euid != ROOT_UID) new_credentials->effective = 0;
    if (old->euid != ROOT_UID && new_credentials->euid == ROOT_UID) new_credentials->effective = new_credentials->permitted;
}

void credentials_fix_setuid(credentials_t *new_credentials, const credentials_t *old, int filesystem_only) {
    if (new_credentials->securebits & SECBIT_NO_SETUID_FIXUP) return;
    if (!filesystem_only) { emulate_setxuid(new_credentials, old); return; }
    if (old->fsuid == ROOT_UID && new_credentials->fsuid != ROOT_UID)
        new_credentials->effective &= ~CAPABILITY_FILESYSTEM_MASK;
    if (old->fsuid != ROOT_UID && new_credentials->fsuid == ROOT_UID)
        new_credentials->effective |= new_credentials->permitted & CAPABILITY_FILESYSTEM_MASK;
}

const credentials_t *current_credentials(void) { return linux_current_thread()->credentials; }

int capable(int capability) { return credentials_capable(current_credentials(), capability); }
