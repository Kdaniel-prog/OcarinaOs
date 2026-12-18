#include "pseudoterminal.h"
#include "compatibility/linux/terminal/terminal.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/file/fd.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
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

static id_table_t terminal_ids = ID_TABLE_INITIALIZER(0);
static vnode_t *slave_directory;

/* ── Slave side: what a process sees as its terminal ─────────────────── */

static int slave_poll(open_file_t *file, poll_table_t *table) {
    terminal_t *terminal = file->private_data;
    poll_wait(table, &terminal->slave_readable);
    poll_wait(table, &terminal->slave_writable);
    int ready = 0;
    if (terminal_input_ready(terminal)) ready |= POLLIN;
    if (!terminal->master_open) return ready | POLLHUP;
    if (terminal_output_space(terminal) >= 2) ready |= POLLOUT;
    return ready;
}

static int64_t slave_read_canonical(open_file_t *file, terminal_t *terminal, uint8_t *buffer, uint64_t count) {
    for (;;) {
        int64_t taken = terminal_take_input(terminal, buffer, count);
        if (taken >= 0) return taken;
        if (!terminal->master_open) return 0;
        if (file_nonblocking(file)) return -EAGAIN;
        int result = file_wait_ready(file, POLLIN);
        if (result < 0) return result;
    }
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
        uint32_t available = terminal->input_committed - terminal->input_read;
        if (available != known) {
            known = available;
            if (minimum && timeout && available) deadline = tick_count + timeout;
        }
        if (available >= needed || !terminal->master_open || (deadline && tick_count >= deadline)) break;
        if (file_nonblocking(file)) { if (!available) result = -EAGAIN; break; }
        if (set.error) { result = set.error; break; }
        if (poll_set_sleep(&set, deadline) == WAIT_INTERRUPTED) { result = -ERESTARTSYS; break; }
    }
    poll_set_finish(&set);
    if (result < 0) return result;
    int64_t taken = terminal_take_input(terminal, buffer, count);
    return taken < 0 ? 0 : taken;
}

static int64_t slave_read(open_file_t *file, void *buffer, uint64_t count) {
    terminal_t *terminal = file->private_data;
    if (!count || !terminal->master_open) return 0;
    int result = terminal_check_change(terminal, SIGTTIN);
    if (result < 0) return result;
    if (terminal->termios.c_lflag & ICANON) return slave_read_canonical(file, terminal, buffer, count);
    return slave_read_raw(file, terminal, buffer, count);
}

static int64_t slave_write(open_file_t *file, const void *buffer, uint64_t count) {
    terminal_t *terminal = file->private_data;
    if (!terminal->master_open) return -EIO;
    if (terminal->termios.c_lflag & TOSTOP) {
        int result = terminal_check_change(terminal, SIGTTOU);
        if (result < 0) return result;
    }
    uint64_t done = 0;
    while (done < count) {
        done += terminal_transmit(terminal, (const uint8_t *)buffer + done, count - done);
        if (done == count) break;
        if (!terminal->master_open) return done ? (int64_t)done : -EIO;
        if (file_nonblocking(file)) return done ? (int64_t)done : -EAGAIN;
        int result = file_wait_ready(file, POLLOUT);
        if (result < 0) return done ? (int64_t)done : result;
    }
    return (int64_t)done;
}

static int is_controlling(const linux_process_t *process, const terminal_t *terminal) {
    return process->terminal == terminal && terminal->session == process->session;
}

static int64_t set_foreground_group(terminal_t *terminal, uint64_t argument) {
    linux_process_t *process = linux_current_process();
    if (!is_controlling(process, terminal)) return -ENOTTY;
    int result = terminal_check_change(terminal, SIGTTOU);
    if (result < 0) return result;
    int32_t group;
    if (get_user(group, argument) < 0) return -EFAULT;
    if (group < 0) return -EINVAL;
    if (!linux_process_group_in_session(group, process->session)) return -EPERM;
    terminal->foreground_group = group;
    return 0;
}

