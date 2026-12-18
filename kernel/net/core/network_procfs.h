/* kernel/net/core/network_procfs.h — the network stack's own /proc files (see docs/kernel/network-stack.md, "IPv6"). */
#pragma once
#include "vfs/vfs.h"

/* /proc/net/if_inet6, /proc/net/ipv6_route and /proc/sys/net/ipv6/conf/default/{stable_secret,use_tempaddr}. */
void network_procfs_register(vnode_t *proc_network_directory, vnode_t *system_network_directory);
