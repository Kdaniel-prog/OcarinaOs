/* tools/test/linux_abi/tcp_timeouts.c — reads tcpi_total_rto through the kernel's struct tcp_info, apart from glibc's <netinet/tcp.h>. */
#include <linux/tcp.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include "tcp_timeouts.h"

unsigned tcp_total_timeouts(int socket_descriptor) {
    struct tcp_info information = { 0 };
    socklen_t length = sizeof(information);
    if (getsockopt(socket_descriptor, IPPROTO_TCP, TCP_INFO, &information, &length) != 0) return 0;
    return information.tcpi_total_rto;
}
