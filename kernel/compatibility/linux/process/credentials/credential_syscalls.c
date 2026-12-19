/* kernel/compatibility/linux/process/credentials/credential_syscalls.c — user and group IDs, groups, capabilities (Linux kernel/sys.c, capability.c, commoncap.c). */
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/process/process_lock.h"
#include "mm/heap/heap.h"
#include "sched/sched.h"
#include <stddef.h>

#define LINUX_CAPABILITY_VERSION_1 0x19980330U
#define LINUX_CAPABILITY_VERSION_2 0x20071026U
#define LINUX_CAPABILITY_VERSION_3 0x20080522U
#define PR_GET_KEEPCAPS        7
#define PR_SET_KEEPCAPS        8
#define PR_CAPBSET_READ        23
#define PR_CAPBSET_DROP        24
#define PR_GET_SECUREBITS      27
#define PR_SET_SECUREBITS      28
#define PR_SET_NO_NEW_PRIVS    38
#define PR_GET_NO_NEW_PRIVS    39
#define PR_CAP_AMBIENT         47
#define PR_CAP_AMBIENT_IS_SET    1
#define PR_CAP_AMBIENT_RAISE     2
#define PR_CAP_AMBIENT_LOWER     3
#define PR_CAP_AMBIENT_CLEAR_ALL 4
#define SECBIT_KEEP_CAPS_LOCKED  (SECBIT_KEEP_CAPS << 1)

typedef struct capability_header { uint32_t version; int32_t pid; } capability_header_t;
typedef struct capability_data { uint32_t effective, permitted, inheritable; } capability_data_t;

typedef enum { SETID_REAL_EFFECTIVE, SETID_REAL_EFFECTIVE_SAVED } setid_kind_t;

/* A writable copy of the caller's credentials; the caller installs it with linux_credentials_commit or drops it. */
static credentials_t *credentials_prepare(void) { return credentials_copy(current_credentials()); }

static int64_t credentials_install(credentials_t *new_credentials) {
    linux_credentials_commit(new_credentials);
    return 0;
}

static int64_t credentials_discard(credentials_t *new_credentials, int64_t error) {
    credentials_put(new_credentials);
    return error;
}

/* ── Queries ───────────────────────────────────────────────────────────── */

static int64_t sys_getuid(void)  { return current_credentials()->uid; }
static int64_t sys_geteuid(void) { return current_credentials()->euid; }
static int64_t sys_getgid(void)  { return current_credentials()->gid; }
static int64_t sys_getegid(void) { return current_credentials()->egid; }

/* Stores real, effective and saved ID in that order and stops at the first fault, like Linux. */
static int64_t store_three_ids(const uint32_t identifiers[3], uint64_t real, uint64_t effective, uint64_t saved) {
    int result = put_user(identifiers[0], real);
    if (result == 0) result = put_user(identifiers[1], effective);
    if (result == 0) result = put_user(identifiers[2], saved);
    return result;
}

static int64_t sys_getresuid(uint64_t real, uint64_t effective, uint64_t saved) {
    const credentials_t *credentials = current_credentials();
    const uint32_t identifiers[3] = { credentials->uid, credentials->euid, credentials->suid };
    return store_three_ids(identifiers, real, effective, saved);
}

static int64_t sys_getresgid(uint64_t real, uint64_t effective, uint64_t saved) {
    const credentials_t *credentials = current_credentials();
    const uint32_t identifiers[3] = { credentials->gid, credentials->egid, credentials->sgid };
    return store_three_ids(identifiers, real, effective, saved);
}

/* ── User IDs ──────────────────────────────────────────────────────────── */

static int64_t sys_setuid(uint32_t uid) {
    if (uid == ID_UNCHANGED) return -EINVAL;
    const credentials_t *old = current_credentials();
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return -ENOMEM;
    if (credentials_capable(old, CAP_SETUID)) new_credentials->uid = new_credentials->suid = uid;
    else if (uid != old->uid && uid != old->suid) return credentials_discard(new_credentials, -EPERM);
    new_credentials->euid = new_credentials->fsuid = uid;
    credentials_fix_setuid(new_credentials, old, 0);
    return credentials_install(new_credentials);
}

