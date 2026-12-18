#pragma once
#include "compatibility/linux/process/credentials/credentials.h"
#include "vfs/vfs.h"
/* Linux file permission checks on top of the VFS hooks. See docs/kernel/kernel-hardening.md ("File permissions"). */

/* Installs the checks as the VFS access control. */
void linux_file_permissions_initialize(void);
/* The caller owns the node by fsuid or has CAP_FOWNER (Linux inode_owner_or_capable). */
int  linux_owner_or_capable(const vnode_t *vnode);
/* chmod and chown with the Linux rules: -EPERM when not permitted, set-ID bits cleared like notify_change. */
int  linux_change_mode(vnode_t *vnode, uint32_t mode);
int  linux_change_owner(vnode_t *vnode, uint32_t uid, uint32_t gid);
/* access(2) without AT_EACCESS: checks with the real IDs until linux_access_credentials_end (Linux override_creds). */
int  linux_access_credentials_begin(credentials_t **saved);
void linux_access_credentials_end(credentials_t *saved);
