/* kernel/linux/generic_netlink.c — NETLINK_GENERIC: family registry, request dispatch and the nlctrl controller (see docs/linux-abi.md, "Netlink"). */
#include "generic_netlink.h"
#include "task.h"
#include "core/net.h"
#include "../../kernel/mm/heap.h"

/* Linux values (linux/genetlink.h, net/genetlink.h). */
#define GENL_ID_CTRL             16
#define GENL_START_ALLOC         19
#define GENL_MAX_ID              1023
#define GENL_NAMSIZ              16
#define GENL_HEADER_LENGTH       4
#define GENL_CMD_CAP_DO          0x02
#define GENL_CMD_CAP_DUMP        0x04
#define GENL_CMD_CAP_HASPOL      0x08
#define CTRL_CMD_NEWFAMILY       1
#define CTRL_CMD_GETFAMILY       3
#define CTRL_ATTR_FAMILY_ID      1
#define CTRL_ATTR_FAMILY_NAME    2
#define CTRL_ATTR_VERSION        3
#define CTRL_ATTR_HDRSIZE        4
#define CTRL_ATTR_MAXATTR        5
#define CTRL_ATTR_OPS            6
#define CTRL_ATTR_MCAST_GROUPS   7
#define CTRL_ATTR_MAX            10
#define CTRL_ATTR_OP_ID          1
#define CTRL_ATTR_OP_FLAGS       2
#define CTRL_ATTR_MCAST_GRP_NAME 1
#define CTRL_ATTR_MCAST_GRP_ID   2
#define CONTROLLER_VERSION       2
/* Linux mc_group_start: group 0 is invalid, 1 is taken by drop-monitor, 16 to 18 by nlctrl, VFS quota and PMCRAID. */
#define RESERVED_GROUPS          (0x3ull | (1ull << 16) | (1ull << 17) | (1ull << 18))
#define GROUP_LIMIT              64
#define FAMILY_LIMIT             64
#define NAME_BUCKETS             16

struct genlmsghdr { uint8_t command; uint8_t version; uint16_t reserved; };

static generic_netlink_family_t *families[FAMILY_LIMIT];   /* sorted by id, as Linux's idr walks them */
static int family_count;
static generic_netlink_family_t *name_buckets[NAME_BUCKETS];
static uint16_t next_id = GENL_START_ALLOC;
static uint64_t used_groups = RESERVED_GROUPS;
static void (*release_observer)(uint32_t port_id);

/* ── Registry: ids in a sorted table, names in a hash ───────────────── */

static uint32_t name_hash(const char *name) {
    uint32_t hash = 2166136261u;   // FNV-1a
    for (int position = 0; position < GENL_NAMSIZ && name[position]; position++) hash = (hash ^ (uint8_t)name[position]) * 16777619u;
    return hash % NAME_BUCKETS;
}

static int names_equal(const char *left, const char *right) {
    int position = 0;
    while (position < GENL_NAMSIZ && left[position] && left[position] == right[position]) position++;
    return position == GENL_NAMSIZ || left[position] == right[position];
}

static generic_netlink_family_t *find_by_name(const char *name) {
    for (generic_netlink_family_t *family = name_buckets[name_hash(name)]; family; family = family->next_by_name)
        if (names_equal(family->name, name)) return family;
    return NULL;
}

/* The position of id in families, or where it would be inserted (as a negative number minus one). */
static int position_of(uint32_t id) {
    int low = 0, high = family_count - 1;
    while (low <= high) {
        int middle = low + (high - low) / 2;
        if (families[middle]->id == id) return middle;
        if (families[middle]->id < id) low = middle + 1; else high = middle - 1;
    }
    return -low - 1;
}

static generic_netlink_family_t *find_by_id(uint32_t id) {
    int position = position_of(id);
    return position < 0 ? NULL : families[position];
}

static void family_insert(generic_netlink_family_t *family) {
    int position = -position_of(family->id) - 1;
    for (int index = family_count; index > position; index--) families[index] = families[index - 1];
    families[position] = family;
    family_count++;
    generic_netlink_family_t **bucket = &name_buckets[name_hash(family->name)];
    family->next_by_name = *bucket;
    *bucket = family;
}

/* Linux genl_validate_assign_mc_groups: one contiguous block of free group ids; 0 for none, -1 when nothing fits. */
static int groups_allocate(uint32_t count) {
    if (!count) return 0;
    if (count >= GROUP_LIMIT) return -1;
    uint64_t block = (1ull << count) - 1;
    for (uint32_t start = 0; start + count <= GROUP_LIMIT; start++)
        if (!(used_groups & (block << start))) { used_groups |= block << start; return (int)start; }
    return -1;
}

static void groups_release(const generic_netlink_family_t *family) {
    if (family->group_count) used_groups &= ~(((1ull << family->group_count) - 1) << family->first_group);
}

