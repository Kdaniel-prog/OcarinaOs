# App permissions

Owner's rule (2026-12-13, 2026-12-19): **every program, games included, gets only what it asked for and the user
allowed.** Protected things are denied until the user says yes. Nothing is exempt: not Steam, not Wine, not an anti-cheat
client. This page describes the design. The tickets are PERM-1 to PERM-9 in [backlog.md](../backlog.md) (part of U7 and
PRIV-1), and the screens are in [ui-design.md](../desktop/ui-design.md) and the `settings-privacy*` mockups.

## Model

| Term | Meaning |
|------|---------|
| **App** | One installed program, the unit you grant to. It is identified by an app ID that the kernel keeps in the process credentials. Every process the app starts gets the same ID: children, Wine helpers, `wineserver`, shell scripts. |
| **System** | Processes started by init from `/usr/bin` service files (compositor, shell, Settings, the permission service). They carry app ID 0 and are trusted. Anything the user runs is an app, even a bare ELF opened from Downloads (it gets a one-off identity named after the file). |
| **Permission** | One kind of protected thing (table below). |
| **Declared** | The app's list of the permissions it wants: its manifest. Each permission the app does not declare is blocked without a prompt, and the user gets a notification ("Game X tried to use the microphone, which it did not ask for"); the user can still allow it from there. |
| **Answer** | Per user, app and permission: **Allow**, **Ask** (asked the next time it is used), **Never**. *Allow once* is an Ask answer that lasts until the app exits. New apps start with the defaults from the setup Privacy page. |

An app identity can only be set by the permission service, and only narrowed after that: an app can never take another
app's ID or become system. A program the app starts belongs to the same app. One exception is game launchers, below.

### Permissions

| Group | Permission | Enforced in | Default when declared |
|-------|------------|-------------|-----------------------|
| Devices | Camera | kernel: `/dev/video*` open | Ask |
| | Microphone | kernel: ALSA capture PCM open; sound server per client | Ask |
| | Game controllers | kernel: evdev and `hidraw` nodes of joystick-class devices | Allow |
| | USB and Bluetooth devices (raw) | kernel: `/dev/bus/usb/*`, other `hidraw` nodes, Bluetooth sockets | Ask |
| Screen and input | Screen recording and screenshots | compositor: image-capture protocols | Ask |
| | Keyboard and mouse monitoring (global shortcuts, key grabs) | compositor; `/dev/input` keyboards and mice belong to the compositor only | Ask |
| | Control the computer (input injection, `uinput`, virtual keyboard) | kernel `uinput`; compositor virtual-input protocols | Ask |
| | Clipboard while in the background | compositor (the focused app always reads it) | Ask |
| Files | Documents, Pictures, Music, Videos, Downloads, Desktop | kernel VFS hook on protected folders | Ask |
| | Removable drives and other disks | kernel VFS hook on `/mnt/*` | Ask |
| | Files the user picks in a file dialog | permission service (portal grant) | always allowed, only for the picked items |
| | Other apps' data (browser profiles, wallets, other apps' folders) | kernel VFS hook | Never; only the user can change it, behind a red warning |
| Network | Internet (outgoing connections) | kernel: `connect`, first `sendto` | Allow |
| | Local network (private address ranges, multicast discovery) | kernel | Ask |
| | Accept incoming connections (listening sockets that others can reach) | kernel: `listen`, `bind` on non-loopback | Ask |
| Personal data | Location, contacts, calendar | the service that owns them (later U-phases) | Ask |
| System | Run in the background and at sign-in | init and the shell | Ask |
| | Notifications | shell | Allow |
| | Inspect other apps (debuggers, anti-cheat clients) | kernel: `ptrace`, `process_vm_readv/writev`, `/proc/<pid>/mem` of a different app | Ask |
| | Administrator changes | permission service, with an administrator password prompt | Ask every time |

