#pragma once
/* io_uring hooks for the rest of the Linux personality; see docs/kernel/linux-abi.md ("io_uring"). */
struct linux_process;

/* Runs the process's woken io_uring requests (Linux task work): io_uring_enter and every return to user mode. */
void io_uring_task_run(struct linux_process *process);
/* Racy on purpose, for the interrupt return check: 1 when requests wait to run. */
int  io_uring_task_work_pending(const struct linux_process *process);
/* Exit and execve (Linux io_uring_task_cancel): the process's requests complete with -ECANCELED. */
void io_uring_task_cancel(struct linux_process *process);
