#pragma once
#include <stdint.h>
#include "compatibility/linux/file/fd.h"
/* Advisory file locks: flock, POSIX record locks and OFD locks, kept per inode. See docs/kernel/linux-abi.md ("File locks"). */

/* fcntl F_GETLK, F_SETLK, F_SETLKW and F_OFD_*; argument is the caller's struct flock. */
int64_t file_lock_fcntl(fd_table_t *table, int fd, int command, uint64_t argument);
/* flock(2) on a file the caller holds a reference to: LOCK_SH, LOCK_EX or LOCK_UN, optionally with LOCK_NB. */
int64_t file_lock_flock(open_file_t *file, int operation);
/* A descriptor of table that refers to file is being closed: drops table's POSIX locks on that inode. */
void    file_lock_release_process_locks(open_file_t *file, fd_table_t *table);
/* The last reference to file is going away: drops its OFD and flock locks. */
void    file_lock_release_description_locks(open_file_t *file);
