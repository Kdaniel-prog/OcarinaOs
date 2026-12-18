#pragma once
#include "compatibility/linux/file/fd.h"
/* Anonymous pipes: a ring buffer shared by a read-end and a write-end open file. */

#define PIPE_CAPACITY 16384
#define PIPE_BUF      4096   /* writes up to this size are atomic (POSIX) */

/* Creates both ends; returns 0 or -ENOMEM. */
int pipe_create(open_file_t **read_end, open_file_t **write_end);
