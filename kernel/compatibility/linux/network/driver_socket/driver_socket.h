/* kernel/compatibility/linux/network/driver_socket/driver_socket.h — socket families implemented by Linux code in the driver shim (see docs/drivers/bluetooth.md). */
#pragma once
#include "compatibility/linux/network/socket.h"

#define AF_BLUETOOTH 31

/* The shim registered this family (only the Linux-compat kernel has one). */
int driver_socket_family_present(int domain);
int driver_socket_create(const socket_request_t *request, open_file_t **file);
