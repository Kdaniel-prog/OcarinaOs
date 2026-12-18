/* kernel/net/core/network_procfs.c — IPv6 files in /proc: net/if_inet6, net/ipv6_route and the conf/default sysctls (see docs/kernel/network-stack.md, "IPv6"). */
#include "network_procfs.h"
#include "net/ipv6/addrconf/addrconf.h"
#include "net/ipv6/ipv6_route.h"
#include "net/ipv6/ipv6.h"
#include "net/ip/route.h"
#include "net/core/network_lock.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "compatibility/linux/linux_uapi.h"
#include "mm/heap/heap.h"

#define PROC_TEXT_CAPACITY  8192   /* allocated per read: every address or route line fits */
#define RTF_UP              0x0001
#define RTF_GATEWAY         0x0002
#define RTF_ADDRCONF        0x40000
#define RTF_EXPIRES         0x400000
/* linux/ipv6.h IPV6_ADDR_* scope bits that /proc/net/if_inet6 prints. */
#define IPV6_ADDR_LOOPBACK  0x0010
#define IPV6_ADDR_LINKLOCAL 0x0020
#define IPV6_ADDR_SITELOCAL 0x0040

typedef struct { char *text; uint32_t length; } proc_text_t;
typedef void (*proc_generator_t)(proc_text_t *text);

static void put_character(proc_text_t *text, char character) {
    if (text->length < PROC_TEXT_CAPACITY) text->text[text->length++] = character;
}

static void put_string(proc_text_t *text, const char *string) { while (*string) put_character(text, *string++); }

static void put_hex(proc_text_t *text, uint32_t value, int digits) {
    for (int digit = digits - 1; digit >= 0; digit--) put_character(text, "0123456789abcdef"[(value >> (digit * 4)) & 0xF]);
}

static void put_address(proc_text_t *text, const ip6_t *address) {
    for (int byte = 0; byte < 16; byte++) put_hex(text, address->bytes[byte], 2);
}

/* printf "%8s": right-aligned in eight columns. */
static void put_name(proc_text_t *text, const char *name) {
    uint32_t length = 0;
    while (name[length]) length++;
    for (; length < 8; length++) put_character(text, ' ');
    put_string(text, name);
}

static int64_t generated_read(proc_generator_t generate, void *buffer, uint64_t offset, uint64_t length) {
    proc_text_t text = { kmalloc(PROC_TEXT_CAPACITY), 0 };
    if (!text.text) return -ENOMEM;
    network_lock_acquire();
    generate(&text);
    network_lock_release();
    int64_t copied = 0;
    if (offset < text.length) {
        copied = (int64_t)(length < text.length - offset ? length : text.length - offset);
        memory_copy(buffer, text.text + offset, (uint64_t)copied);
    }
    kfree(text.text);
    return copied;
}

/* Shells open with O_TRUNC; a sysctl ignores it, as on Linux. */
static int sysctl_truncate(vnode_t *vnode, uint64_t size) { (void)vnode; (void)size; return 0; }

/* ── /proc/net/if_inet6 (Linux if6_seq_show) ─────────────────────────── */

static uint32_t scope_bits(const ipv6_address_t *address) {
    if (address->scope == RT_SCOPE_HOST) return IPV6_ADDR_LOOPBACK;
    if (address->scope == RT_SCOPE_LINK) return IPV6_ADDR_LINKLOCAL;
    return address->scope == RT_SCOPE_UNIVERSE ? 0 : IPV6_ADDR_SITELOCAL;
}

static void if_inet6_generate(proc_text_t *text) {
    for (int position = 0; position < network_interface_count(); position++) {
        const network_interface_t *interface = network_interface_at(position);
        for (int index = 0; interface->ipv6 && index < interface->ipv6->address_count; index++) {
            const ipv6_address_t *address = &interface->ipv6->addresses[index];
            put_address(text, &address->address);
            put_character(text, ' '); put_hex(text, (uint32_t)interface->index, 2);
            put_character(text, ' '); put_hex(text, address->prefix_length, 2);
            put_character(text, ' '); put_hex(text, scope_bits(address), 2);
            put_character(text, ' '); put_hex(text, address->flags & 0xFF, 2);
            put_character(text, ' '); put_name(text, interface->name);
            put_character(text, '\n');
        }
    }
}

static int64_t if_inet6_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(if_inet6_generate, buffer, offset, length);
}

/* ── /proc/net/ipv6_route (Linux ipv6_route_native_seq_show) ─────────── */

static void ipv6_route_generate(proc_text_t *text) {
    static const ip6_t unspecified;
    for (int position = 0; position < ipv6_route_count(); position++) {
        const ipv6_route_t *route = ipv6_route_at(position);
        const network_interface_t *interface = network_interface_find(route->interface_index);
        int gateway = !ip6_is_unspecified(&route->gateway);
        uint32_t flags = RTF_UP | (gateway ? RTF_GATEWAY : 0) | (route->expires ? RTF_EXPIRES : 0) | (route->protocol == RTPROT_RA ? RTF_ADDRCONF : 0);
        put_address(text, &route->destination); put_character(text, ' '); put_hex(text, route->prefix_length, 2);
        put_character(text, ' '); put_address(text, &unspecified); put_string(text, " 00 ");
        put_address(text, &route->gateway);
        put_character(text, ' '); put_hex(text, route->metric, 8);
        put_string(text, " 00000001 00000000 ");   // reference count, use count
        put_hex(text, flags, 8);
        put_character(text, ' '); put_name(text, interface ? interface->name : "");
        put_character(text, '\n');
    }
}

