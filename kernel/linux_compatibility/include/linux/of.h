/* linux/of.h — x86 PCs have no device tree: the OF API behaves as Linux does with CONFIG_OF off. */
#pragma once
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/mod_devicetable.h>

struct device_node;
struct device;

#define of_match_ptr(table) NULL

static inline struct device_node *of_node_get(struct device_node *node) { return node; }
static inline void of_node_put(struct device_node *node) { (void)node; }

static inline int of_device_is_compatible(const struct device_node *node, const char *compatible)
{
    (void)node;
    (void)compatible;
    return 0;
}

static inline int of_get_available_child_count(const struct device_node *node)
{
    (void)node;
    return 0;
}

static inline struct device_node *of_get_next_available_child(const struct device_node *node,
                                                              struct device_node *previous)
{
    (void)node;
    (void)previous;
    return NULL;
}

static inline int of_property_read_u32(const struct device_node *node, const char *name, u32 *value)
{
    (void)node;
    (void)name;
    (void)value;
    return -ENOSYS;
}
