/* kernel/lib/data_structures/id_table.h — integer ids mapped to pointers, lowest free id first, like Linux idr (see docs/drivers/graphics.md). */
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef struct id_table_node id_table_node_t;

/* A radix tree of 64-slot nodes: look up, allocate and remove take O(log64 n) steps; memory follows the ids in use. */
typedef struct {
    id_table_node_t *root;
    uint32_t levels;      /* 0 while the table is empty */
    uint32_t count;       /* ids in use, reserved ones included */
    uint32_t first_id;    /* the id handed out first */
} id_table_t;

#define ID_TABLE_INITIALIZER(first) { NULL, 0, 0, (first) }

/* Takes the lowest free id for entry (NULL reserves it: find returns NULL until replace); 0 when memory is short. */
int   id_table_allocate(id_table_t *table, void *entry, uint32_t *id);
void *id_table_find(const id_table_t *table, uint32_t id);
/* Sets the entry of an id that is in use. */
void  id_table_replace(id_table_t *table, uint32_t id, void *entry);
/* Frees id and returns its entry (NULL for a reserved or unused id). */
void *id_table_remove(id_table_t *table, uint32_t id);
/* First id >= *id whose entry is not NULL: the entry, with *id updated; NULL when there is none. */
void *id_table_next(const id_table_t *table, uint32_t *id);
