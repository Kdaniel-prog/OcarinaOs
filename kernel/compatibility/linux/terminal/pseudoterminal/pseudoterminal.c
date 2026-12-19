#include "pseudoterminal.h"
#include "compatibility/linux/terminal/terminal.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/file/fd.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "vfs/vfs_lock.h"
#include "mm/heap/heap.h"
#include "mm/virtual/user_memory.h"
#include "lib/text/format.h"
#include "lib/data_structures/id_table.h"

#define TERMINAL_MAXIMUM       4096
#define PTY_SLAVE_MAJOR        136
#define PTY_SLAVES_PER_MAJOR   256
#define PTY_MASTER_MAJOR       5
#define PTY_MASTER_MINOR       2
#define TTY_MINOR              0
#define SLAVE_MODE             0620
#define VTIME_TICKS            10    /* VTIME counts tenths of a second; the tick is 10 ms */
#define NAME_CAPACITY          12

extern volatile uint64_t tick_count;

static id_table_t terminal_ids = ID_TABLE_INITIALIZER(0);   /* VFS lock: node opens run under it, master_release takes it */
static vnode_t *slave_directory;

/* ── Slave side: what a process sees as its terminal ─────────────────── */

/* Without the terminal lock (poll may run where it cannot sleep): racy reads, ordered by the wait-queue locks. */
static int slave_poll(open_file_t *file, poll_table_t *table) {
    terminal_t *terminal = file->private_data;
    poll_wait(table, &terminal->slave_readable);
    poll_wait(table, &terminal->slave_writable);
    int ready = 0;
    if (terminal_input_ready(terminal)) ready |= POLLIN;
    if (!__atomic_load_n(&terminal->master_open, __ATOMIC_ACQUIRE)) return ready | POLLHUP;
    if (terminal_output_space(terminal) >= 2) ready |= POLLOUT;
    return ready;
}

/* The read and write paths hold the terminal lock and drop it only while they sleep. */
static int wait_unlocked(open_file_t *file, terminal_t *terminal, int events) {
    terminal_lock_release(terminal);
    int result = file_wait_ready(file, events);
    terminal_lock_acquire(terminal);
    return result;
}

static int64_t slave_read_canonical(open_file_t *file, terminal_t *terminal, uint8_t *buffer, uint64_t count) {
    for (;;) {
        int64_t taken = terminal_take_input(terminal, buffer, count);
        if (taken >= 0) return taken;
        if (!terminal->master_open) return 0;
        if (file_nonblocking(file)) return -EAGAIN;
        int result = wait_unlocked(file, terminal, POLLIN);
        if (result < 0) return result;
    }
}

/* Sleeps on the poll set with the terminal lock dropped. */
static int raw_sleep_unlocked(terminal_t *terminal, poll_set_t *set, uint64_t deadline) {
    terminal_lock_release(terminal);
    int result = poll_set_sleep(set, deadline);
    terminal_lock_acquire(terminal);
    return result;
}

/* Non-canonical reads follow POSIX VMIN and VTIME: a minimum count, a timeout, or both as an inter-byte timer. */
static int64_t slave_read_raw(open_file_t *file, terminal_t *terminal, uint8_t *buffer, uint64_t count) {
    uint64_t minimum = terminal->termios.c_cc[VMIN], timeout = (uint64_t)terminal->termios.c_cc[VTIME] * VTIME_TICKS;
    uint64_t needed = minimum ? minimum : 1;
    if (needed > count) needed = count;
    uint64_t deadline = (!minimum && timeout) ? tick_count + timeout : 0;
    uint32_t known = 0;
    int64_t result = 0;
    poll_set_t set;
    poll_set_initialize(&set);
    for (int pass = 0; minimum || timeout; pass++) {
        set.woken = 0;
        poll_set_file(&set, file, pass == 0);
        uint32_t available = terminal_input_available(terminal);
        if (available != known) {
            known = available;
            if (minimum && timeout && available) deadline = tick_count + timeout;
        }
        if (available >= needed || !terminal->master_open || (deadline && tick_count >= deadline)) break;
        if (file_nonblocking(file)) { if (!available) result = -EAGAIN; break; }
        if (set.error) { result = set.error; break; }
        if (raw_sleep_unlocked(terminal, &set, deadline) == WAIT_INTERRUPTED) { result = -ERESTARTSYS; break; }
    }
    poll_set_finish(&set);
    if (result < 0) return result;
    int64_t taken = terminal_take_input(terminal, buffer, count);
    return taken < 0 ? 0 : taken;
}

