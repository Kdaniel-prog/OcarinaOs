#pragma once
#include <stdint.h>
#include "compatibility/linux/linux_uapi.h"
#include "compatibility/linux/process/wait.h"
#include "lib/locks/sleep_lock.h"
/* Terminals with a line discipline, sessions and job control; see docs/kernel/linux-abi.md ("Terminals"). */

struct linux_process;

#define TERMINAL_BUFFER_SIZE 4096

/* lock guards every field but index; poll reads the buffer indexes and open flags without it (docs/kernel/scheduler.md, "Terminal locks"). */
typedef struct terminal {
    sleep_lock_t       lock;
    int                reference_count;   /* atomic: master file, slave files, the slave node and processes with it as controlling terminal */
    uint32_t           index;             /* the N of /dev/pts/N */
    int                master_open;       /* cleared by the master's last close: the slave side is hung up */
    int                locked;            /* TIOCSPTLCK: the slave cannot be opened yet */
    int                slave_opened;      /* the slave was opened at least once */
    uint32_t           slave_files;       /* open file descriptions of the slave */
    struct termios     termios;
    struct winsize     window;
    int32_t            session;           /* session whose controlling terminal this is, 0 = none */
    int32_t            foreground_group;
    int                literal_next;      /* VLNEXT seen: the next character is taken as typed */
    uint32_t           input_read, input_committed, input_write;   /* free-running indexes into input */
    uint32_t           output_read, output_write;
    uint8_t            terminators[TERMINAL_BUFFER_SIZE / 8];      /* bit: the byte ends a line (canonical mode) */
    uint8_t            input[TERMINAL_BUFFER_SIZE];                /* master to slave, after the line discipline */
    uint8_t            output[TERMINAL_BUFFER_SIZE];               /* slave to master, after output processing */
    linux_wait_queue_t slave_readable, slave_writable, master_readable, master_writable;
} terminal_t;

terminal_t *terminal_create(uint32_t index);
terminal_t *terminal_retain(terminal_t *terminal);
void        terminal_release(terminal_t *terminal);
/* The caller holds a reference; everything below up to the process hooks runs with the lock held. */
void        terminal_lock_acquire(terminal_t *terminal);
void        terminal_lock_release(terminal_t *terminal);

/* Master side: typed characters go through the line discipline; returns how many were taken. */
uint64_t terminal_receive(terminal_t *terminal, const uint8_t *bytes, uint64_t count);
/* Slave side: output processing into the master's queue; returns how many were taken. */
uint64_t terminal_transmit(terminal_t *terminal, const uint8_t *bytes, uint64_t count);
/* Readable bytes now (a canonical line, or any byte), and room in each queue; also safe without the lock (poll). */
int      terminal_input_ready(const terminal_t *terminal);
uint32_t terminal_output_space(const terminal_t *terminal);
uint32_t terminal_input_space(const terminal_t *terminal);
uint32_t terminal_input_available(const terminal_t *terminal);
/* Copies what a read may return into buffer; -1 when the read has to wait. */
int64_t  terminal_take_input(terminal_t *terminal, uint8_t *buffer, uint64_t count);
uint64_t terminal_take_output(terminal_t *terminal, uint8_t *buffer, uint64_t count);
void     terminal_set_termios(terminal_t *terminal, const struct termios *termios, int flush_input);
void     terminal_flush(terminal_t *terminal, int queues);

/* Job control; the process lock is taken inside for the session, group and controlling-terminal fields. */
int  terminal_check_change(terminal_t *terminal, int signal);
int  terminal_acquire(terminal_t *terminal, struct linux_process *process, int steal);
/* TIOCNOTTY: a session leader hangs the session up, any other member only drops the terminal. */
int  terminal_give_up(terminal_t *terminal, struct linux_process *process);
/* The terminal is the controlling terminal of process's session. */
int  terminal_is_controlling(const terminal_t *terminal, struct linux_process *process);
/* TIOCSPGRP: group must be a group of the caller's session. */
int  terminal_set_foreground(terminal_t *terminal, int32_t group);
void terminal_hangup_session(terminal_t *terminal);
void terminal_signal_foreground(terminal_t *terminal, int signal);

/* Hooks of the process lifetime; they take the locks they need. session_started runs under the process lock. */
void    terminal_process_forked(struct linux_process *child, const struct linux_process *parent);
void    terminal_process_session_started(struct linux_process *process);
void    terminal_process_exited(struct linux_process *process);
void    terminal_process_released(struct linux_process *process);
/* The controlling terminal with a reference (opening /dev/tty), or NULL. */
terminal_t *terminal_process_controlling(struct linux_process *process);
/* /proc/<pid>/stat: tty_nr and tpgid of the controlling terminal (0 and -1 without one). */
uint32_t terminal_process_device(const struct linux_process *process);
int32_t  terminal_process_foreground_group(const struct linux_process *process);
