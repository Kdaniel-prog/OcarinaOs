#include "file_permissions.h"
#include "compatibility/linux/process/task.h"

#define MODE_SET_USER_ID    04000
#define MODE_SET_GROUP_ID   02000
#define MODE_STICKY         01000
#define MODE_GROUP_EXECUTE  00010
#define MODE_ANY_EXECUTE    00111
#define OWNER_SHIFT         6
#define GROUP_SHIFT         3
#define ACCESS_BITS         7

/* Owner, group or other bits of the mode, chosen by fsuid and the groups (Linux acl_permission_check). */
static int class_bits(const credentials_t *credentials, const vnode_t *vnode, uint32_t mode) {
    if (credentials->fsuid == vnode->uid) return (int)(mode >> OWNER_SHIFT) & ACCESS_BITS;
    if (credentials_in_group(credentials, vnode->gid)) return (int)(mode >> GROUP_SHIFT) & ACCESS_BITS;
    return (int)mode & ACCESS_BITS;
}

/* Linux generic_permission: the mode bits, then CAP_DAC_READ_SEARCH and CAP_DAC_OVERRIDE. */
static int linux_permission(const vnode_t *vnode, int mask) {
    if (!linux_current_thread()) return 0;
    const credentials_t *credentials = current_credentials();
    uint32_t mode = vfs_vnode_mode(vnode);
    mask &= VFS_MAY_READ | VFS_MAY_WRITE | VFS_MAY_EXEC;
    if (!(mask & ~class_bits(credentials, vnode, mode))) return 0;
    int read_search = credentials_capable(credentials, CAP_DAC_READ_SEARCH);
    int dac_override = credentials_capable(credentials, CAP_DAC_OVERRIDE);
    if (vnode->type == VFS_TYPE_DIR) return (!(mask & VFS_MAY_WRITE) && read_search) || dac_override ? 0 : -EACCES;
    if (dac_override && (!(mask & VFS_MAY_EXEC) || (mode & MODE_ANY_EXECUTE))) return 0;
    return mask == VFS_MAY_READ && read_search ? 0 : -EACCES;
}

/* Linux may_delete and check_sticky. */
static int linux_may_delete(const vnode_t *directory, const vnode_t *victim) {
    int result = linux_permission(directory, VFS_MAY_WRITE | VFS_MAY_EXEC);
    if (result < 0 || !linux_current_thread() || !(vfs_vnode_mode(directory) & MODE_STICKY)) return result;
    uint32_t fsuid = current_credentials()->fsuid;
    return fsuid == victim->uid || fsuid == directory->uid || capable(CAP_FOWNER) ? 0 : -EPERM;
}

static int in_group_or_capable(uint32_t gid) {
    return credentials_in_group(current_credentials(), gid) || capable(CAP_FSETID);
}

/* Linux inode_init_owner with mode_strip_sgid. */
static void linux_new_owner(const vnode_t *directory, uint32_t type, vfs_attributes_t *attributes) {
    if (!linux_current_thread()) return;
    const credentials_t *credentials = current_credentials();
    attributes->uid = credentials->fsuid;
    attributes->gid = credentials->fsgid;
    if (!(vfs_vnode_mode(directory) & MODE_SET_GROUP_ID)) return;
    attributes->gid = directory->gid;
    if (type == VFS_TYPE_DIR) attributes->permissions |= MODE_SET_GROUP_ID;
    else if ((attributes->permissions & (MODE_SET_GROUP_ID | MODE_GROUP_EXECUTE)) == (MODE_SET_GROUP_ID | MODE_GROUP_EXECUTE) &&
             !in_group_or_capable(attributes->gid))
        attributes->permissions &= ~(uint32_t)MODE_SET_GROUP_ID;
}

static const vfs_access_control_t linux_access_control = {
    .permission = linux_permission, .may_delete = linux_may_delete, .new_owner = linux_new_owner,
};

