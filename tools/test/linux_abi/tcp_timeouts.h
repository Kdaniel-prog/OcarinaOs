/* tools/test/linux_abi/tcp_timeouts.h — the TCP_INFO timeout counter glibc's struct tcp_info lacks (see docs/testing.md). */
#pragma once

/* tcpi_total_rto of a TCP socket (Linux 6.7): retransmission timeouts so far; 0 when TCP_INFO fails. */
unsigned tcp_total_timeouts(int socket_descriptor);