/* Linux idr_alloc_cyclic from GENL_START_ALLOC: ids grow and wrap, so a removed family's id is not reused at once. */
static uint16_t id_allocate(void) {
    uint16_t id = next_id;
    while (find_by_id(id)) id = id >= GENL_MAX_ID ? GENL_START_ALLOC : (uint16_t)(id + 1);
    next_id = id >= GENL_MAX_ID ? GENL_START_ALLOC : (uint16_t)(id + 1);
    return id;
}

/* ── nlctrl (Linux ctrl_fill_info, ctrl_getfamily, ctrl_dumpfamily) ─── */

static void family_fill(netlink_message_t *message, const generic_netlink_family_t *family, const struct nlmsghdr *header) {
    struct genlmsghdr *generic_header = netlink_message_start(message, header, GENL_HEADER_LENGTH);
    if (!generic_header) return;
    generic_header->command = CTRL_CMD_NEWFAMILY;
    generic_header->version = CONTROLLER_VERSION;
    uint16_t id = family->id;
    netlink_attribute_put(message, CTRL_ATTR_FAMILY_NAME, family->name, (uint32_t)string_length(family->name) + 1);
    netlink_attribute_put(message, CTRL_ATTR_FAMILY_ID, &id, sizeof(id));
    netlink_attribute_put_u32(message, CTRL_ATTR_VERSION, family->version);
    netlink_attribute_put_u32(message, CTRL_ATTR_HDRSIZE, family->header_size);
    netlink_attribute_put_u32(message, CTRL_ATTR_MAXATTR, family->maximum_attribute);
    if (family->operation_count) {
        uint32_t list = netlink_nest_start(message, CTRL_ATTR_OPS);
        for (uint32_t index = 0; index < family->operation_count; index++) {
            uint32_t entry = netlink_nest_start(message, (uint16_t)(index + 1));
            netlink_attribute_put_u32(message, CTRL_ATTR_OP_ID, family->operations[index].command);
            netlink_attribute_put_u32(message, CTRL_ATTR_OP_FLAGS, family->operations[index].flags);
            netlink_nest_end(message, entry);
        }
        netlink_nest_end(message, list);
    }
    if (family->group_count) {
        uint32_t list = netlink_nest_start(message, CTRL_ATTR_MCAST_GROUPS);
        for (uint32_t index = 0; index < family->group_count; index++) {
            uint32_t entry = netlink_nest_start(message, (uint16_t)(index + 1));
            netlink_attribute_put_u32(message, CTRL_ATTR_MCAST_GRP_ID, family->first_group + index);
            netlink_attribute_put(message, CTRL_ATTR_MCAST_GRP_NAME, family->group_names[index],
                                  (uint32_t)string_length(family->group_names[index]) + 1);
            netlink_nest_end(message, entry);
        }
        netlink_nest_end(message, list);
    }
    netlink_message_finish(message);
}

/* NLA_NUL_STRING of at most GENL_NAMSIZ - 1 characters, copied into name; -EINVAL otherwise. */
static int requested_name(const struct nlattr *attribute, char name[GENL_NAMSIZ]) {
    uint32_t length = attribute->nla_len - sizeof(struct nlattr);
    const char *text = (const char *)(attribute + 1);
    for (uint32_t position = 0; position < GENL_NAMSIZ && position < length; position++) {
        name[position] = text[position];
        if (!text[position]) return 0;
    }
    return -EINVAL;
}

static int controller_get(const struct nlmsghdr *request, uint8_t *buffer, const netlink_sender_t *sender) {
    const struct nlattr *id_attribute = netlink_attribute_find(request, GENL_HEADER_LENGTH, CTRL_ATTR_FAMILY_ID);
    const struct nlattr *name_attribute = netlink_attribute_find(request, GENL_HEADER_LENGTH, CTRL_ATTR_FAMILY_NAME);
    generic_netlink_family_t *family = NULL;
    int error = -EINVAL;
    if (id_attribute) {
        uint16_t id;
        if (id_attribute->nla_len < sizeof(struct nlattr) + sizeof(id)) return -EINVAL;
        memory_copy(&id, id_attribute + 1, sizeof(id));
        family = find_by_id(id);
        error = -ENOENT;
    }
    if (name_attribute) {   // the name wins over the id, as in Linux
        char name[GENL_NAMSIZ];
        if (requested_name(name_attribute, name) < 0) return -EINVAL;
        family = find_by_name(name);
        error = -ENOENT;
    }
    if (!family) return error;
    struct nlmsghdr header = { 0, GENL_ID_CTRL, 0, request->nlmsg_seq, sender->port_id };
    netlink_message_t message = { buffer, 0, NETLINK_GOOD_SIZE, 0 };
    family_fill(&message, family, &header);
    if (message.overflow) return -EMSGSIZE;
    int result = netlink_socket_unicast(NETLINK_GENERIC, sender->port_id, message.bytes, message.length);
    return result < 0 ? result : 0;
}

