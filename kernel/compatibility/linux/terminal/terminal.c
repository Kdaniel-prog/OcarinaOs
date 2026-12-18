#include "terminal.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/process/credentials/credentials.h"
#include "mm/heap/heap.h"
#include "vfs/vfs.h"

#define BUFFER_MASK        (TERMINAL_BUFFER_SIZE - 1)
#define CONTROL(letter)    ((letter) & 0x1F)
#define DELETE_CHARACTER   0x7F
#define PTY_SLAVE_MAJOR    136
#define PTY_SLAVES_PER_MAJOR 256

/* The defaults of Linux tty_std_termios, which every new pseudoterminal starts with. */
static const struct termios default_termios = {
    .c_iflag = ICRNL | IXON,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = B38400 | CS8 | CREAD | HUPCL,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN,
    .c_cc = { [VINTR] = CONTROL('C'), [VQUIT] = CONTROL('\\'), [VERASE] = DELETE_CHARACTER, [VKILL] = CONTROL('U'),
              [VEOF] = CONTROL('D'), [VMIN] = 1, [VSTART] = CONTROL('Q'), [VSTOP] = CONTROL('S'),
              [VSUSP] = CONTROL('Z'), [VREASE] = CONTROL('R'), [VDISCARD] = CONTROL('O'),
              [VWERASE] = CONTROL('W'), [VLNEXT] = CONTROL('V') },
};

terminal_t *terminal_create(uint32_t index) {
    terminal_t *terminal = kmalloc(sizeof(terminal_t));
    if (!terminal) return NULL;
    memory_set(terminal, 0, sizeof(terminal_t));
    terminal->reference_count = 1;
    terminal->index = index;
    terminal->master_open = 1;
    terminal->locked = 1;
    terminal->termios = default_termios;
    return terminal;
}

terminal_t *terminal_retain(terminal_t *terminal) {
    if (terminal) terminal->reference_count++;
    return terminal;
}

void terminal_release(terminal_t *terminal) {
    if (terminal && --terminal->reference_count == 0) kfree(terminal);
}

/* ── Buffers ─────────────────────────────────────────────────────────── */

uint32_t terminal_input_space(const terminal_t *terminal) {
    return TERMINAL_BUFFER_SIZE - (terminal->input_write - terminal->input_read);
}

uint32_t terminal_output_space(const terminal_t *terminal) {
    return TERMINAL_BUFFER_SIZE - (terminal->output_write - terminal->output_read);
}

int terminal_input_ready(const terminal_t *terminal) { return terminal->input_committed != terminal->input_read; }

static int terminator_at(const terminal_t *terminal, uint32_t index) {
    uint32_t slot = index & BUFFER_MASK;
    return (terminal->terminators[slot >> 3] >> (slot & 7)) & 1;
}

static void input_store(terminal_t *terminal, uint8_t character, int terminator) {
    uint32_t slot = terminal->input_write & BUFFER_MASK;
    terminal->input[slot] = character;
    if (terminator) terminal->terminators[slot >> 3] |= (uint8_t)(1u << (slot & 7));
    else terminal->terminators[slot >> 3] &= (uint8_t)~(1u << (slot & 7));
    terminal->input_write++;
}

static void output_store(terminal_t *terminal, uint8_t character) {
    if (terminal_output_space(terminal) == 0) return;
    terminal->output[terminal->output_write++ & BUFFER_MASK] = character;
}

/* Output processing: OPOST with ONLCR turns a newline into carriage return and newline. */
static void output_character(terminal_t *terminal, uint8_t character) {
    uint32_t flags = terminal->termios.c_oflag;
    if (character == '\n' && (flags & OPOST) && (flags & ONLCR)) output_store(terminal, '\r');
    output_store(terminal, character);
}

void terminal_flush(terminal_t *terminal, int queues) {
    if (queues == TCIFLUSH || queues == TCIOFLUSH) {
        terminal->input_read = terminal->input_committed = terminal->input_write;
        linux_wait_queue_wake(&terminal->master_writable, POLLOUT);
    }
    if (queues == TCOFLUSH || queues == TCIOFLUSH) {
        terminal->output_read = terminal->output_write;
        linux_wait_queue_wake(&terminal->slave_writable, POLLOUT);
    }
}

