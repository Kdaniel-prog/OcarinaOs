#pragma once
#include <stdint.h>
/* Linux credentials: user and group IDs, supplementary groups, capability sets. See docs/kernel/kernel-hardening.md ("Credentials"). */

#define CAP_CHOWN            0
#define CAP_DAC_OVERRIDE     1
#define CAP_DAC_READ_SEARCH  2
#define CAP_FOWNER           3
#define CAP_FSETID           4
#define CAP_KILL             5
#define CAP_SETGID           6
#define CAP_SETUID           7
#define CAP_SETPCAP          8
#define CAP_LINUX_IMMUTABLE  9
#define CAP_NET_ADMIN        12
#define CAP_NET_RAW          13
#define CAP_IPC_LOCK         14
#define CAP_SYS_RAWIO        17
#define CAP_SYS_PTRACE       19
#define CAP_SYS_ADMIN        21
#define CAP_SYS_BOOT         22
#define CAP_SYS_NICE         23
#define CAP_SYS_RESOURCE     24
#define CAP_SYS_TIME         25
#define CAP_MKNOD            27
#define CAP_MAC_OVERRIDE     32
#define CAP_LAST_CAP         40
#define CAPABILITY_ALL       ((1ULL << (CAP_LAST_CAP + 1)) - 1)
#define CAPABILITY_BIT(capability) (1ULL << (capability))

#define SECBIT_NOROOT                 (1U << 0)
#define SECBIT_NO_SETUID_FIXUP        (1U << 2)
#define SECBIT_KEEP_CAPS              (1U << 4)
#define SECBIT_NO_CAP_AMBIENT_RAISE   (1U << 6)
#define SECURE_ALL_BITS               0x55U
#define SECURE_ALL_LOCKS              (SECURE_ALL_BITS << 1)

#define ID_UNCHANGED  0xFFFFFFFFU   /* -1 in set*id: keep this ID */
#define NGROUPS_MAX   65536

/* Supplementary groups, sorted ascending for binary search; shared and read-only once published. */
typedef struct credential_groups {
    int      reference_count;
    uint32_t count;
    uint32_t identifiers[];
} credential_groups_t;

/* Immutable once installed in a thread: changes copy (credentials_copy) and install the copy (Linux prepare/commit_creds). */
typedef struct credentials {
    int                  reference_count;
    uint32_t             uid, euid, suid, fsuid;
    uint32_t             gid, egid, sgid, fsgid;
    credential_groups_t *groups;
    uint64_t             inheritable, permitted, effective, bounding, ambient;
    uint32_t             securebits;
} credentials_t;

/* Root with every capability: the credentials of init. */
credentials_t *credentials_create_root(void);
credentials_t *credentials_get(credentials_t *credentials);
void           credentials_put(credentials_t *credentials);
/* A private, writable copy with its own reference; NULL when out of memory. */
credentials_t *credentials_copy(const credentials_t *credentials);

int            credentials_capable(const credentials_t *credentials, int capability);
/* fsgid or one of the supplementary groups (Linux in_group_p). */
int            credentials_in_group(const credentials_t *credentials, uint32_t gid);
/* Sorted copy of count group IDs (Linux groups_sort); NULL when out of memory. */
credential_groups_t *credential_groups_create(const uint32_t *identifiers, uint32_t count);
void           credential_groups_put(credential_groups_t *groups);

/* Linux cap_task_fix_setuid for set*uid and setfsuid: capabilities follow the root UIDs unless SECBIT_NO_SETUID_FIXUP. */
void           credentials_fix_setuid(credentials_t *new_credentials, const credentials_t *old, int filesystem_only);

/* The credentials of the calling thread and capable() on them. */
const credentials_t *current_credentials(void);
int            capable(int capability);
