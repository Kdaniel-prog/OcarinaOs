# Task Manager

`ocarina-task-manager [performance]` (`distribution/desktop/task_manager/`) is the Task Manager of
[design/task-manager-mockup.png](../design/task-manager-mockup.png) and
[design/task-manager-performance-mockup.png](../design/task-manager-performance-mockup.png). Start, the taskbar's own
menu (right click on the empty taskbar) and its pinned button open it. It prints
`[task manager] showing <page>, <count> processes` for the boot tests.

The window has the search field in the middle of its title bar, the navigation on the left (the menu button narrows it
to its icons) and the page on the right. Ctrl+Tab switches the page.

## Sampling
`sampling/` reads `/proc` once a second from a timerfd on the toolkit loop, so between samples the program sleeps:

- `/proc/stat`: the `cpu` line for the whole machine and one `cpuN` line per processor (the first 8 keep a graph);
  busy time is everything but idle and iowait, the load is busy ticks over all ticks since the last sample.
- `/proc/meminfo`: `MemTotal`, `MemAvailable` (in use is the difference) and `Cached`.
- every `/proc/<pid>/stat`: the name, state, user and system time, nice, threads and resident pages; and
  `/proc/<pid>/cmdline` for the program's file name (a kernel thread has none).

A process's CPU share is its ticks since the last sample over the machine's ticks. The new sample is sorted by pid and
each process finds its previous sample by binary search. The last 60 values of each load live in a ring buffer.

## Processes
The table lists the programs that have a desktop entry under "Apps" and every other process under "Background
processes", each with its icon and name (the desktop entry's name when there is one), "Runs as", CPU and memory. The
column headings show the machine's totals ("31%" over "CPU") and sort by their column on a click; CPU is the default,
busiest first. Busier cells are warmer (`load-1` to `load-4` of the mockup's CSS). The title bar's search filters by
name, program file or exact PID.

"Runs as" is a pill: Windows for a `.exe`, Native for our own `ocarina-*` programs, init and the kernel's threads, Linux
for everything else.

- **End task** (Delete, or the row menu) sends `SIGTERM`; init and kernel threads cannot be ended.
- **Efficiency mode** sets the lowest priority (nice 19) and again the normal one; the row then says "· Efficiency mode"
  in green, as in Windows.
- **Open file location** (row menu) opens File Explorer at the program's file (`/proc/<pid>/exe`).
- <a id="run-new-task"></a>**Run new task** asks for a command and starts it in its own session; a program that does not
  exist is reported in the dialog (the child reports a failed `execvp` over a close-on-exec pipe).

Keys: Up, Down, Home and End move the selection (read aloud with the process's name, personality, PID, CPU and
memory), Delete ends the task, the Menu key or Shift+F10 opens the row menu, Esc clears the search.

## Performance
The device list on the left shows CPU and Memory with a small graph of the last minute each; Up and Down (a radio group)
or a click choose one. On the right:

- **CPU:** the processor's name (CPUID), one graph per logical processor (four to a row, at most 8), and Utilization,
  Processes, Threads and Up time, with the logical processor count, the scheduler (EEVDF on all CPUs) and the idle
  state (`hlt`, tickless) in the table.
- **Memory:** one graph of the memory in use, and In use, Available, Cached and Total.

The graphs are `toolkit_draw_graph` ([compositor.md](compositor.md#toolkit)): the values as a thin line over the same
colour at 22%, drawn with pixman triangles.

## Not done yet
Disk, network and GPU columns and devices (the kernel has no per-process I/O counters yet), Startup apps, Users and
Services pages, grouping a program's processes under one row, the processor's clock speed, and Copy on the Performance
page.