static int64_t sys_setreuid(uint32_t real, uint32_t effective) {
    const credentials_t *old = current_credentials();
    int privileged = credentials_capable(old, CAP_SETUID);
    if (real != ID_UNCHANGED && real != old->uid && real != old->euid && !privileged) return -EPERM;
    if (effective != ID_UNCHANGED && effective != old->uid && effective != old->euid && effective != old->suid && !privileged)
        return -EPERM;
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return -ENOMEM;
    if (real != ID_UNCHANGED) new_credentials->uid = real;
    if (effective != ID_UNCHANGED) new_credentials->euid = effective;
    if (real != ID_UNCHANGED || (effective != ID_UNCHANGED && effective != old->uid)) new_credentials->suid = new_credentials->euid;
    new_credentials->fsuid = new_credentials->euid;
    credentials_fix_setuid(new_credentials, old, 0);
    return credentials_install(new_credentials);
}

/* An unprivileged caller may only pick one of its current real, effective or saved IDs. */
static int id_allowed(uint32_t identifier, const uint32_t current[3]) {
    return identifier == ID_UNCHANGED || identifier == current[0] || identifier == current[1] || identifier == current[2];
}

static int64_t sys_setresuid(uint32_t real, uint32_t effective, uint32_t saved) {
    const credentials_t *old = current_credentials();
    const uint32_t current[3] = { old->uid, old->euid, old->suid };
    if (!credentials_capable(old, CAP_SETUID) &&
        (!id_allowed(real, current) || !id_allowed(effective, current) || !id_allowed(saved, current))) return -EPERM;
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return -ENOMEM;
    if (real != ID_UNCHANGED) new_credentials->uid = real;
    if (effective != ID_UNCHANGED) new_credentials->euid = effective;
    if (saved != ID_UNCHANGED) new_credentials->suid = saved;
    new_credentials->fsuid = new_credentials->euid;
    credentials_fix_setuid(new_credentials, old, 0);
    return credentials_install(new_credentials);
}

/* Returns the previous filesystem UID whether or not the change is allowed, like Linux. */
static int64_t sys_setfsuid(uint32_t uid) {
    const credentials_t *old = current_credentials();
    uint32_t previous = old->fsuid;
    const uint32_t current[3] = { old->uid, old->euid, old->suid };
    if (uid == ID_UNCHANGED || uid == previous) return previous;
    if (!id_allowed(uid, current) && !credentials_capable(old, CAP_SETUID)) return previous;
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return previous;
    new_credentials->fsuid = uid;
    credentials_fix_setuid(new_credentials, old, 1);
    credentials_install(new_credentials);
    return previous;
}

/* ── Group IDs ─────────────────────────────────────────────────────────── */

static int64_t sys_setgid(uint32_t gid) {
    if (gid == ID_UNCHANGED) return -EINVAL;
    const credentials_t *old = current_credentials();
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return -ENOMEM;
    if (credentials_capable(old, CAP_SETGID)) new_credentials->gid = new_credentials->sgid = gid;
    else if (gid != old->gid && gid != old->sgid) return credentials_discard(new_credentials, -EPERM);
    new_credentials->egid = new_credentials->fsgid = gid;
    return credentials_install(new_credentials);
}

static int64_t sys_setregid(uint32_t real, uint32_t effective) {
    const credentials_t *old = current_credentials();
    int privileged = credentials_capable(old, CAP_SETGID);
    if (real != ID_UNCHANGED && real != old->gid && real != old->egid && !privileged) return -EPERM;
    if (effective != ID_UNCHANGED && effective != old->gid && effective != old->egid && effective != old->sgid && !privileged)
        return -EPERM;
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return -ENOMEM;
    if (real != ID_UNCHANGED) new_credentials->gid = real;
    if (effective != ID_UNCHANGED) new_credentials->egid = effective;
    if (real != ID_UNCHANGED || (effective != ID_UNCHANGED && effective != old->gid)) new_credentials->sgid = new_credentials->egid;
    new_credentials->fsgid = new_credentials->egid;
    return credentials_install(new_credentials);
}

