#pragma once
#include "fd.h"
/* Anonymous pipes: a ring buffer shared by a read-end and a write-end open file. */

#define PIPE_CAPACITY 16384

/* Creates both ends; returns 0 or -ENOMEM. */
int pipe_create(open_file_t **read_end, open_file_t **write_end);