static int64_t slave_read(open_file_t *file, void *buffer, uint64_t count) {
    terminal_t *terminal = file->private_data;
    if (!count) return 0;
    terminal_lock_acquire(terminal);
    int64_t result = terminal->master_open ? terminal_check_change(terminal, SIGTTIN) : 0;
    if (result == 0 && terminal->master_open)
        result = (terminal->termios.c_lflag & ICANON) ? slave_read_canonical(file, terminal, buffer, count)
                                                      : slave_read_raw(file, terminal, buffer, count);
    terminal_lock_release(terminal);
    return result;
}

static int64_t slave_transmit(open_file_t *file, terminal_t *terminal, const uint8_t *bytes, uint64_t count) {
    if (!terminal->master_open) return -EIO;
    if (terminal->termios.c_lflag & TOSTOP) {
        int result = terminal_check_change(terminal, SIGTTOU);
        if (result < 0) return result;
    }
    uint64_t done = 0;
    while (done < count) {
        done += terminal_transmit(terminal, bytes + done, count - done);
        if (done == count) break;
        if (!terminal->master_open) return done ? (int64_t)done : -EIO;
        if (file_nonblocking(file)) return done ? (int64_t)done : -EAGAIN;
        int result = wait_unlocked(file, terminal, POLLOUT);
        if (result < 0) return done ? (int64_t)done : result;
    }
    return (int64_t)done;
}

static int64_t slave_write(open_file_t *file, const void *buffer, uint64_t count) {
    terminal_t *terminal = file->private_data;
    terminal_lock_acquire(terminal);
    int64_t result = slave_transmit(file, terminal, buffer, count);
    terminal_lock_release(terminal);
    return result;
}

/* ── Requests: user memory is copied before and after the terminal lock ── */

typedef union request_data {
    struct termios termios;
    struct winsize window;
    int32_t        value;
} request_data_t;

typedef int64_t (*locked_request_t)(terminal_t *terminal, uint64_t request, uint64_t argument, request_data_t *data);

static uint64_t request_input_size(uint64_t request) {
    switch (request) {
    case TCSETS: case TCSETSW: case TCSETSF: return sizeof(struct termios);
    case TIOCSWINSZ:                         return sizeof(struct winsize);
    case TIOCSPGRP: case TIOCSPTLCK:         return sizeof(int32_t);
    default:                                 return 0;
    }
}

static uint64_t request_output_size(uint64_t request) {
    switch (request) {
    case TCGETS:     return sizeof(struct termios);
    case TIOCGWINSZ: return sizeof(struct winsize);
    case TIOCINQ: case TIOCGSID: case TIOCGPGRP: case TIOCGPTN: case TIOCGPTLCK: return sizeof(int32_t);
    default:         return 0;
    }
}

static int64_t request_run(terminal_t *terminal, uint64_t request, uint64_t argument, locked_request_t handler) {
    request_data_t data;
    uint64_t input = request_input_size(request), output = request_output_size(request);
    if (input && copy_from_user(&data, argument, input) < 0) return -EFAULT;
    terminal_lock_acquire(terminal);
    int64_t result = handler(terminal, request, argument, &data);
    terminal_lock_release(terminal);
    return result == 0 && output ? copy_to_user(argument, &data, output) : result;
}

static void window_size_set(terminal_t *terminal, const struct winsize *size) {
    if (memory_equal(size, &terminal->window, sizeof(*size))) return;
    terminal->window = *size;
    terminal_signal_foreground(terminal, SIGWINCH);
}

static int64_t flush_queues(terminal_t *terminal, uint64_t queues) {
    if (queues > TCIOFLUSH) return -EINVAL;
    terminal_flush(terminal, (int)queues);
    return 0;
}

/* The requests both sides answer. */
static int64_t common_request(terminal_t *terminal, uint64_t request, uint64_t argument, request_data_t *data) {
    switch (request) {
    case TCGETS:     data->termios = terminal->termios; return 0;
    case TCSETS: case TCSETSW: case TCSETSF: terminal_set_termios(terminal, &data->termios, request == TCSETSF); return 0;
    case TIOCGWINSZ: data->window = terminal->window; return 0;
    case TIOCSWINSZ: window_size_set(terminal, &data->window); return 0;
    case TIOCINQ:    data->value = (int32_t)terminal_input_available(terminal); return 0;
    case TCFLSH:     return flush_queues(terminal, argument);
    case TCSBRK:     return 0;
    default:         return -ENOTTY;
    }
}

static int64_t job_control_request(terminal_t *terminal, uint64_t request, uint64_t argument, request_data_t *data) {
    linux_process_t *process = linux_current_process();
    switch (request) {
    case TIOCSCTTY: return terminal_acquire(terminal, process, argument == 1);
    case TIOCNOTTY: return terminal_give_up(terminal, process);
    case TIOCGSID:
        data->value = terminal->session;
        return terminal->session ? 0 : -ENOTTY;
    case TIOCGPGRP:
        data->value = terminal->foreground_group;
        return terminal_is_controlling(terminal, process) ? 0 : -ENOTTY;
    case TIOCSPGRP: return terminal_set_foreground(terminal, data->value);
    default:        return -ENOTTY;
    }
}