static int64_t give_up_terminal(terminal_t *terminal) {
    linux_process_t *process = linux_current_process();
    if (process->terminal != terminal) return -ENOTTY;
    if (terminal->session == linux_pid(process)) {
        terminal_hangup_session(terminal);
    } else {
        terminal_release(process->terminal);
        process->terminal = NULL;
    }
    return 0;
}

static int64_t slave_job_control_ioctl(terminal_t *terminal, uint64_t request, uint64_t argument) {
    linux_process_t *process = linux_current_process();
    switch (request) {
    case TIOCSCTTY: return terminal_acquire(terminal, process, argument == 1);
    case TIOCNOTTY: return give_up_terminal(terminal);
    case TIOCGSID:  return terminal->session ? put_user(terminal->session, argument) : -ENOTTY;
    case TIOCGPGRP: return is_controlling(process, terminal) ? put_user(terminal->foreground_group, argument) : -ENOTTY;
    case TIOCSPGRP: return set_foreground_group(terminal, argument);
    default:        return -ENOTTY;
    }
}

/* ── Requests both sides answer ──────────────────────────────────────── */

static int64_t set_attributes(terminal_t *terminal, uint64_t request, uint64_t argument) {
    struct termios termios;
    if (copy_from_user(&termios, argument, sizeof(termios)) < 0) return -EFAULT;
    terminal_set_termios(terminal, &termios, request == TCSETSF);
    return 0;
}

static int64_t set_window_size(terminal_t *terminal, uint64_t argument) {
    struct winsize size;
    if (copy_from_user(&size, argument, sizeof(size)) < 0) return -EFAULT;
    if (memory_equal(&size, &terminal->window, sizeof(size))) return 0;
    terminal->window = size;
    terminal_signal_foreground(terminal, SIGWINCH);
    return 0;
}

static int64_t flush_queues(terminal_t *terminal, uint64_t queues) {
    if (queues > TCIOFLUSH) return -EINVAL;
    terminal_flush(terminal, (int)queues);
    return 0;
}

static int64_t common_ioctl(terminal_t *terminal, uint64_t request, uint64_t argument) {
    switch (request) {
    case TCGETS:    return copy_to_user(argument, &terminal->termios, sizeof(terminal->termios));
    case TCSETS: case TCSETSW: case TCSETSF: return set_attributes(terminal, request, argument);
    case TIOCGWINSZ: return copy_to_user(argument, &terminal->window, sizeof(terminal->window));
    case TIOCSWINSZ: return set_window_size(terminal, argument);
    case TIOCINQ:   return put_user((int32_t)(terminal->input_committed - terminal->input_read), argument);
    case TCFLSH:    return flush_queues(terminal, argument);
    case TCSBRK:    return 0;
    default:        return -ENOTTY;
    }
}

static int64_t slave_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    terminal_t *terminal = file->private_data;
    if (!terminal->master_open) return -EIO;
    if (request == TCSETS || request == TCSETSW || request == TCSETSF) {
        int result = terminal_check_change(terminal, SIGTTOU);
        if (result < 0) return result;
    }
    int64_t result = common_ioctl(terminal, request, argument);
    return result == -ENOTTY ? slave_job_control_ioctl(terminal, request, argument) : result;
}

static void slave_release(open_file_t *file) {
    terminal_t *terminal = file->private_data;
    if (--terminal->slave_files == 0) {
        linux_wait_queue_wake(&terminal->master_readable, LINUX_WAKE_ALL);
        linux_wait_queue_wake(&terminal->master_writable, LINUX_WAKE_ALL);
    }
    terminal_release(terminal);
    vnode_file_release(file);
}

static const file_operations_t slave_operations = {
    .read = slave_read, .write = slave_write, .poll = slave_poll, .ioctl = slave_ioctl, .release = slave_release,
};

/* Opening a slave without O_NOCTTY makes it the controlling terminal of a session leader that has none (POSIX). */
static int slave_attach(terminal_t *terminal, open_file_t *file) {
    if (!terminal->master_open || terminal->locked) return -EIO;
    terminal->slave_files++;
    terminal->slave_opened = 1;
    file->operations = &slave_operations;
    file->private_data = terminal_retain(terminal);
    if (!(file->status_flags & O_NOCTTY)) terminal_acquire(terminal, linux_current_process(), 0);
    return 0;
}

