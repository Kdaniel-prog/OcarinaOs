/* linux/container_of.h — find the structure that embeds a member. */
#pragma once
#include <linux/stddef.h>

#define typeof_member(type, member) typeof(((type *)0)->member)
#define container_of(pointer, type, member) ({ \
    void *__member_pointer = (void *)(pointer); \
    ((type *)(__member_pointer - offsetof(type, member))); })
#define container_of_const(pointer, type, member) container_of(pointer, type, member)
