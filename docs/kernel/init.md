# Init (PID 1) and services

The kernel starts exactly one Linux program: `/sbin/init`, or the path given by `init=` on the kernel command line
(like Linux). It starts once the drivers are up, as PID 1 (`process_create_init` reserves the ID). If it cannot be
started, or if it ever exits, the kernel prints `[init] ...: kernel panic` and halts, as Linux does.
The NT and Mach demo modules (`wintest`, `mactest`) are the one exception: `execve` has no PE or Mach-O loader, so
`kmain` still starts them itself.

Source: `distribution/services/init/` (freestanding, no libc, about 10 KiB). Boot module order is in `distribution/boot/limine.conf`: a module
whose command line starts with `/` is installed at that absolute path in the ramfs (`/sbin/init`,
`/etc/ocarina/services/<name>`).

## What init does
1. Blocks `SIGCHLD` and `SIGTERM` and reads both from a `signalfd`; one `ppoll` waits for them and for the readiness pipes
   (below), so it sleeps in the kernel when idle (no polling, no timer when no restart is pending).
2. Creates `/run/ocarina` and makes `/tmp` mode `1777`.
3. Reads every file in `/etc/ocarina/services/` (at most 16) and starts them in name order, but never before the
   services named in their `after=` line are ready: a service is ready when it has started, with `ready=exit` when it has exited, or, with `ready=notify`, when
   it has written a line to the readiness pipe. A name without a service file counts as ready; a dependency cycle never starts.
4. Each service runs in its own session (`setsid`) with an empty signal mask and the environment
   `XDG_RUNTIME_DIR=/tmp HOME=/ PATH=/usr/bin:/bin`. Its PID is written to `/run/ocarina/<name>.pid` and removed when
   it exits. Serial log lines: `[init] started <name> (pid N)`, `[init] <name> exited with status N` or
   `... killed by signal N`, `[init] restarted <name> (pid N)`.
5. Reaps every child, including orphans the kernel reparented to it.
6. Restarts a service by its policy. The first restart waits 250 ms, each further one twice as long, up to 16 s;
   a run of 10 s or more resets the delay. So a killed compositor is back within about 250 ms.
7. On `SIGTERM`: `kill(-1, SIGTERM)`, up to 5 s for the processes to exit, `kill(-1, SIGKILL)`, up to 5 s more,
   `sync()`, then `reboot(LINUX_REBOOT_CMD_POWER_OFF)` (`[init] powering off`, then the kernel's `reboot: Power down`).

## Service files
One file per service in `distribution/boot/services/`, installed as `/etc/ocarina/services/<name>`. Lines are `key=value`;
`#` starts a comment line.

| Key | Meaning |
|-----|---------|
| `command=` | Absolute path and up to 7 arguments, separated by spaces (required) |
| `after=` | Up to 4 service names that must be ready first |
| `ready=exit` | Ready only once it has exited, whatever its status (systemd's `Type=oneshot`): for a job that must finish before its dependants start, like `drm_test`, which holds DRM master while it runs; init logs `[init] <name> is ready` |
| `ready=notify` | Ready only once it says so (like s6's `notification-fd` and systemd's `Type=notify`): it gets a pipe as descriptor 3 and `OCARINA_READY_FD=3`, and writes one line there when it serves; init logs `[init] <name> is ready`. Each run gets a new pipe |
| `restart=` | `never` (default), `on-failure` (exit status not 0, or killed by a signal), `always` |
| `oom_protect=yes` | The OOM killer never picks it (`oom_score_adj` -1000) |
| `description=` | Text the splash shows when the service starts, for example `Starting the desktop` |
| `progress=yes` | The boot splash: started first, reads the progress lines (see below); never restarted |
| `display=yes` | Takes over the screen: starts only after the splash has exited |

Shipped services: `splash` (`progress=yes`), `hello`, `drm_test` (`ready=exit`), `alsa_test`, `uevent_test` (run once), `compositor`
(`/usr/bin/ocarina-compositor`, `after=drm_test`, so it takes DRM master once, on a free card; `restart=always`, `display=yes`, `ready=notify` once its Wayland socket listens, [compositor.md](../desktop/compositor.md)),
`setup` (`/usr/bin/ocarina-setup`, `after=compositor mounts`, `restart=on-failure`, `ready=notify` once setup is over),
`desktop` and `taskbar` (`after=compositor setup`, [setup-wizard.md](../desktop/setup-wizard.md#services));
`installer` (idle unless the boot entry has `ocarina.install=`, [installer.md](../desktop/installer.md)).
A service named in `after=` that is not installed counts as ready.

## Boot splash
Init opens a pipe (`O_CLOEXEC`) and starts the `progress=yes` service first, with the read end as its standard input.
Every other service that starts writes one line, `<percent> <description>`: the percent is the number of started
services over all services, so it stays below 100. Services without `description=` move the bar and keep the text.
Once everything that can start without the screen has started, init writes `100` with the first `display=yes`
service's description and closes the pipe; the splash exits at end of file. `display=yes` services, and the services
that list them in `after=`, wait until the splash has been reaped. If it is still running 2 s after the pipe closed,
init logs `[init] the splash did not exit in time, killed` and kills it. A boot without a splash service, or one whose
splash fails to start, starts the display services at once. What the splash draws: [boot.md](boot.md#boot-splash).

The test-only boot entry (`make iso-test` builds `ocarina-test.iso`; the UBSAN ISO does the same) adds
`tools/test/services/autostart.service`, which runs `/mnt/sda/ocarina-autostart` from the test disk. The release ISO has no
autostart: a disk cannot run code at boot.

## Kernel side
- **Reparenting** (`kernel/compatibility/linux/process/task.c`, Linux `find_new_reaper`/`reparent_leader`): when a process exits, its
  children go to the closest living ancestor that set `PR_SET_CHILD_SUBREAPER`, else to init. Their exit signal
  becomes `SIGCHLD`, and a child that is already a zombie is reported to the new parent at once (or freed, if the
  new parent ignores `SIGCHLD`). An orphan's `getppid()` is 1.
- **PID 1 protection** (Linux `SIGNAL_UNKILLABLE`): a signal whose action is `SIG_DFL` is dropped when sent to init,
  `SIGKILL` and `SIGSTOP` included; a blocked one stays pending and is skipped at delivery. A CPU fault in init still
  kills it (and panics). `kill(-1, sig)` skips init and the caller. `clone(CLONE_PARENT)` from init fails with
  `-EINVAL`.
- `prctl(PR_SET_CHILD_SUBREAPER / PR_GET_CHILD_SUBREAPER)`; the flag is not inherited by `fork` and survives `execve`.
- `reboot(2)`: magic numbers checked like Linux (`-EINVAL`), `-EPERM` without `CAP_SYS_BOOT`; `RESTART` resets through
  ACPI, `POWER_OFF` uses the EFI runtime or ACPI S5, `HALT` stops the CPU. `CAD_ON`/`CAD_OFF` succeed but change
  nothing (Ctrl+Alt+Del is not routed to init).

## Tests
`make test` step 2 greps `[init] started compositor`. Step 6 runs `tools/test/linux_abi/process_security_test.c`
(`OCARINA-ABI-INIT-OK`: `/tmp` is `1777`, `kill(1, SIGKILL)` from root leaves init alive, an orphan sees
`getppid() == 1`, a subreaper adopts and reaps its orphaned grandchild, `reboot` with a bad magic fails with `EINVAL`,
and the compositor killed with `SIGKILL` gets a new PID within 2 s, `[init] restarted compositor`). The step's last
command sends `SIGTERM` to init, which must end with `reboot: Power down`.