/* Every family, in id order, then NLMSG_DONE; several messages share a datagram up to NETLINK_GOOD_SIZE. */
static int controller_dump(const struct nlmsghdr *request, uint8_t *buffer, const netlink_sender_t *sender) {
    uint8_t *datagram = kmalloc(NETLINK_GOOD_SIZE);
    if (!datagram) return -ENOMEM;
    struct nlmsghdr header = { 0, GENL_ID_CTRL, NLM_F_MULTI, request->nlmsg_seq, sender->port_id };
    uint32_t used = 0;
    for (int position = 0; position <= family_count; position++) {
        netlink_message_t message = { buffer, 0, NETLINK_GOOD_SIZE, 0 };
        if (position < family_count) {
            family_fill(&message, families[position], &header);
        } else {
            struct nlmsghdr done = { 0, NLMSG_DONE, NLM_F_MULTI, request->nlmsg_seq, sender->port_id };
            netlink_message_start(&message, &done, sizeof(int32_t));
            netlink_message_finish(&message);
        }
        if (message.overflow) continue;
        if (used + message.length > NETLINK_GOOD_SIZE) {
            netlink_socket_unicast(NETLINK_GENERIC, sender->port_id, datagram, used);
            used = 0;
        }
        memory_copy(datagram + used, message.bytes, message.length);
        used += message.length;
    }
    netlink_socket_unicast(NETLINK_GENERIC, sender->port_id, datagram, used);
    kfree(datagram);
    return 1;
}

static int controller_receive(generic_netlink_family_t *family, const struct nlmsghdr *request, const netlink_sender_t *sender) {
    (void)family;
    const struct genlmsghdr *generic_header = (const struct genlmsghdr *)(request + 1);
    if (generic_header->command != CTRL_CMD_GETFAMILY) return -EOPNOTSUPP;
    uint8_t *buffer = kmalloc(NETLINK_GOOD_SIZE);
    if (!buffer) return -ENOMEM;
    int dump = (request->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
    int result = dump ? controller_dump(request, buffer, sender) : controller_get(request, buffer, sender);
    kfree(buffer);
    return result;
}

static const generic_netlink_operation_t controller_operations[] = {
    { CTRL_CMD_GETFAMILY, GENL_CMD_CAP_DO | GENL_CMD_CAP_DUMP | GENL_CMD_CAP_HASPOL },
};
static const char *const controller_groups[] = { "notify" };
static generic_netlink_family_t controller_family = {
    .name = "nlctrl", .version = CONTROLLER_VERSION, .maximum_attribute = CTRL_ATTR_MAX,
    .operations = controller_operations, .operation_count = 1, .group_names = controller_groups, .group_count = 1,
    .receive = controller_receive, .id = GENL_ID_CTRL, .first_group = GENL_ID_CTRL,
};

static void registry_initialize(void) {
    if (!family_count) family_insert(&controller_family);
}

/* ── Public interface ─────────────────────────────────────────────────── */

int generic_netlink_register(generic_netlink_family_t *family) {
    registry_initialize();
    if (find_by_name(family->name)) return -EEXIST;
    if (family_count == FAMILY_LIMIT) return -ENOSPC;
    int first_group = groups_allocate(family->group_count);
    if (first_group < 0) return -ENOSPC;
    family->first_group = (uint32_t)first_group;
    family->id = id_allocate();
    family_insert(family);
    return 0;
}

void generic_netlink_unregister(generic_netlink_family_t *family) {
    int position = position_of(family->id);
    if (position < 0 || families[position] != family) return;
    for (; position + 1 < family_count; position++) families[position] = families[position + 1];
    family_count--;
    for (generic_netlink_family_t **link = &name_buckets[name_hash(family->name)]; *link; link = &(*link)->next_by_name)
        if (*link == family) { *link = family->next_by_name; break; }
    groups_release(family);
}

/* Linux genl_rcv_msg: the family comes from nlmsg_type; a message shorter than its headers is EINVAL. */
int generic_netlink_receive(const struct nlmsghdr *request, const netlink_sender_t *sender) {
    registry_initialize();
    generic_netlink_family_t *family = find_by_id(request->nlmsg_type);
    if (!family) return -ENOENT;
    if (request->nlmsg_len < sizeof(struct nlmsghdr) + GENL_HEADER_LENGTH + family->header_size) return -EINVAL;
    return family->receive(family, request, sender);
}

void generic_netlink_set_release_observer(void (*observer)(uint32_t port_id)) { release_observer = observer; }

void generic_netlink_socket_released(uint32_t port_id) {
    if (release_observer) release_observer(port_id);
}
