/* kernel/driver_compatibility/linux/device_bridge.h — the bridge for Linux socket families, character devices, input devices and user memory (see docs/drivers/bluetooth.md). */
#pragma once

/* Plain C types only, like kernel_bridge.h; functions the shim implements are weak in the default kernel (docs/drivers/bluetooth.md). */

/* ── User memory ─────────────────────────────────────────────────────────────────────────────────── */
/* Return the bytes NOT copied, like Linux raw_copy_*_user. */
unsigned long linux_compatibility_user_read(void *destination, const void *user_source, unsigned long length);
unsigned long linux_compatibility_user_write(void *user_destination, const void *source, unsigned long length);
/* CAP_* of the calling thread (credentials of a user thread; kernel threads have every capability). */
int           linux_compatibility_capable(int capability);
/* Thread-group id of the calling process (0 for kernel threads). */
int           linux_compatibility_process_id(void);
/* A signal is pending for the calling user thread; a kernel thread never has one. */
int           linux_compatibility_signal_pending(void);
/* Blocks like linux_compatibility_thread_block, but a signal to the calling user thread also ends the sleep. */
void          linux_compatibility_thread_block_interruptible(unsigned long wake_tick);
/* Mixes input-event timing into the random pool, credited with one bit like any interrupt sample. */
void          linux_compatibility_random_add_input(const void *sample, unsigned long length);
/* Ends the calling shim thread at once (kthread_exit); the kernel services thread frees it. */
void          linux_compatibility_thread_exit(void) __attribute__((noreturn));

/* ── Wake-ups from Linux wait queues to OcarinaOs pollers ─────────────────────────────────────────── */
/* queue is the kernel's linux_wait_queue_t of the file that polls the Linux object; events are POLL* bits. */
void          linux_compatibility_poll_wake(void *queue, unsigned int events);

/* ── Sockets of families the shim implements (AF_BLUETOOTH) ───────────────────────────────────────── */
typedef struct {
    void         *data;              /* kernel buffer: the payload to send, or room for the one received */
    unsigned long length;
    void         *address;           /* sockaddr in kernel memory; receive: room for SOCKET_ADDRESS_MAXIMUM bytes */
    unsigned int  address_length;    /* receive: set to the length written, 0 = none */
    void         *control;           /* cmsghdr records in kernel memory: send's, or room for receive's */
    unsigned long control_length;    /* send: bytes; receive: capacity in, bytes written out */
    int           message_flags;     /* receive: MSG_TRUNC, MSG_CTRUNC */
    int           file_flags;        /* O_NONBLOCK of the open file */
} linux_compatibility_socket_message_t;

typedef struct {
    int           level;
    int           name;
    void         *value;             /* kernel memory */
    unsigned int  length;            /* get: capacity in, bytes written out */
} linux_compatibility_socket_option_t;

typedef struct {
    int domain;
    int type;
    int protocol;
} linux_compatibility_socket_request_t;

/* Implemented by the shim (socket.c). `socket` is the shim's object; poll_queue is woken with every readiness change. */
int           linux_compatibility_socket_family_present(int domain);
int           linux_compatibility_socket_create(const linux_compatibility_socket_request_t *request, void *poll_queue,
                                                void **socket);
/* SO_RCVTIMEO and SO_SNDTIMEO in ticks (0 = none), handed over before every call that may block. */
void          linux_compatibility_socket_timeouts(void *socket, unsigned long receive_ticks, unsigned long send_ticks);
int           linux_compatibility_socket_bind(void *socket, const void *address, unsigned int length);
int           linux_compatibility_socket_connect(void *socket, const void *address, unsigned int length, int file_flags);
int           linux_compatibility_socket_listen(void *socket, int backlog);
/* *accepted gets the new connection; its poll queue is set right away. */
int           linux_compatibility_socket_accept(void *socket, int file_flags, void *poll_queue, void **accepted);
long          linux_compatibility_socket_send(void *socket, linux_compatibility_socket_message_t *message, int flags);
long          linux_compatibility_socket_receive(void *socket, linux_compatibility_socket_message_t *message, int flags);
int           linux_compatibility_socket_shutdown(void *socket, int how);
/* The address length, or a negative errno. */
int           linux_compatibility_socket_name(void *socket, void *address, int peer);
int           linux_compatibility_socket_set_option(void *socket, const linux_compatibility_socket_option_t *option);
int           linux_compatibility_socket_get_option(void *socket, linux_compatibility_socket_option_t *option);
long          linux_compatibility_socket_ioctl(void *socket, unsigned int request, unsigned long argument);
unsigned int  linux_compatibility_socket_poll(void *socket);
/* The descriptor's last reference went away: the shim drops its reference (in-kernel users may keep the socket). */
void          linux_compatibility_socket_release(void *socket);
/* Takes one more shim reference (sockfd_lookup's), dropped again with fput. */
void          linux_compatibility_socket_hold(void *socket);
/* Implemented by the kernel: the shim socket behind a descriptor of the caller, held, or NULL (and *error) if it is none. */
void         *linux_compatibility_socket_lookup(int descriptor, int *error);

/* ── Character devices (misc devices) ─────────────────────────────────────────────────────────────── */
typedef struct {
    const char  *name;
    unsigned int major;
    unsigned int minor;
    int          lock_free;   /* read, write and poll run without the kernel lock (docs/drivers/bluetooth.md, "Locking") */
} linux_compatibility_character_node_t;

/* Implemented by the kernel: /dev/<name>; NULL when it cannot be created. */
void         *linux_compatibility_character_register(const linux_compatibility_character_node_t *node, void *device);
void          linux_compatibility_character_unregister(void *node);
/* Implemented by the shim (character_device.c); buffers are kernel memory. */
int           linux_compatibility_character_open(void *device, int file_flags, void *poll_queue, void **file);
long          linux_compatibility_character_read(void *file, void *buffer, unsigned long length);
long          linux_compatibility_character_write(void *file, const void *buffer, unsigned long length);
unsigned int  linux_compatibility_character_poll(void *file);
long          linux_compatibility_character_ioctl(void *file, unsigned int request, unsigned long argument);
void          linux_compatibility_character_release(void *file);

/* ── Input devices: a Linux input_dev becomes a native /dev/input/eventN ──────────────────────────── */
typedef struct {
    const char    *name;
    unsigned short bus_type;
    unsigned short vendor;
    unsigned short product;
} linux_compatibility_input_identity_t;

typedef struct {
    unsigned int code;
    int          minimum;
    int          maximum;
    int          fuzz;
    int          flat;
} linux_compatibility_input_axis_t;

void         *linux_compatibility_input_create(const linux_compatibility_input_identity_t *identity);
void          linux_compatibility_input_capability(void *device, unsigned int type, unsigned int code);
void          linux_compatibility_input_axis(void *device, const linux_compatibility_input_axis_t *axis);
/* 0, or -1 when the node cannot be created (the device is freed). */
int           linux_compatibility_input_register(void *device);
void          linux_compatibility_input_event(void *device, unsigned int type, unsigned int code, int value);
void          linux_compatibility_input_unregister(void *device);