static int64_t sys_setresgid(uint32_t real, uint32_t effective, uint32_t saved) {
    const credentials_t *old = current_credentials();
    const uint32_t current[3] = { old->gid, old->egid, old->sgid };
    if (!credentials_capable(old, CAP_SETGID) &&
        (!id_allowed(real, current) || !id_allowed(effective, current) || !id_allowed(saved, current))) return -EPERM;
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return -ENOMEM;
    if (real != ID_UNCHANGED) new_credentials->gid = real;
    if (effective != ID_UNCHANGED) new_credentials->egid = effective;
    if (saved != ID_UNCHANGED) new_credentials->sgid = saved;
    new_credentials->fsgid = new_credentials->egid;
    return credentials_install(new_credentials);
}

static int64_t sys_setfsgid(uint32_t gid) {
    const credentials_t *old = current_credentials();
    uint32_t previous = old->fsgid;
    const uint32_t current[3] = { old->gid, old->egid, old->sgid };
    if (gid == ID_UNCHANGED || gid == previous) return previous;
    if (!id_allowed(gid, current) && !credentials_capable(old, CAP_SETGID)) return previous;
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return previous;
    new_credentials->fsgid = gid;
    credentials_install(new_credentials);
    return previous;
}

static int64_t sys_getgroups(int32_t size, uint64_t list) {
    if (size < 0) return -EINVAL;
    const credential_groups_t *groups = current_credentials()->groups;
    if (!size) return groups->count;
    if ((uint32_t)size < groups->count) return -EINVAL;
    if (copy_to_user(list, groups->identifiers, (uint64_t)groups->count * sizeof(uint32_t)) < 0) return -EFAULT;
    return groups->count;
}

static int64_t sys_setgroups(int32_t size, uint64_t list) {
    if (!capable(CAP_SETGID)) return -EPERM;
    if ((uint32_t)size > NGROUPS_MAX) return -EINVAL;
    uint32_t count = (uint32_t)size;
    uint32_t *identifiers = count ? kmalloc((uint64_t)count * sizeof(uint32_t)) : NULL;
    if (count && !identifiers) return -ENOMEM;
    if (count && copy_from_user(identifiers, list, (uint64_t)count * sizeof(uint32_t)) < 0) { kfree(identifiers); return -EFAULT; }
    credential_groups_t *groups = credential_groups_create(identifiers, count);
    kfree(identifiers);
    credentials_t *new_credentials = groups ? credentials_prepare() : NULL;
    if (!new_credentials) { credential_groups_put(groups); return -ENOMEM; }
    credential_groups_put(new_credentials->groups);
    new_credentials->groups = groups;
    return credentials_install(new_credentials);
}

/* ── capget / capset ───────────────────────────────────────────────────── */

/* Linux cap_validate_magic: an unknown version is answered with version 3 and EINVAL. */
static int capability_words(uint64_t header_address, uint32_t *words) {
    uint32_t version;
    if (get_user(version, header_address) < 0) return -EFAULT;
    if (version == LINUX_CAPABILITY_VERSION_1) { *words = 1; return 0; }
    if (version == LINUX_CAPABILITY_VERSION_2 || version == LINUX_CAPABILITY_VERSION_3) { *words = 2; return 0; }
    if (put_user(LINUX_CAPABILITY_VERSION_3, header_address) < 0) return -EFAULT;
    return -EINVAL;
}

static void capability_data_fill(capability_data_t data[2], const credentials_t *credentials) {
    for (uint32_t word = 0; word < 2; word++) {
        data[word].effective   = (uint32_t)(credentials->effective >> (32 * word));
        data[word].permitted   = (uint32_t)(credentials->permitted >> (32 * word));
        data[word].inheritable = (uint32_t)(credentials->inheritable >> (32 * word));
    }
}

