/* kernel/vfs/notify.h — change notification on vnodes: watches and the events the VFS raises; see docs/kernel/filesystems.md ("Change notification"). */
#pragma once
#include "vfs.h"

struct dentry;

/* Event bits, the Linux inotify values. */
#define VFS_NOTIFY_ACCESS         0x00000001u
#define VFS_NOTIFY_MODIFY         0x00000002u
#define VFS_NOTIFY_ATTRIB         0x00000004u
#define VFS_NOTIFY_CLOSE_WRITE    0x00000008u
#define VFS_NOTIFY_CLOSE_NOWRITE  0x00000010u
#define VFS_NOTIFY_OPEN           0x00000020u
#define VFS_NOTIFY_MOVED_FROM     0x00000040u
#define VFS_NOTIFY_MOVED_TO       0x00000080u
#define VFS_NOTIFY_CREATE         0x00000100u
#define VFS_NOTIFY_DELETE         0x00000200u
#define VFS_NOTIFY_DELETE_SELF    0x00000400u
#define VFS_NOTIFY_MOVE_SELF      0x00000800u
#define VFS_NOTIFY_EVENTS         0x00000FFFu
#define VFS_NOTIFY_ISDIR          0x40000000u   /* added to the event when the object is a directory */

struct notify_watch;

typedef struct notify_watch_operations {
    /* An event on the watched node (name "") or on a name in it; mask is VFS_NOTIFY_* and may add VFS_NOTIFY_ISDIR. */
    void (*deliver)(struct notify_watch *watch, uint32_t mask, const char *name, uint32_t cookie);
    /* The node lost its last name: the owner detaches and frees the watch. */
    void (*node_deleted)(struct notify_watch *watch);
} notify_watch_operations_t;

/* One owner's interest in a vnode; embed it first in the owner's own watch structure. */
typedef struct notify_watch {
    struct notify_watch             *next;        /* on the vnode's list */
    vnode_t                         *vnode;       /* referenced while attached */
    const notify_watch_operations_t *operations;
    uint32_t                         mask;        /* VFS_NOTIFY_* events the owner wants; the VFS filters with it */
    const void                      *owner;       /* tells apart the watches of one vnode: an inotify instance */
} notify_watch_t;

/* Starts watching vnode (takes a reference to it); VFS_ERROR_NO_MEMORY when the watch list cannot grow. */
int      vfs_notify_watch_attach(vnode_t *vnode, notify_watch_t *watch);
/* The watch of owner on vnode, or NULL. */
notify_watch_t *vfs_notify_watch_find(const vnode_t *vnode, const void *owner);
/* Stops watching and drops the vnode reference; the owner frees the watch. */
void     vfs_notify_watch_detach(notify_watch_t *watch);

/* An event on a file or directory: its own watches get it without a name, the parent directory's with the entry name. */
void     vfs_notify_dentry(struct dentry *dentry, uint32_t mask);
/* The same for code that has no dentry: the first cached name of vnode finds the parent. */
void     vfs_notify_vnode(vnode_t *vnode, uint32_t mask);
/* An event on vnode itself only (DELETE_SELF and MOVE_SELF never go to the parent). */
void     vfs_notify_self(vnode_t *vnode, uint32_t mask);
/* A name was created, removed or moved in directory; mask carries VFS_NOTIFY_ISDIR when the entry is a directory. */
void     vfs_notify_entry(vnode_t *directory, uint32_t mask, const char *name, uint32_t cookie);
/* vnode lost a name: DELETE_SELF and the end of its watches when that was its last one, ATTRIB otherwise. */
void     vfs_notify_unlinked(vnode_t *vnode, uint32_t link_count_before);
/* Links the two halves of a rename. */
uint32_t vfs_notify_cookie(void);

static inline uint32_t vfs_notify_type_flag(const vnode_t *vnode) { return vnode->type == VFS_TYPE_DIR ? VFS_NOTIFY_ISDIR : 0; }
