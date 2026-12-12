/* linux/list.h — intrusive doubly linked lists (list_head) and hash lists (hlist). */
#pragma once
#include <linux/types.h>
#include <linux/stddef.h>
#include <linux/container_of.h>
#include <linux/compiler_types.h>

#define LIST_POISON1 ((void *)0x100)
#define LIST_POISON2 ((void *)0x122)

#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name) struct list_head name = LIST_HEAD_INIT(name)

static inline void INIT_LIST_HEAD(struct list_head *list)
{
    WRITE_ONCE(list->next, list);
    list->prev = list;
}

static inline void __list_add(struct list_head *entry, struct list_head *previous, struct list_head *next)
{
    next->prev = entry;
    entry->next = next;
    entry->prev = previous;
    WRITE_ONCE(previous->next, entry);
}

static inline void list_add(struct list_head *entry, struct list_head *head)
{
    __list_add(entry, head, head->next);
}

static inline void list_add_tail(struct list_head *entry, struct list_head *head)
{
    __list_add(entry, head->prev, head);
}

static inline void __list_del(struct list_head *previous, struct list_head *next)
{
    next->prev = previous;
    WRITE_ONCE(previous->next, next);
}

static inline void __list_del_entry(struct list_head *entry)
{
    __list_del(entry->prev, entry->next);
}

static inline void list_del(struct list_head *entry)
{
    __list_del_entry(entry);
    entry->next = LIST_POISON1;
    entry->prev = LIST_POISON2;
}

static inline void list_del_init(struct list_head *entry)
{
    __list_del_entry(entry);
    INIT_LIST_HEAD(entry);
}

static inline void list_replace(struct list_head *old, struct list_head *replacement)
{
    replacement->next = old->next;
    replacement->next->prev = replacement;
    replacement->prev = old->prev;
    replacement->prev->next = replacement;
}

static inline void list_replace_init(struct list_head *old, struct list_head *replacement)
{
    list_replace(old, replacement);
    INIT_LIST_HEAD(old);
}

static inline void list_move(struct list_head *entry, struct list_head *head)
{
    __list_del_entry(entry);
    list_add(entry, head);
}

static inline void list_move_tail(struct list_head *entry, struct list_head *head)
{
    __list_del_entry(entry);
    list_add_tail(entry, head);
}

static inline int list_is_first(const struct list_head *entry, const struct list_head *head)
{
    return entry->prev == head;
}

static inline int list_is_last(const struct list_head *entry, const struct list_head *head)
{
    return entry->next == head;
}

static inline int list_is_head(const struct list_head *entry, const struct list_head *head)
{
    return entry == head;
}

static inline int list_empty(const struct list_head *head)
{
    return READ_ONCE(head->next) == head;
}

static inline int list_is_singular(const struct list_head *head)
{
    return !list_empty(head) && head->next == head->prev;
}

static inline void __list_splice(const struct list_head *list, struct list_head *previous, struct list_head *next)
{
    struct list_head *first = list->next;
    struct list_head *last = list->prev;
    first->prev = previous;
    previous->next = first;
    last->next = next;
    next->prev = last;
}

static inline void list_splice(const struct list_head *list, struct list_head *head)
{
    if (!list_empty(list))
        __list_splice(list, head, head->next);
}

static inline void list_splice_tail(const struct list_head *list, struct list_head *head)
{
    if (!list_empty(list))
        __list_splice(list, head->prev, head);
}

static inline void list_splice_init(struct list_head *list, struct list_head *head)
{
    if (!list_empty(list)) {
        __list_splice(list, head, head->next);
        INIT_LIST_HEAD(list);
    }
}

static inline void list_splice_tail_init(struct list_head *list, struct list_head *head)
{
    if (!list_empty(list)) {
        __list_splice(list, head->prev, head);
        INIT_LIST_HEAD(list);
    }
}

static inline size_t list_count_nodes(const struct list_head *head)
{
    size_t count = 0;
    for (const struct list_head *position = head->next; position != head; position = position->next)
        count++;
    return count;
}

#define list_entry(pointer, type, member)        container_of(pointer, type, member)
#define list_first_entry(head, type, member)     list_entry((head)->next, type, member)
#define list_last_entry(head, type, member)      list_entry((head)->prev, type, member)
#define list_first_entry_or_null(head, type, member) ({ struct list_head *__head = (head); \
    struct list_head *__first = READ_ONCE(__head->next); \
    __first != __head ? list_entry(__first, type, member) : NULL; })
