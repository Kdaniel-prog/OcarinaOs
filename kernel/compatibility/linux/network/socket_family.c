/* kernel/compatibility/linux/network/socket_family.c — calls into a socket family, under the network lock for the stack's families (see docs/kernel/linux-abi.md, "Sockets"). */
#include "socket.h"
#include "net/core/network_interface.h"
#include "net/core/network_lock.h"

static const socket_family_operations_t *family_enter(open_file_t *file) {
    const socket_family_operations_t *family = ((socket_common_t *)file->private_data)->family;
    if (family->network_stack) network_lock_acquire();
    return family;
}

/* Looped-back frames reach their receivers before the call returns, as Linux's softirq does on the way out. */
static int64_t family_leave(const socket_family_operations_t *family, int64_t result) {
    if (!family->network_stack) return result;
    network_interface_process_deferred();
    network_lock_release();
    return result;
}

int64_t socket_family_bind(open_file_t *file, const socket_address_t *address) {
    const socket_family_operations_t *family = family_enter(file);
    return family_leave(family, family->bind ? family->bind(file, address) : -EOPNOTSUPP);
}

int64_t socket_family_connect(open_file_t *file, const socket_address_t *address) {
    const socket_family_operations_t *family = family_enter(file);
    return family_leave(family, family->connect ? family->connect(file, address) : -EOPNOTSUPP);
}

int64_t socket_family_listen(open_file_t *file, int backlog) {
    const socket_family_operations_t *family = family_enter(file);
    return family_leave(family, family->listen ? family->listen(file, backlog) : -EOPNOTSUPP);
}

int64_t socket_family_accept(open_file_t *file, uint32_t status_flags, open_file_t **accepted, socket_address_t *peer) {
    const socket_family_operations_t *family = family_enter(file);
    return family_leave(family, family->accept ? family->accept(file, status_flags, accepted, peer) : -EOPNOTSUPP);
}

int64_t socket_family_send(open_file_t *file, socket_message_t *message, int flags) {
    const socket_family_operations_t *family = family_enter(file);
    return family_leave(family, family->send(file, message, flags));
}

int64_t socket_family_receive(open_file_t *file, socket_message_t *message, int flags) {
    const socket_family_operations_t *family = family_enter(file);
    return family_leave(family, family->receive(file, message, flags));
}

int64_t socket_family_shutdown(open_file_t *file, int how) {
    const socket_family_operations_t *family = family_enter(file);
    return family_leave(family, family->shutdown ? family->shutdown(file, how) : -EOPNOTSUPP);
}

int64_t socket_family_name(open_file_t *file, socket_address_t *address, int peer) {
    const socket_family_operations_t *family = family_enter(file);
    return family_leave(family, family->name ? family->name(file, address, peer) : -EOPNOTSUPP);
}

int64_t socket_family_set_option(open_file_t *file, const socket_option_t *option) {
    const socket_family_operations_t *family = family_enter(file);
    return family_leave(family, family->set_option ? family->set_option(file, option) : -ENOPROTOOPT);
}

int64_t socket_family_get_option(open_file_t *file, socket_option_t *option) {
    const socket_family_operations_t *family = family_enter(file);
    return family_leave(family, family->get_option ? family->get_option(file, option) : -ENOPROTOOPT);
}