/* ── Master side: the program that drives the terminal ───────────────── */

static int master_poll(open_file_t *file, poll_table_t *table) {
    terminal_t *terminal = file->private_data;
    poll_wait(table, &terminal->master_readable);
    poll_wait(table, &terminal->master_writable);
    int ready = 0;
    if (terminal->output_read != terminal->output_write) ready |= POLLIN;
    if (terminal_input_space(terminal) > 0) ready |= POLLOUT;
    if (terminal->slave_opened && !terminal->slave_files) ready |= POLLHUP;
    return ready;
}

static int64_t master_read(open_file_t *file, void *buffer, uint64_t count) {
    terminal_t *terminal = file->private_data;
    if (!count) return 0;
    for (;;) {
        uint64_t taken = terminal_take_output(terminal, buffer, count);
        if (taken) return (int64_t)taken;
        if (terminal->slave_opened && !terminal->slave_files) return -EIO;
        int result = file_wait_ready(file, POLLIN);
        if (result < 0) return result;
    }
}

static int64_t master_write(open_file_t *file, const void *buffer, uint64_t count) {
    terminal_t *terminal = file->private_data;
    uint64_t done = 0;
    while (done < count) {
        done += terminal_receive(terminal, (const uint8_t *)buffer + done, count - done);
        if (done == count) break;
        if (file_nonblocking(file)) return done ? (int64_t)done : -EAGAIN;
        int result = file_wait_ready(file, POLLOUT);
        if (result < 0) return done ? (int64_t)done : result;
    }
    return (int64_t)done;
}

static int64_t master_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    terminal_t *terminal = file->private_data;
    int32_t locked;
    switch (request) {
    case TIOCGPTN:   return put_user(terminal->index, argument);
    case TIOCGPTLCK: return put_user((int32_t)terminal->locked, argument);
    case TIOCSPTLCK:
        if (get_user(locked, argument) < 0) return -EFAULT;
        terminal->locked = locked != 0;
        return 0;
    case TIOCGPGRP:  return put_user(terminal->foreground_group, argument);
    default:         return common_ioctl(terminal, request, argument);
    }
}

static void slave_name(const terminal_t *terminal, char *name) { format_text(name, NAME_CAPACITY, "%u", terminal->index); }

/* The slave is hung up: its readers see end of file, its session is sent SIGHUP, and the node goes away. */
static void master_release(open_file_t *file) {
    terminal_t *terminal = file->private_data;
    char name[NAME_CAPACITY];
    terminal->master_open = 0;
    terminal_hangup_session(terminal);
    slave_name(terminal, name);
    ramfs_remove(slave_directory, name);
    id_table_remove(&terminal_ids, terminal->index);
    linux_wait_queue_wake(&terminal->slave_readable, LINUX_WAKE_ALL);
    linux_wait_queue_wake(&terminal->slave_writable, LINUX_WAKE_ALL);
    terminal_release(terminal);
    vnode_file_release(file);
}

static const file_operations_t master_operations = {
    .read = master_read, .write = master_write, .poll = master_poll, .ioctl = master_ioctl, .release = master_release,
};

/* ── Device nodes: /dev/pts/N, /dev/ptmx and /dev/tty ────────────────── */

static int slave_node_open(vnode_t *vnode, open_file_t *file) { return slave_attach(vnode->private, file); }

static void slave_node_release(vnode_t *vnode) {
    if (!vnode_release_finish(vnode) || vnode->link_count) return;
    terminal_release(vnode->private);
    kfree(vnode);
}

static vnode_ops_t slave_node_operations = { .open = slave_node_open, .release = slave_node_release };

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
    terminal_t *terminal = linux_current_process()->terminal;
    return terminal ? slave_attach(terminal, file) : -ENXIO;
}

static vnode_ops_t master_node_operations = { .open = master_node_open };
static vnode_ops_t controlling_node_operations = { .open = controlling_node_open };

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