/* Another thread's credentials are read under the process lock, which it replaces them under. */
static int64_t sys_capget(uint64_t header_address, uint64_t data_address) {
    uint32_t words;
    int result = capability_words(header_address, &words);
    if (!data_address || result < 0) return !data_address && result == -EINVAL ? 0 : result;
    int32_t pid;
    if (get_user(pid, header_address + sizeof(uint32_t)) < 0) return -EFAULT;
    if (pid < 0) return -EINVAL;
    capability_data_t data[2];
    process_lock_acquire();
    linux_thread_t *thread = pid && pid != (int32_t)sched_current()->tid ? linux_thread_find(pid) : linux_current_thread();
    if (thread) capability_data_fill(data, thread->credentials);
    process_lock_release();
    if (!thread) return -ESRCH;
    return copy_to_user(data_address, data, words * sizeof(capability_data_t));
}

static uint64_t capability_set(uint32_t low, uint32_t high) { return ((uint64_t)high << 32 | low) & CAPABILITY_ALL; }

/* Linux cap_capset: inheritable within inheritable|permitted (unless CAP_SETPCAP) and the bounding set, no new permitted bits. */
static int capset_allowed(const credentials_t *old, uint64_t effective, uint64_t permitted, uint64_t inheritable) {
    if (!credentials_capable(old, CAP_SETPCAP) && (inheritable & ~(old->inheritable | old->permitted))) return 0;
    if (inheritable & ~(old->inheritable | old->bounding)) return 0;
    return !(permitted & ~old->permitted) && !(effective & ~permitted);
}

static int64_t sys_capset(uint64_t header_address, uint64_t data_address) {
    uint32_t words;
    int result = capability_words(header_address, &words);
    if (result < 0) return result;
    int32_t pid;
    if (get_user(pid, header_address + sizeof(uint32_t)) < 0) return -EFAULT;
    if (pid != 0 && pid != (int32_t)sched_current()->tid) return -EPERM;
    capability_data_t data[2] = { 0 };
    if (copy_from_user(data, data_address, words * sizeof(capability_data_t)) < 0) return -EFAULT;
    uint64_t effective   = capability_set(data[0].effective, data[1].effective);
    uint64_t permitted   = capability_set(data[0].permitted, data[1].permitted);
    uint64_t inheritable = capability_set(data[0].inheritable, data[1].inheritable);
    if (!capset_allowed(current_credentials(), effective, permitted, inheritable)) return -EPERM;
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return -ENOMEM;
    new_credentials->effective = effective;
    new_credentials->permitted = permitted;
    new_credentials->inheritable = inheritable;
    new_credentials->ambient &= permitted & inheritable;
    return credentials_install(new_credentials);
}

/* ── prctl options on credentials (Linux cap_task_prctl) ───────────────── */

static int capability_valid(uint64_t capability) { return capability <= CAP_LAST_CAP; }

static int64_t securebits_set(uint64_t bits) {
    const credentials_t *old = current_credentials();
    uint32_t locks = old->securebits & SECURE_ALL_LOCKS;
    if (((locks >> 1) & (old->securebits ^ bits)) || (locks & ~bits) || (bits & ~(uint64_t)(SECURE_ALL_LOCKS | SECURE_ALL_BITS)) ||
        !credentials_capable(old, CAP_SETPCAP)) return -EPERM;
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return -ENOMEM;
    new_credentials->securebits = (uint32_t)bits;
    return credentials_install(new_credentials);
}

static int64_t keep_capabilities_set(const prctl_arguments_t *arguments) {
    if (arguments->argument2 > 1 || arguments->argument3 || arguments->argument4 || arguments->argument5) return -EINVAL;
    if (current_credentials()->securebits & SECBIT_KEEP_CAPS_LOCKED) return -EPERM;
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return -ENOMEM;
    if (arguments->argument2) new_credentials->securebits |= SECBIT_KEEP_CAPS;
    else new_credentials->securebits &= ~SECBIT_KEEP_CAPS;
    return credentials_install(new_credentials);
}

static int64_t bounding_set_drop(uint64_t capability) {
    if (!capable(CAP_SETPCAP)) return -EPERM;
    if (!capability_valid(capability)) return -EINVAL;
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return -ENOMEM;
    new_credentials->bounding &= ~CAPABILITY_BIT(capability);
    return credentials_install(new_credentials);
}