void linux_file_permissions_initialize(void) { vfs_set_access_control(&linux_access_control); }

int linux_owner_or_capable(const vnode_t *vnode) {
    return current_credentials()->fsuid == vnode->uid || capable(CAP_FOWNER);
}

static vfs_attributes_t attributes_of(const vnode_t *vnode) {
    return (vfs_attributes_t){ .permissions = vfs_vnode_mode(vnode) & VFS_PERMISSION_BITS, .uid = vnode->uid, .gid = vnode->gid };
}

static int mode_change(vnode_t *vnode, uint32_t mode) {
    if (!linux_owner_or_capable(vnode)) return -EPERM;
    vfs_attributes_t attributes = attributes_of(vnode);
    attributes.permissions = mode & VFS_PERMISSION_BITS;
    if (!in_group_or_capable(vnode->gid)) attributes.permissions &= ~(uint32_t)MODE_SET_GROUP_ID;
    return vfs_set_attributes(vnode, &attributes);
}

/* The check, the read and the write share one hold of the vnode's operation lock, so racing chmod and chown lose nothing (Linux inode_lock). */
int linux_change_mode(vnode_t *vnode, uint32_t mode) {
    int kernel = vfs_operation_begin(vnode);
    int result = mode_change(vnode, mode);
    vfs_operation_end(kernel);
    return result;
}

/* Linux chown_ok and chgrp_ok; ID_UNCHANGED keeps an ID without a check. */
static int owner_change_permitted(const vnode_t *vnode, uint32_t uid, uint32_t gid) {
    const credentials_t *credentials = current_credentials();
    int is_owner = credentials->fsuid == vnode->uid;
    if (uid != ID_UNCHANGED && !(is_owner && uid == vnode->uid) && !capable(CAP_CHOWN)) return 0;
    if (gid != ID_UNCHANGED && !(is_owner && (gid == vnode->gid || credentials_in_group(credentials, gid))) &&
        !capable(CAP_CHOWN)) return 0;
    return 1;
}

/* Linux chown_common: a non-directory loses set-user-ID, and set-group-ID when group-executable or not in the group. */
static int owner_change(vnode_t *vnode, uint32_t uid, uint32_t gid) {
    if (!owner_change_permitted(vnode, uid, gid)) return -EPERM;
    vfs_attributes_t attributes = attributes_of(vnode);
    if (vnode->type != VFS_TYPE_DIR) {
        attributes.permissions &= ~(uint32_t)MODE_SET_USER_ID;
        if ((attributes.permissions & MODE_GROUP_EXECUTE) || !in_group_or_capable(vnode->gid))
            attributes.permissions &= ~(uint32_t)MODE_SET_GROUP_ID;
    }
    if (uid != ID_UNCHANGED) attributes.uid = uid;
    if (gid != ID_UNCHANGED) attributes.gid = gid;
    return vfs_set_attributes(vnode, &attributes);
}

int linux_change_owner(vnode_t *vnode, uint32_t uid, uint32_t gid) {
    int kernel = vfs_operation_begin(vnode);
    int result = owner_change(vnode, uid, gid);
    vfs_operation_end(kernel);
    return result;
}

/* Linux access_override_creds: real IDs as filesystem IDs; root keeps its permitted set unless SECBIT_NO_SETUID_FIXUP. */
int linux_access_credentials_begin(credentials_t **saved) {
    linux_thread_t *thread = linux_current_thread();
    credentials_t *override = credentials_copy(thread->credentials);
    if (!override) return -ENOMEM;
    override->fsuid = override->uid;
    override->fsgid = override->gid;
    if (!(override->securebits & SECBIT_NO_SETUID_FIXUP))
        override->effective = override->uid == 0 ? override->permitted : 0;
    *saved = linux_thread_credentials_swap(thread, override);
    return 0;
}

void linux_access_credentials_end(credentials_t *saved) {
    credentials_put(linux_thread_credentials_swap(linux_current_thread(), saved));
}