static int64_t slave_request(terminal_t *terminal, uint64_t request, uint64_t argument, request_data_t *data) {
    if (!terminal->master_open) return -EIO;
    if (request == TCSETS || request == TCSETSW || request == TCSETSF) {
        int result = terminal_check_change(terminal, SIGTTOU);
        if (result < 0) return result;
    }
    int64_t result = common_request(terminal, request, argument, data);
    return result == -ENOTTY ? job_control_request(terminal, request, argument, data) : result;
}

static int64_t slave_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    return request_run(file->private_data, request, argument, slave_request);
}

static void slave_release(open_file_t *file) {
    terminal_t *terminal = file->private_data;
    terminal_lock_acquire(terminal);
    if (--terminal->slave_files == 0) {
        linux_wait_queue_wake(&terminal->master_readable, LINUX_WAKE_ALL);
        linux_wait_queue_wake(&terminal->master_writable, LINUX_WAKE_ALL);
    }
    terminal_lock_release(terminal);
    terminal_release(terminal);
    vnode_file_release(file);
}

static const file_operations_t slave_operations = {
    .read = slave_read, .write = slave_write, .poll = slave_poll, .ioctl = slave_ioctl, .release = slave_release,
    .lock_free = 1,
};

/* Opening a slave without O_NOCTTY makes it the controlling terminal of a session leader that has none (POSIX). */
static int slave_attach(terminal_t *terminal, open_file_t *file) {
    terminal_lock_acquire(terminal);
    int result = !terminal->master_open || terminal->locked ? -EIO : 0;
    if (result == 0) {
        terminal->slave_files++;
        terminal->slave_opened = 1;
        file->operations = &slave_operations;
        file->private_data = terminal_retain(terminal);
        if (!(file->status_flags & O_NOCTTY)) terminal_acquire(terminal, linux_current_process(), 0);
    }
    terminal_lock_release(terminal);
    return result;
}

/* ── Master side: the program that drives the terminal ───────────────── */

static int master_poll(open_file_t *file, poll_table_t *table) {
    terminal_t *terminal = file->private_data;
    poll_wait(table, &terminal->master_readable);
    poll_wait(table, &terminal->master_writable);
    int ready = 0;
    if (terminal_output_space(terminal) < TERMINAL_BUFFER_SIZE) ready |= POLLIN;
    if (terminal_input_space(terminal) > 0) ready |= POLLOUT;
    if (__atomic_load_n(&terminal->slave_opened, __ATOMIC_ACQUIRE) && !__atomic_load_n(&terminal->slave_files, __ATOMIC_ACQUIRE))
        ready |= POLLHUP;
    return ready;
}

static int64_t master_take(open_file_t *file, terminal_t *terminal, uint8_t *buffer, uint64_t count) {
    for (;;) {
        uint64_t taken = terminal_take_output(terminal, buffer, count);
        if (taken) return (int64_t)taken;
        if (terminal->slave_opened && !terminal->slave_files) return -EIO;
        int result = wait_unlocked(file, terminal, POLLIN);
        if (result < 0) return result;
    }
}

static int64_t master_read(open_file_t *file, void *buffer, uint64_t count) {
    terminal_t *terminal = file->private_data;
    if (!count) return 0;
    terminal_lock_acquire(terminal);
    int64_t result = master_take(file, terminal, buffer, count);
    terminal_lock_release(terminal);
    return result;
}

static int64_t master_give(open_file_t *file, terminal_t *terminal, const uint8_t *bytes, uint64_t count) {
    uint64_t done = 0;
    while (done < count) {
        done += terminal_receive(terminal, bytes + done, count - done);
        if (done == count) break;
        if (file_nonblocking(file)) return done ? (int64_t)done : -EAGAIN;
        int result = wait_unlocked(file, terminal, POLLOUT);
        if (result < 0) return done ? (int64_t)done : result;
    }
    return (int64_t)done;
}

static int64_t master_write(open_file_t *file, const void *buffer, uint64_t count) {
    terminal_t *terminal = file->private_data;
    terminal_lock_acquire(terminal);
    int64_t result = master_give(file, terminal, buffer, count);
    terminal_lock_release(terminal);
    return result;
}