/* ── Line discipline ─────────────────────────────────────────────────── */

static int control_character(uint8_t character) { return (character < 0x20 && character != '\t' && character != '\n') || character == DELETE_CHARACTER; }

static void echo_character(terminal_t *terminal, uint8_t character) {
    uint32_t flags = terminal->termios.c_lflag;
    if (character == '\n') {
        if (flags & (ECHO | ECHONL)) output_character(terminal, '\n');
        return;
    }
    if (!(flags & ECHO)) return;
    if ((flags & ECHOCTL) && control_character(character)) {
        output_store(terminal, '^');
        output_store(terminal, character == DELETE_CHARACTER ? '?' : (uint8_t)(character + 0x40));
        return;
    }
    output_character(terminal, character);
}

static void echo_erased(terminal_t *terminal, uint8_t character) {
    uint32_t flags = terminal->termios.c_lflag;
    if (!(flags & ECHO)) return;
    if (!(flags & ECHOE)) { echo_character(terminal, terminal->termios.c_cc[VERASE]); return; }
    int columns = (flags & ECHOCTL) && control_character(character) ? 2 : 1;
    for (int column = 0; column < columns; column++) {
        output_store(terminal, '\b');
        output_store(terminal, ' ');
        output_store(terminal, '\b');
    }
}

static void erase_character(terminal_t *terminal) {
    if (terminal->input_write == terminal->input_committed) return;
    terminal->input_write--;
    echo_erased(terminal, terminal->input[terminal->input_write & BUFFER_MASK]);
}

static int pending_blank(const terminal_t *terminal) {
    uint8_t last = terminal->input[(terminal->input_write - 1) & BUFFER_MASK];
    return last == ' ' || last == '\t';
}

static void erase_word(terminal_t *terminal) {
    while (terminal->input_write != terminal->input_committed && pending_blank(terminal)) erase_character(terminal);
    while (terminal->input_write != terminal->input_committed && !pending_blank(terminal)) erase_character(terminal);
}

static void kill_line(terminal_t *terminal) {
    if (terminal->termios.c_lflag & ECHOKE) {
        while (terminal->input_write != terminal->input_committed) erase_character(terminal);
        return;
    }
    terminal->input_write = terminal->input_committed;
    if (terminal->termios.c_lflag & ECHOK) output_character(terminal, '\n');
}

static void commit_input(terminal_t *terminal) { terminal->input_committed = terminal->input_write; }

static void store_character(terminal_t *terminal, uint8_t character) {
    if (terminal_input_space(terminal) == 0) return;
    echo_character(terminal, character);
    input_store(terminal, character, 0);
    if (!(terminal->termios.c_lflag & ICANON)) commit_input(terminal);
}

static void end_line(terminal_t *terminal, uint8_t character, int echo) {
    if (terminal_input_space(terminal) == 0) return;
    if (echo) echo_character(terminal, character);
    input_store(terminal, character, 1);
    commit_input(terminal);
}

static int is_control(const terminal_t *terminal, uint8_t character, int index) {
    return character && character == terminal->termios.c_cc[index];
}

/* The editing characters of canonical mode; returns 1 when character was consumed. */
static int canonical_character(terminal_t *terminal, uint8_t character) {
    int extended = (terminal->termios.c_lflag & IEXTEN) != 0;
    if (extended && is_control(terminal, character, VLNEXT)) {
        terminal->literal_next = 1;
        if ((terminal->termios.c_lflag & (ECHO | ECHOCTL)) == (ECHO | ECHOCTL)) { output_store(terminal, '^'); output_store(terminal, '\b'); }
    } else if (is_control(terminal, character, VERASE)) {
        erase_character(terminal);
    } else if (extended && is_control(terminal, character, VWERASE)) {
        erase_word(terminal);
    } else if (is_control(terminal, character, VKILL)) {
        kill_line(terminal);
    } else if (is_control(terminal, character, VEOF)) {
        end_line(terminal, character, 0);
    } else if (character == '\n' || is_control(terminal, character, VEOL) || (extended && is_control(terminal, character, VEOL2))) {
        end_line(terminal, character, 1);
    } else {
        return 0;
    }
    return 1;
}