Always allowed, never prompted: the app's own data folder (`~/.local/share/ocarina/apps/<app>/` and its Wine prefix),
GPU rendering (render node), sound output, its own windows, `/tmp` entries it created, loopback sockets inside the same app.

## Enforcement

The rule from [architecture.md](../architecture.md): **enforce where the resource lives**. A direct device open must hit
the same decision as a desktop request, so a game cannot bypass the compositor by opening `/dev/input/event3` itself.

### Kernel (`kernel/security/permissions/`)

- **App ID:** a `uint32_t app_identifier` in `credentials_t`, copied on fork and kept across exec. User programs see it
  through the Linux security-label ABI: `/proc/<pid>/attr/current` and `getsockopt(SO_PEERSEC)` return
  `ocarina.app=<name>`. That lets the compositor, the sound server and the permission service identify the peer on a
  Unix socket without a private protocol.
- **App domain:** one refcounted object per running app, found by ID in a hash table. It holds the answers as 2 bits per
  permission in one 64-bit word (`Undeclared`, `Allow`, `Ask`, `Never`). The hot check is one atomic load and a shift:
  `O(1)` and lock-free, so opening a game controller costs no lock and no upcall after the first time.
- **Tagged objects:** devfs nodes carry a permission class set by their driver (video, capture PCM, joystick, raw USB,
  uinput). The permission service tags protected folders by inode at sign-in (`Documents` of uid 1000 and so on). File
  grants from a file dialog sit in a per-domain hash set of `(device, inode)` pairs. The VFS check walks the dentry's
  parents up to the first tagged folder or grant, a bounded walk with a hash lookup per step.
- **Hooks:** device-node open, the VFS permission hook (`file_permissions.c`, after the uid check of SEC-9),
  socket `connect`/`bind`/`listen`/first `sendto` (the packet filter's socket hook, so an already connected socket costs
  nothing), `ptrace` attach and `process_vm_*` between different apps, `uinput` open. System processes skip all hooks.
- **Asking:** if the answer is `Ask`, the calling thread sleeps on a wait queue (the call waits, it does not fail) and the
  kernel queues a request on `/dev/permissions`. Requests are coalesced: every thread of the app that wants the same
  permission waits for the same answer. No answer within 60 seconds, or no permission service running, means *Never for
  now* (fail closed). Waiting is interruptible: a signal returns `-EINTR` as usual.
- **Denial:** `-EACCES` for files and devices, `-EPERM` for `ptrace`, `-ECONNREFUSED`/`-EACCES` for sockets, the errno a
  Linux program expects from an AppArmor or Flatpak sandbox. Every denial is reported to the service (rate-limited per app
  and permission in the kernel, so a looping app cannot flood it).
- **Revoking:** the service writes a new answer and the kernel replaces the word. Open handles to camera, microphone,
  raw USB and uinput are kept in a per-domain list; turning a permission off marks them revoked, so reads and ioctls
  return `-ENODEV`, as for an unplugged device. Active capture stops at once.
- **Idle cost:** none. No polling anywhere; the service sleeps in `read()` on `/dev/permissions`.