static int64_t ambient_change(const prctl_arguments_t *arguments) {
    const credentials_t *old = current_credentials();
    uint64_t operation = arguments->argument2, capability = arguments->argument3;
    if (operation == PR_CAP_AMBIENT_CLEAR_ALL && (arguments->argument3 | arguments->argument4 | arguments->argument5)) return -EINVAL;
    if (operation != PR_CAP_AMBIENT_CLEAR_ALL) {
        if (!capability_valid(capability) || arguments->argument4 || arguments->argument5) return -EINVAL;
        if (operation == PR_CAP_AMBIENT_IS_SET) return (old->ambient & CAPABILITY_BIT(capability)) != 0;
        if (operation != PR_CAP_AMBIENT_RAISE && operation != PR_CAP_AMBIENT_LOWER) return -EINVAL;
        if (operation == PR_CAP_AMBIENT_RAISE && (!(old->permitted & old->inheritable & CAPABILITY_BIT(capability)) ||
                                                   (old->securebits & SECBIT_NO_CAP_AMBIENT_RAISE))) return -EPERM;
    }
    credentials_t *new_credentials = credentials_prepare();
    if (!new_credentials) return -ENOMEM;
    if (operation == PR_CAP_AMBIENT_CLEAR_ALL) new_credentials->ambient = 0;
    else if (operation == PR_CAP_AMBIENT_RAISE) new_credentials->ambient |= CAPABILITY_BIT(capability);
    else new_credentials->ambient &= ~CAPABILITY_BIT(capability);
    return credentials_install(new_credentials);
}

static int64_t no_new_privileges(const prctl_arguments_t *arguments, int set) {
    if ((set ? arguments->argument2 != 1 : arguments->argument2 != 0) ||
        arguments->argument3 || arguments->argument4 || arguments->argument5) return -EINVAL;
    linux_thread_t *self = linux_current_thread();
    if (set) self->no_new_privileges = 1;
    return set ? 0 : self->no_new_privileges;
}

int64_t linux_credentials_prctl(const prctl_arguments_t *arguments) {
    const credentials_t *credentials = current_credentials();
    switch (arguments->option) {
    case PR_GET_KEEPCAPS:     return (credentials->securebits & SECBIT_KEEP_CAPS) != 0;
    case PR_SET_KEEPCAPS:     return keep_capabilities_set(arguments);
    case PR_GET_SECUREBITS:   return credentials->securebits;
    case PR_SET_SECUREBITS:   return securebits_set(arguments->argument2);
    case PR_CAPBSET_READ:
        return capability_valid(arguments->argument2) ? (credentials->bounding & CAPABILITY_BIT(arguments->argument2)) != 0 : -EINVAL;
    case PR_CAPBSET_DROP:     return bounding_set_drop(arguments->argument2);
    case PR_CAP_AMBIENT:      return ambient_change(arguments);
    case PR_SET_NO_NEW_PRIVS: return no_new_privileges(arguments, 1);
    case PR_GET_NO_NEW_PRIVS: return no_new_privileges(arguments, 0);
    default:                  return -EINVAL;
    }
}

void linux_register_credential_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 102, sys_getuid);
    SYSCALL(table, 104, sys_getgid);
    SYSCALL(table, 105, sys_setuid);
    SYSCALL(table, 106, sys_setgid);
    SYSCALL(table, 107, sys_geteuid);
    SYSCALL(table, 108, sys_getegid);
    SYSCALL(table, 113, sys_setreuid);
    SYSCALL(table, 114, sys_setregid);
    SYSCALL(table, 115, sys_getgroups);
    SYSCALL(table, 116, sys_setgroups);
    SYSCALL(table, 117, sys_setresuid);
    SYSCALL(table, 118, sys_getresuid);
    SYSCALL(table, 119, sys_setresgid);
    SYSCALL(table, 120, sys_getresgid);
    SYSCALL(table, 122, sys_setfsuid);
    SYSCALL(table, 123, sys_setfsgid);
    SYSCALL(table, 125, sys_capget);
    SYSCALL(table, 126, sys_capset);
}
