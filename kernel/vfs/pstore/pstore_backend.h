/* kernel/vfs/pstore/pstore_backend.h — what efi_pstore and ramoops share with the pstore core (Linux struct pstore_info). */
#pragma once
#include "vfs/vfs.h"
#include <stdint.h>

#define PSTORE_TYPE_DMESG 0   /* enum pstore_type_id */

typedef struct pstore_record {
    struct pstore_record *next;
    vnode_t   vnode;            /* the record's file in /sys/fs/pstore */
    uint64_t  sequence;         /* insertion order, the readdir cursor */
    uint32_t  type;             /* PSTORE_TYPE_* */
    uint32_t  part;
    int32_t   count;
    int       compressed;       /* written compressed by a Linux kernel: shown as .enc.z, not inflated */
    int64_t   time_seconds;
    uint64_t  time_nanoseconds;
    uint64_t  id;               /* file name suffix; ramoops: zone index */
    char     *data;             /* kmalloc'd, owned by the record */
    uint64_t  size;
    void     *backend_data;     /* kmalloc'd, owned by the record; efi_pstore: the variable name */
} pstore_record_t;

typedef struct {
    const char *name;           /* "efi_pstore", "ramoops": part of the file names */
    uint64_t    buffer_size;    /* bytes per dump record */
    /* Writes size bytes of buffer as record (type, part, count, time set); 0 or a negative errno. */
    int       (*write)(const pstore_record_t *record, const char *buffer);
    int       (*erase)(const pstore_record_t *record);
} pstore_backend_t;

/* Lists a record found at boot; the core takes over data and backend_data. */
void pstore_record_add(const pstore_record_t *record);

/* Small text helpers for record names and headers. */
typedef struct {
    char    *text;
    uint64_t length;
    uint64_t capacity;          /* includes room for the final NUL */
} pstore_text_t;
void pstore_text_append(pstore_text_t *text, const char *string);
void pstore_text_append_decimal(pstore_text_t *text, int64_t value);
/* Unsigned decimal at text; returns the first character after it, or NULL when there is no digit. */
const char *pstore_parse_decimal(const char *text, uint64_t *value);

/* Backends: each returns itself when its storage works, after adding the records it holds. */
const pstore_backend_t *pstore_erst_initialize(void);
const pstore_backend_t *pstore_efi_initialize(void);
const pstore_backend_t *pstore_ram_initialize(void);
