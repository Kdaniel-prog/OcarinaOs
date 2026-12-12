/* linux/types.h — Linux kernel base types. */
#pragma once
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

typedef uint8_t  __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef unsigned long long __u64;
typedef int8_t   __s8;
typedef int16_t  __s16;
typedef int32_t  __s32;
typedef long long __s64;
typedef __u8  u8;
typedef __u16 u16;
typedef __u32 u32;
typedef __u64 u64;
typedef __s8  s8;
typedef __s16 s16;
typedef __s32 s32;
typedef __s64 s64;

typedef __u16 __le16;
typedef __u16 __be16;
typedef __u32 __le32;
typedef __u32 __be32;
typedef __u64 __le64;
typedef __u64 __be64;
typedef __u16 __sum16;
typedef __u32 __wsum;
typedef unsigned int __poll_t;
typedef __u64 __aligned_u64 __attribute__((aligned(8)));
typedef __u64 aligned_u64 __attribute__((aligned(8)));

typedef long          ssize_t;
typedef long long     loff_t;
typedef u64           dma_addr_t;
typedef u64           phys_addr_t;
typedef phys_addr_t   resource_size_t;
typedef unsigned int  gfp_t;
typedef unsigned int  fmode_t;
typedef unsigned long pgoff_t;
typedef u64           sector_t;
typedef unsigned long ulong;
typedef unsigned int  uint;
typedef unsigned short ushort;
typedef unsigned char unchar;
typedef unsigned int  uid_t;
typedef unsigned int  gid_t;
typedef int           pid_t;
typedef u32           dev_t;
typedef unsigned short umode_t;
typedef unsigned long kernel_ulong_t;

typedef struct {
    int counter;
} atomic_t;

typedef struct {
    s64 counter;
} atomic64_t;

typedef atomic64_t atomic_long_t;

struct list_head {
    struct list_head *next, *prev;
};

struct hlist_head {
    struct hlist_node *first;
};

struct hlist_node {
    struct hlist_node *next, **pprev;
};

struct callback_head {
    struct callback_head *next;
    void (*func)(struct callback_head *head);
};
#define rcu_head callback_head