static int signal_of(const terminal_t *terminal, uint8_t character) {
    if (is_control(terminal, character, VINTR)) return SIGINT;
    if (is_control(terminal, character, VQUIT)) return SIGQUIT;
    if (is_control(terminal, character, VSUSP)) return SIGTSTP;
    return 0;
}

void terminal_signal_foreground(terminal_t *terminal, int signal) {
    if (terminal->foreground_group) signal_send_group(terminal->foreground_group, signal);
}

static void receive_character(terminal_t *terminal, uint8_t character) {
    uint32_t input_flags = terminal->termios.c_iflag, local_flags = terminal->termios.c_lflag;
    if (terminal->literal_next) {
        terminal->literal_next = 0;
        store_character(terminal, character);
        return;
    }
    int signal = (local_flags & ISIG) ? signal_of(terminal, character) : 0;
    if (signal) {
        echo_character(terminal, character);
        if (!(local_flags & NOFLSH)) terminal_flush(terminal, TCIFLUSH);
        terminal_signal_foreground(terminal, signal);
        return;
    }
    if (character == '\r') {
        if (input_flags & IGNCR) return;
        if (input_flags & ICRNL) character = '\n';
    } else if (character == '\n' && (input_flags & INLCR)) {
        character = '\r';
    }
    if ((local_flags & ICANON) && canonical_character(terminal, character)) return;
    store_character(terminal, character);
}

uint64_t terminal_receive(terminal_t *terminal, const uint8_t *bytes, uint64_t count) {
    uint64_t taken = 0;
    while (taken < count) {
        if (terminal_input_space(terminal) == 0) {
            if (terminal_input_ready(terminal)) break;   /* a reader will make room */
            taken++;                                     /* a line longer than the buffer: drop, as Linux n_tty does */
            continue;
        }
        receive_character(terminal, bytes[taken++]);
    }
    if (taken) {
        linux_wait_queue_wake(&terminal->slave_readable, POLLIN);
        linux_wait_queue_wake(&terminal->master_readable, POLLIN);
    }
    return taken;
}

uint64_t terminal_transmit(terminal_t *terminal, const uint8_t *bytes, uint64_t count) {
    uint64_t taken = 0;
    while (taken < count && terminal_output_space(terminal) >= 2) output_character(terminal, bytes[taken++]);
    if (taken) linux_wait_queue_wake(&terminal->master_readable, POLLIN);
    return taken;
}

/* A canonical read returns one line: the bytes up to a terminator, which is dropped when it is the end-of-file character. */
static int64_t take_line(terminal_t *terminal, uint8_t *buffer, uint64_t count) {
    uint64_t copied = 0;
    while (terminal->input_read != terminal->input_committed && copied < count) {
        uint32_t index = terminal->input_read++;
        uint8_t character = terminal->input[index & BUFFER_MASK];
        int terminator = terminator_at(terminal, index);
        if (terminator && character != '\n' && is_control(terminal, character, VEOF)) break;
        buffer[copied++] = character;
        if (terminator) break;
    }
    return (int64_t)copied;
}

static int64_t take_bytes(terminal_t *terminal, uint8_t *buffer, uint64_t count) {
    uint64_t copied = 0;
    while (terminal->input_read != terminal->input_committed && copied < count)
        buffer[copied++] = terminal->input[terminal->input_read++ & BUFFER_MASK];
    return (int64_t)copied;
}

int64_t terminal_take_input(terminal_t *terminal, uint8_t *buffer, uint64_t count) {
    if (!terminal_input_ready(terminal)) return -1;
    int64_t copied = (terminal->termios.c_lflag & ICANON) ? take_line(terminal, buffer, count) : take_bytes(terminal, buffer, count);
    linux_wait_queue_wake(&terminal->master_writable, POLLOUT);
    return copied;
}

uint64_t terminal_take_output(terminal_t *terminal, uint8_t *buffer, uint64_t count) {
    uint64_t copied = 0;
    while (terminal->output_read != terminal->output_write && copied < count)
        buffer[copied++] = terminal->output[terminal->output_read++ & BUFFER_MASK];
    if (copied) linux_wait_queue_wake(&terminal->slave_writable, POLLOUT);
    return copied;
}