`/dev/permissions` can only be opened by the permission service (system, `CAP_SYS_ADMIN`). It carries fixed-size records:
requests and reports from the kernel (`request_identifier`, app, uid, pid, permission, object), and answers and commands
from the service (answer a request, set an app's answers, tag a folder, add a file grant, start a process as an app).

### Permission service (`distribution/services/permissions/`)

- Owns the answer store in `/var/lib/ocarina/permissions/<uid>`, which apps cannot write, and pushes each running app's
  answers into the kernel when the app starts.
- Assigns identities: the app service launches every app through it (Start menu, File Explorer, the terminal's
  `ocarina-run`), and it sets the app ID before `exec`.
- Reads app manifests: the `X-Ocarina-Permissions=` key in the app's `.desktop` file for Linux packages; for Windows
  programs the app service writes the manifest from the installer profile (the game profile declares game controllers,
  internet, sound and GPU; an office app declares Documents). At install the user sees the list ("This app asks for: …")
  and can turn any item off.
- Shows prompts through the shell (below), sends the grouped notifications for blocked attempts and keeps **Recent
  activity** (Settings) and the Business audit log (ENT-4). Business policy answers (ENT-6) are locked, and their prompts
  offer no Allow.
- Answers other system components over `/run/ocarina/permissions.socket`: the compositor asks before screen capture or
  background clipboard reads, the sound server before recording, Settings reads and changes answers. Callers are
  identified with `SO_PEERCRED` and `SO_PEERSEC`; only system callers can change answers.

### Compositor and shell

- The compositor serves screen capture, global shortcuts, virtual input and background clipboard reads only after the
  service says yes for that client's app. Wayland already keeps apps from reading each other's windows.
- **The prompt** is a system dialog the shell draws on a layer above everything, fullscreen games included. It shows the
  app's icon and verified publisher, one plain sentence ("**Night Racer** wants to use your **microphone**"), and the
  buttons **Allow**, **Allow once**, **Don't allow**. Large text and read aloud, like the rest of the UI. Against
  click-jacking, the buttons accept input only after 0.7 s, take only real input from the compositor (never injected
  input), and the dialog cannot be covered or moved by apps.
- **In-use indicators:** Fluent camera, microphone, screen-share and location icons in the taskbar while any app uses
  them; clicking one lists the apps and offers *Stop*.
- **Settings → Privacy & permissions:** per-permission pages (every app and its answer) and per-app pages (every
  permission it declared, Allow/Ask/Never chips, Recent activity, *Reset permissions*), as in the mockups.

## Games

- A Windows game runs in its own Wine prefix under its own app ID; `wineserver`, the launcher and every helper share it.
- **Launchers (Steam, Lutris, Heroic):** a launcher app gets the *Launch games* role in its manifest. When one of its
  processes executes a binary inside a library folder that the launcher registered (`steamapps/common/<game>/`), the
  kernel asks the service for the game's own identity, `steam/<game folder>`. The game then has its own answers. It
  can never get more than the launcher itself may have: its effective answer is the stricter of the two. So a game Steam
  starts cannot use the microphone just because Steam's voice chat may.
- Typical game answers: GPU, sound and its own folder are always allowed; game controllers and internet are allowed by
  default; microphone (voice chat), local network (LAN play) and incoming connections (hosting) are asked on first use.
  Keyboard monitoring, screen recording and other apps' data are blocked unless the user turns them on.
- **Anti-cheat clients** get *Inspect other apps* only through the user's explicit Allow, as
  [architecture.md](../architecture.md) says. If one tries anything else it did not declare (screenshots, files, key
  logging), it is blocked and the user is notified, like any other app.
- In fullscreen the prompt appears over the game and the game keeps waiting on its call; a game should declare its
  permissions so that it is asked at install or first start rather than mid-match.

## macOS apps (later)

Darling (MACAPP-1) runs macOS programs as ordinary Linux processes, so they get app identities the same way. Darling's
TCC shim will forward macOS consent calls (camera, microphone, screen recording) to the permission service, so a Mac app
sees the same prompts and the same Settings pages. Nothing changes in the kernel for this.

## Tests

- A smoke-test client without permission tries a screenshot, a key grab, reading `~/Documents` and `~/.mozilla`, opening
  the camera node and connecting to the local network. Each is blocked, the kernel log shows one report per kind, and
  exactly one grouped notification per kind appears.
- The same client with Allow succeeds; a child process and a `wineserver` of the app hit the same decision; a revoke
  during capture makes the open handle return `-ENODEV`.
- An Ask with no answer times out to Never; two threads asking at once produce one request.
- A launcher test starts a "game" binary from its library folder and checks the game gets its own identity and never
  more than the launcher.