static int64_t ipv6_route_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(ipv6_route_generate, buffer, offset, length);
}

/* ── /proc/sys/net/ipv6/conf/default/stable_secret (RFC 7217, Linux proc_ipv6_stable_secret) ── */

static int hex_value(char character) {
    if (character >= '0' && character <= '9') return character - '0';
    if (character >= 'a' && character <= 'f') return character - 'a' + 10;
    if (character >= 'A' && character <= 'F') return character - 'A' + 10;
    return -1;
}

/* RFC 4291 2.2 text forms 1 and 2 (hex groups with one "::"); 0 or -EINVAL. */
static int address_parse(const char *text, uint64_t length, ip6_t *address) {
    uint16_t groups[8];
    int count = 0, gap = -1;
    uint64_t position = 0;
    if (length >= 2 && text[0] == ':' && text[1] == ':') { gap = 0; position = 2; }
    while (position < length && count < 8) {
        uint32_t value = 0, digits = 0;
        for (int digit; position < length && (digit = hex_value(text[position])) >= 0 && digits < 4; position++, digits++) value = value << 4 | (uint32_t)digit;
        if (!digits) break;
        groups[count++] = (uint16_t)value;
        if (position >= length || text[position] != ':') break;
        position++;
        if (position < length && text[position] == ':') { if (gap >= 0) return -EINVAL; gap = count; position++; }
    }
    if (position != length || (gap < 0 && count != 8) || (gap >= 0 && count > 7)) return -EINVAL;
    memory_set(address, 0, sizeof(ip6_t));
    int tail = gap < 0 ? 0 : count - gap;
    for (int index = 0; index < count; index++) {
        int slot = gap >= 0 && index >= gap ? 8 - tail + (index - gap) : index;
        address->bytes[slot * 2] = (uint8_t)(groups[index] >> 8);
        address->bytes[slot * 2 + 1] = (uint8_t)groups[index];
    }
    return 0;
}

static void stable_secret_generate(proc_text_t *text) {
    ip6_t secret;
    if (addrconf_get_stable_secret(secret.bytes) < 0) return;
    char address[48];
    ipv6_address_to_text(&secret, address, sizeof(address));
    put_string(text, address);
    put_character(text, '\n');
}

static int64_t stable_secret_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    uint8_t secret[IPV6_STABLE_SECRET_BYTES];
    network_lock_acquire();
    int missing = addrconf_get_stable_secret(secret) < 0;
    network_lock_release();
    if (missing) return -EIO;   // Linux: no secret written yet
    return generated_read(stable_secret_generate, buffer, offset, length);
}

static int64_t stable_secret_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode; (void)offset;
    const char *text = buffer;
    uint64_t used = length;
    while (used && (text[used - 1] == '\n' || text[used - 1] == '\0')) used--;
    ip6_t secret;
    if (address_parse(text, used, &secret) < 0) return -EIO;
    network_lock_acquire();
    addrconf_set_stable_secret(secret.bytes);
    network_lock_release();
    return (int64_t)length;
}

/* ── /proc/sys/net/ipv6/conf/default/use_tempaddr (RFC 8981) ──────────── */

static void use_temporary_generate(proc_text_t *text) {
    put_character(text, (char)('0' + addrconf_use_temporary()));
    put_character(text, '\n');
}

static int64_t use_temporary_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(use_temporary_generate, buffer, offset, length);
}

/* Linux clamps the value: negative turns the feature off, anything above 2 means "make and prefer". */
static int64_t use_temporary_write(vnode_t *vnode, const void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode; (void)offset;
    const char *text = buffer;
    if (!length) return -EINVAL;
    int negative = text[0] == '-', value = 0;
    uint64_t position = (uint64_t)negative;
    if (position >= length || text[position] < '0' || text[position] > '9') return -EINVAL;
    for (; position < length && text[position] >= '0' && text[position] <= '9' && value < 10; position++) value = value * 10 + text[position] - '0';
    network_lock_acquire();
    addrconf_set_use_temporary(negative ? 0 : value > 2 ? 2 : value);
    network_lock_release();
    return (int64_t)length;
}

static vnode_ops_t if_inet6_operations = { .read = if_inet6_read };
static vnode_ops_t ipv6_route_operations = { .read = ipv6_route_read };
static vnode_ops_t stable_secret_operations = { .read = stable_secret_read, .write = stable_secret_write, .truncate = sysctl_truncate };
static vnode_ops_t use_temporary_operations = { .read = use_temporary_read, .write = use_temporary_write, .truncate = sysctl_truncate };

void network_procfs_register(vnode_t *proc_network_directory, vnode_t *system_network_directory) {
    if (proc_network_directory) {
        ramfs_create_node(proc_network_directory, "if_inet6", VFS_TYPE_REG, &if_inet6_operations, NULL);
        ramfs_create_node(proc_network_directory, "ipv6_route", VFS_TYPE_REG, &ipv6_route_operations, NULL);
    }
    vnode_t *ipv6 = system_network_directory ? ramfs_mkdir(system_network_directory, "ipv6") : NULL;
    vnode_t *configuration = ipv6 ? ramfs_mkdir(ipv6, "conf") : NULL;
    vnode_t *defaults = configuration ? ramfs_mkdir(configuration, "default") : NULL;
    if (!defaults) return;
    ramfs_create_node(defaults, "stable_secret", VFS_TYPE_REG, &stable_secret_operations, NULL);
    ramfs_create_node(defaults, "use_tempaddr", VFS_TYPE_REG, &use_temporary_operations, NULL);
}
