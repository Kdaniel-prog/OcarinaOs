/* distribution/userspace/uevent_test/uevent_test.c — waits on NETLINK_KOBJECT_UEVENT for the first USB device removal and logs it (see docs/drivers/driver-model.md). */
#include "syscall.h"

#define ADDRESS_FAMILY_NETLINK   16
#define SOCKET_DATAGRAM          2
#define SOCKET_CLOSE_ON_EXEC     0x80000
#define NETLINK_KOBJECT_UEVENT   15
#define UEVENT_GROUP_KERNEL      1
#define MESSAGE_CAPACITY         2048

typedef struct {
    uint16_t family;
    uint16_t padding;
    uint32_t port;
    uint32_t groups;
} netlink_address_t;

static int starts_with(const char *text, const char *prefix) {
    while (*prefix) if (*text++ != *prefix++) return 0;
    return 1;
}

/* 1 when one of the NUL-separated variables equals variable. */
static int message_has(const char *message, int64_t length, const char *variable) {
    for (int64_t offset = 0; offset < length; offset += (int64_t)str_len(message + offset) + 1)
        if (str_eq(message + offset, variable)) return 1;
    return 0;
}

static void report(const char *header) {
    char line[MESSAGE_CAPACITY + 48];
    str_copy(line, "[uevent-test] received ");
    str_copy(line + str_len(line), header);
    str_copy(line + str_len(line), "\n");
    serial_log(line);
}

void uevent_test_main(void);   /* the entry point, called from start.asm */

void uevent_test_main(void) {
    int socket = (int)sys_socket(ADDRESS_FAMILY_NETLINK, SOCKET_DATAGRAM | SOCKET_CLOSE_ON_EXEC, NETLINK_KOBJECT_UEVENT);
    netlink_address_t address = { ADDRESS_FAMILY_NETLINK, 0, 0, UEVENT_GROUP_KERNEL };
    if (socket < 0 || sys_bind(socket, (const sockaddr_un_t *)&address, sizeof(address)) != 0) {
        serial_log("[uevent-test] cannot listen on NETLINK_KOBJECT_UEVENT\n");
        return;
    }
    static char message[MESSAGE_CAPACITY + 1];
    for (;;) {
        int64_t length = sys_recv(socket, message, MESSAGE_CAPACITY);   /* blocks until the kernel broadcasts */
        if (length <= 0) return;
        message[length] = '\0';
        if (starts_with(message, "remove@") && message_has(message, length, "SUBSYSTEM=usb") &&
            message_has(message, length, "DEVTYPE=usb_device")) {
            report(message);
            return;
        }
    }
}