void terminal_set_termios(terminal_t *terminal, const struct termios *termios, int flush_input) {
    int was_canonical = (terminal->termios.c_lflag & ICANON) != 0;
    terminal->termios = *termios;
    terminal->literal_next = 0;
    if (flush_input) terminal_flush(terminal, TCIFLUSH);
    if (was_canonical && !(termios->c_lflag & ICANON)) {
        commit_input(terminal);
        linux_wait_queue_wake(&terminal->slave_readable, POLLIN);
    }
}

/* ── Job control ─────────────────────────────────────────────────────── */

/* POSIX: a background process that reads, or writes with TOSTOP, gets SIGTTIN or SIGTTOU; ignoring it or an orphaned group gets EIO. */
int terminal_check_change(terminal_t *terminal, int signal) {
    linux_thread_t *thread = linux_current_thread();
    linux_process_t *process = thread->process;
    if (process->terminal != terminal || terminal->session != process->session) return 0;
    if (process->process_group == terminal->foreground_group) return 0;
    if (signal_blocked_or_ignored(thread, signal)) return signal == SIGTTIN ? -EIO : 0;
    if (signal_group_orphaned(process->process_group, process->session)) return -EIO;
    signal_send_group(process->process_group, signal);
    return -ERESTARTSYS;
}

/* Every session member loses the terminal: a scan of the process table, which only a hang-up or a session leader's exit makes. */
static void detach_session(terminal_t *terminal) {
    terminal_retain(terminal);
    for (linux_process_t *process = linux_process_table(); process; process = process->next_in_table) {
        if (process->terminal != terminal) continue;
        process->terminal = NULL;
        terminal_release(terminal);
    }
    terminal->session = 0;
    terminal->foreground_group = 0;
    terminal_release(terminal);
}

int terminal_acquire(terminal_t *terminal, linux_process_t *process, int steal) {
    if (process->session != linux_pid(process)) return -EPERM;
    if (process->terminal) return process->terminal == terminal ? 0 : -EPERM;
    if (terminal->session) {
        if (!steal || !capable(CAP_SYS_ADMIN)) return -EPERM;
        detach_session(terminal);
    }
    process->terminal = terminal_retain(terminal);
    terminal->session = process->session;
    terminal->foreground_group = process->process_group;
    return 0;
}

static void send_hangup(terminal_t *terminal) {
    signal_information_t information = { .code = SI_KERNEL };
    linux_process_t *leader = linux_process_find(terminal->session);
    if (terminal->foreground_group) {
        signal_send_group(terminal->foreground_group, SIGHUP);
        signal_send_group(terminal->foreground_group, SIGCONT);
    }
    if (leader && leader->process_group != terminal->foreground_group) {
        signal_send_process(leader, SIGHUP, &information);
        signal_send_process(leader, SIGCONT, &information);
    }
}

void terminal_hangup_session(terminal_t *terminal) {
    if (!terminal->session) return;
    send_hangup(terminal);
    detach_session(terminal);
}

/* ── Process lifetime ────────────────────────────────────────────────── */

void terminal_process_forked(linux_process_t *child, const linux_process_t *parent) {
    child->terminal = terminal_retain(parent->terminal);
}

void terminal_process_session_started(linux_process_t *process) {
    terminal_release(process->terminal);
    process->terminal = NULL;
}

/* The session leader died: the foreground group is hung up and the session loses the terminal (the slave stays open). */
void terminal_process_exited(linux_process_t *process) {
    terminal_t *terminal = process->terminal;
    if (!terminal || terminal->session != linux_pid(process)) return;
    terminal_hangup_session(terminal);
}

void terminal_process_released(linux_process_t *process) {
    terminal_release(process->terminal);
    process->terminal = NULL;
}

uint32_t terminal_process_device(const linux_process_t *process) {
    const terminal_t *terminal = process->terminal;
    if (!terminal) return 0;
    return vfs_device_encode(PTY_SLAVE_MAJOR + terminal->index / PTY_SLAVES_PER_MAJOR, terminal->index % PTY_SLAVES_PER_MAJOR);
}

int32_t terminal_process_foreground_group(const linux_process_t *process) {
    return process->terminal ? process->terminal->foreground_group : -1;
}
