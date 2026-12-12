/* asm/byteorder.h — x86_64 is little endian: conversions to little endian are identities. */
#pragma once
#include <linux/types.h>
#include <linux/swab.h>

#define __LITTLE_ENDIAN 1234
#define __LITTLE_ENDIAN_BITFIELD

#define __cpu_to_le16(value) ((__le16)(__u16)(value))
#define __cpu_to_le32(value) ((__le32)(__u32)(value))
#define __cpu_to_le64(value) ((__le64)(__u64)(value))
#define __le16_to_cpu(value) ((__u16)(__le16)(value))
#define __le32_to_cpu(value) ((__u32)(__le32)(value))
#define __le64_to_cpu(value) ((__u64)(__le64)(value))
#define __cpu_to_be16(value) ((__be16)swab16((value)))
#define __cpu_to_be32(value) ((__be32)swab32((value)))
#define __cpu_to_be64(value) ((__be64)swab64((value)))
#define __be16_to_cpu(value) swab16((__u16)(__be16)(value))
#define __be32_to_cpu(value) swab32((__u32)(__be32)(value))
#define __be64_to_cpu(value) swab64((__u64)(__be64)(value))

#define cpu_to_le16 __cpu_to_le16
#define cpu_to_le32 __cpu_to_le32
#define cpu_to_le64 __cpu_to_le64
#define le16_to_cpu __le16_to_cpu
#define le32_to_cpu __le32_to_cpu
#define le64_to_cpu __le64_to_cpu
#define cpu_to_be16 __cpu_to_be16
#define cpu_to_be32 __cpu_to_be32
#define cpu_to_be64 __cpu_to_be64
#define be16_to_cpu __be16_to_cpu
#define be32_to_cpu __be32_to_cpu
#define be64_to_cpu __be64_to_cpu
#define le16_to_cpup(pointer) le16_to_cpu(*(pointer))
#define le32_to_cpup(pointer) le32_to_cpu(*(pointer))
#define le64_to_cpup(pointer) le64_to_cpu(*(pointer))

static inline void le32_add_cpu(__le32 *variable, u32 value)
{
    *variable = cpu_to_le32(le32_to_cpu(*variable) + value);
}