static int64_t master_request(terminal_t *terminal, uint64_t request, uint64_t argument, request_data_t *data) {
    switch (request) {
    case TIOCGPTN:   data->value = (int32_t)terminal->index; return 0;
    case TIOCGPTLCK: data->value = terminal->locked; return 0;
    case TIOCSPTLCK: terminal->locked = data->value != 0; return 0;
    case TIOCGPGRP:  data->value = terminal->foreground_group; return 0;
    default:         return common_request(terminal, request, argument, data);
    }
}

static int64_t master_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    return request_run(file->private_data, request, argument, master_request);
}

static void slave_name(const terminal_t *terminal, char *name) { format_text(name, NAME_CAPACITY, "%u", terminal->index); }

/* The slave is hung up: its readers see end of file, its session is sent SIGHUP, and the node goes away. */
static void master_release(open_file_t *file) {
    terminal_t *terminal = file->private_data;
    char name[NAME_CAPACITY];
    terminal_lock_acquire(terminal);
    terminal->master_open = 0;
    terminal_hangup_session(terminal);
    terminal_lock_release(terminal);
    slave_name(terminal, name);
    vfs_lock_acquire();
    ramfs_remove(slave_directory, name);
    id_table_remove(&terminal_ids, terminal->index);
    vfs_lock_release();
    linux_wait_queue_wake(&terminal->slave_readable, LINUX_WAKE_ALL);
    linux_wait_queue_wake(&terminal->slave_writable, LINUX_WAKE_ALL);
    terminal_release(terminal);
    vnode_file_release(file);
}

static const file_operations_t master_operations = {
    .read = master_read, .write = master_write, .poll = master_poll, .ioctl = master_ioctl, .release = master_release,
    .lock_free = 1,
};

/* ── Device nodes: /dev/pts/N, /dev/ptmx and /dev/tty, under the VFS lock ── */

static int slave_node_open(vnode_t *vnode, open_file_t *file) { return slave_attach(vnode->private, file); }

static void slave_node_release(vnode_t *vnode) {
    if (!vnode_release_finish(vnode) || vnode->link_count) return;
    terminal_release(vnode->private);
    kfree(vnode);
}

static vnode_ops_t slave_node_operations = { .open = slave_node_open, .release = slave_node_release, .lock_free = 1 };

static int slave_node_create(terminal_t *terminal) {
    char name[NAME_CAPACITY];
    slave_name(terminal, name);
    vnode_t *node = ramfs_create_node(slave_directory, name, VFS_TYPE_CHR, &slave_node_operations, terminal);
    if (!node) return -ENOMEM;
    terminal_retain(terminal);
    node->represented_device = vfs_device_encode(PTY_SLAVE_MAJOR + terminal->index / PTY_SLAVES_PER_MAJOR, terminal->index % PTY_SLAVES_PER_MAJOR);
    node->uid = current_credentials()->fsuid;
    ramfs_set_access(node, SLAVE_MODE, DEVICE_GROUP_TTY);
    return 0;
}

static int master_node_open(vnode_t *vnode, open_file_t *file) {
    (void)vnode;
    if (terminal_ids.count >= TERMINAL_MAXIMUM) return -ENOSPC;
    terminal_t *terminal = terminal_create(0);
    if (!terminal) return -ENOMEM;
    if (!id_table_allocate(&terminal_ids, NULL, &terminal->index)) { terminal_release(terminal); return -ENOMEM; }
    int result = slave_node_create(terminal);
    if (result < 0) {
        id_table_remove(&terminal_ids, terminal->index);
        terminal_release(terminal);
        return result;
    }
    file->operations = &master_operations;
    file->private_data = terminal;
    return 0;
}

static int controlling_node_open(vnode_t *vnode, open_file_t *file) {
    (void)vnode;
    terminal_t *terminal = terminal_process_controlling(linux_current_process());
    int result = terminal ? slave_attach(terminal, file) : -ENXIO;
    terminal_release(terminal);
    return result;
}

static vnode_ops_t master_node_operations = { .open = master_node_open, .lock_free = 1 };
static vnode_ops_t controlling_node_operations = { .open = controlling_node_open, .lock_free = 1 };

static void device_node_create(vnode_t *directory, const char *name, vnode_ops_t *operations, uint32_t device) {
    vnode_t *node = ramfs_create_node(directory, name, VFS_TYPE_CHR, operations, NULL);
    if (!node) return;
    node->represented_device = device;
    ramfs_set_access(node, DEVICE_WORLD_MODE, 0);
}

void pseudoterminal_initialize(vnode_t *device_directory) {
    slave_directory = ramfs_mkdir(device_directory, "pts");
    device_node_create(device_directory, "ptmx", &master_node_operations, vfs_device_encode(PTY_MASTER_MAJOR, PTY_MASTER_MINOR));
    device_node_create(device_directory, "tty", &controlling_node_operations, vfs_device_encode(PTY_MASTER_MAJOR, TTY_MINOR));
}
