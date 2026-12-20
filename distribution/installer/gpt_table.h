/* distribution/installer/gpt_table.h — reads and rewrites a GUID partition table in place (UEFI 2.10 section 5.3), see docs/desktop/installer.md. */
#pragma once
#include "block_file.h"
#include "runtime.h"

#define GPT_ENTRY_LIMIT    128
#define GPT_ENTRY_SIZE     128
#define GPT_NAME_CHARACTERS 36

/* One entry as stored on the disk, so fields this program does not know (attributes) survive a rewrite. */
typedef struct {
    uint8_t bytes[GPT_ENTRY_SIZE];
} gpt_entry_t;

typedef struct {
    const block_file_t *disk;
    uint8_t             disk_guid[GUID_SIZE];
    uint64_t            first_usable, last_usable;   /* sectors, inclusive */
    uint64_t            primary_entries, backup_entries, backup_header;
    gpt_entry_t         entries[GPT_ENTRY_LIMIT];
} gpt_table_t;

/* Reads the primary header and entry array and checks both checksums; -1 for no GPT or one this program cannot rewrite. */
int gpt_table_read(const block_file_t *disk, gpt_table_t *table);
/* Fills table for an empty disk: new disk GUID, 128 empty entries, the usual places for both copies. */
int gpt_table_empty(const block_file_t *disk, gpt_table_t *table);
/* Writes both entry arrays and both headers with new checksums, backup first, then flushes. */
int gpt_table_write(const gpt_table_t *table);

int      gpt_entry_used(const gpt_entry_t *entry);
uint64_t gpt_entry_first(const gpt_entry_t *entry);
uint64_t gpt_entry_last(const gpt_entry_t *entry);
const uint8_t *gpt_entry_type(const gpt_entry_t *entry);
const uint8_t *gpt_entry_unique_guid(const gpt_entry_t *entry);

typedef struct {
    const uint8_t *type_guid;
    uint64_t       first_sector, last_sector;
    const char    *name;                         /* ASCII, stored as UTF-16 */
} gpt_entry_fields_t;

/* Fills an entry with a new random unique GUID; -1 when no random bytes were available. */
int  gpt_entry_create(gpt_entry_t *entry, const gpt_entry_fields_t *fields);
void gpt_entry_set_type(gpt_entry_t *entry, const uint8_t *type_guid);
void gpt_entry_clear(gpt_entry_t *entry);