#define list_next_entry(position, member)  list_entry((position)->member.next, typeof(*(position)), member)
#define list_prev_entry(position, member)  list_entry((position)->member.prev, typeof(*(position)), member)
#define list_entry_is_head(position, head, member) (&(position)->member == (head))

#define list_for_each(position, head) \
    for (position = (head)->next; position != (head); position = position->next)
#define list_for_each_safe(position, next_position, head) \
    for (position = (head)->next, next_position = position->next; position != (head); \
         position = next_position, next_position = position->next)
#define list_for_each_entry(position, head, member) \
    for (position = list_first_entry(head, typeof(*position), member); \
         !list_entry_is_head(position, head, member); position = list_next_entry(position, member))
#define list_for_each_entry_reverse(position, head, member) \
    for (position = list_last_entry(head, typeof(*position), member); \
         !list_entry_is_head(position, head, member); position = list_prev_entry(position, member))
#define list_for_each_entry_continue(position, head, member) \
    for (position = list_next_entry(position, member); \
         !list_entry_is_head(position, head, member); position = list_next_entry(position, member))
#define list_for_each_entry_from(position, head, member) \
    for (; !list_entry_is_head(position, head, member); position = list_next_entry(position, member))
#define list_for_each_entry_safe(position, next_position, head, member) \
    for (position = list_first_entry(head, typeof(*position), member), \
         next_position = list_next_entry(position, member); \
         !list_entry_is_head(position, head, member); \
         position = next_position, next_position = list_next_entry(next_position, member))
#define list_for_each_entry_safe_reverse(position, next_position, head, member) \
    for (position = list_last_entry(head, typeof(*position), member), \
         next_position = list_prev_entry(position, member); \
         !list_entry_is_head(position, head, member); \
         position = next_position, next_position = list_prev_entry(next_position, member))

#define HLIST_HEAD_INIT { .first = NULL }
#define HLIST_HEAD(name) struct hlist_head name = { .first = NULL }
#define INIT_HLIST_HEAD(head) ((head)->first = NULL)

static inline void INIT_HLIST_NODE(struct hlist_node *node)
{
    node->next = NULL;
    node->pprev = NULL;
}

static inline int hlist_unhashed(const struct hlist_node *node)
{
    return !node->pprev;
}

static inline int hlist_empty(const struct hlist_head *head)
{
    return !READ_ONCE(head->first);
}

static inline void __hlist_del(struct hlist_node *node)
{
    struct hlist_node *next = node->next;
    struct hlist_node **pprev = node->pprev;
    WRITE_ONCE(*pprev, next);
    if (next)
        next->pprev = pprev;
}

static inline void hlist_del(struct hlist_node *node)
{
    __hlist_del(node);
    node->next = LIST_POISON1;
    node->pprev = LIST_POISON2;
}

static inline void hlist_del_init(struct hlist_node *node)
{
    if (!hlist_unhashed(node)) {
        __hlist_del(node);
        INIT_HLIST_NODE(node);
    }
}

static inline void hlist_add_head(struct hlist_node *node, struct hlist_head *head)
{
    struct hlist_node *first = head->first;
    node->next = first;
    if (first)
        first->pprev = &node->next;
    WRITE_ONCE(head->first, node);
    node->pprev = &head->first;
}

static inline void hlist_add_before(struct hlist_node *node, struct hlist_node *next)
{
    node->pprev = next->pprev;
    node->next = next;
    next->pprev = &node->next;
    WRITE_ONCE(*(node->pprev), node);
}

static inline void hlist_add_behind(struct hlist_node *node, struct hlist_node *previous)
{
    node->next = previous->next;
    WRITE_ONCE(previous->next, node);
    node->pprev = &previous->next;
    if (node->next)
        node->next->pprev = &node->next;
}

#define hlist_entry(pointer, type, member) container_of(pointer, type, member)
#define hlist_entry_safe(pointer, type, member) ({ typeof(pointer) __node = (pointer); \
    __node ? hlist_entry(__node, type, member) : NULL; })
#define hlist_for_each(position, head) \
    for (position = (head)->first; position; position = position->next)
#define hlist_for_each_safe(position, next_position, head) \
    for (position = (head)->first; position && ({ next_position = position->next; 1; }); position = next_position)
#define hlist_for_each_entry(position, head, member) \
    for (position = hlist_entry_safe((head)->first, typeof(*(position)), member); position; \
         position = hlist_entry_safe((position)->member.next, typeof(*(position)), member))
#define hlist_for_each_entry_safe(position, next_node, head, member) \
    for (position = hlist_entry_safe((head)->first, typeof(*position), member); \
         position && ({ next_node = position->member.next; 1; }); \
         position = hlist_entry_safe(next_node, typeof(*position), member))
