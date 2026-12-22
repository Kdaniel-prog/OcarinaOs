<div align="center">

<img src="docs/images/logo.png" width="120" alt="OcarinaOs logo">

# OcarinaOs

**A desktop operating system with its own kernel. It runs Linux programs directly and Windows programs through Wine.**

[![License: GPL v2](https://img.shields.io/badge/license-GPL--2.0-blue.svg)](LICENSE)
![x86-64](https://img.shields.io/badge/arch-x86--64-informational)
![BIOS and UEFI](https://img.shields.io/badge/boot-BIOS%20%7C%20UEFI-informational)
![In development](https://img.shields.io/badge/status-in%20development-yellow)

[Editions](#editions) · [How it works](#how-it-works) · [Try it](#try-it) · [Contributing](#contributing) · [Docs](docs/README.md)

<img src="docs/images/setup-welcome.jpg" width="880" alt="The OcarinaOs setup wizard">

<sub>The setup wizard running in QEMU.</sub>

</div>

OcarinaOs is not a Linux distribution: it has its own kernel, which speaks the same interfaces as Linux, so existing
programs run without changes. For real hardware it can also reuse Linux drivers through a compatibility layer. The goal is a desktop that feels familiar to Windows
users, plays Windows and Linux games, and stays as light as Linux.

> **Status:** in development. It runs in the QEMU virtual machine and has not been proven on real PCs yet. Do not install
> it on a computer that holds important data.

| Area | Today, in QEMU | Next |
|---|---|---|
| **Kernel** | more than 200 Linux system calls, many CPU cores, ext4, FAT and exFAT, networking, sleep | test on real PCs |
| **Desktop** | setup wizard with installer, taskbar, Start, File Explorer, Settings, Task Manager | app permissions, notifications, app store |
| **Linux programs** | unmodified glibc and Wayland programs | Chrome, Firefox, Steam |
| **Windows programs** | a small console program through unmodified Wine | installers, office apps, games through Proton |
| **Graphics** | Vulkan and OpenGL through Mesa on a virtual graphics card | AMD, Intel and NVIDIA cards |
| **macOS programs** | not yet | command-line programs through Darling |

Almost 40 automated test steps check this, nearly all by booting the system. Device by device: [hardware support](docs/hardware.md).

## Editions

One kernel, three editions. Nothing is for sale yet.

| | For whom | What it is | Price |
|---|---|---|---|
| 🏠 **[Personal](#-personal)** | you and your family | the full desktop for apps and games | free and open source |
| 🏢 **[Business](#-business)** | companies, schools, offices | the same desktop, plus control for the IT administrator | paid |
| 🧠 **[AI datacenter](#-ai-datacenter)** | operators of AI models and agents | a small server system without a desktop | paid |

Everything in this repository is GPL-2.0. The paid editions are about signed builds, security updates and support.

### 🏠 Personal

- **Today:** install from the setup wizard, one administrator account, large text by default, the desktop and its own apps.
- **Planned:** Firefox, Steam and Windows games, a permission question before an app uses the camera, microphone or files,
  sign-in with a PIN, malware protection.
- **How it works:** Linux and Windows programs share one desktop. No company services run in the background.

<p align="center">
  <img src="docs/design/desktop-mockup.png" width="49%" alt="Design of the desktop">
  <img src="docs/design/start-menu-mockup.png" width="49%" alt="Design of the Start menu">
  <br><sub>The design the desktop is built to.</sub>
</p>

### 🏢 Business

- **Today:** setup asks "personal or work" and saves the answer. The features below are built after Personal is finished.
- **Planned:** user roles, apps installed only by administrators, central policies, joining a company directory (Active
  Directory, LDAP), an audit log, managed updates and backup.
- **How it works:** the same system as Personal, with the company features switched on. It gives a company technical
  controls for rules such as NIS2; software alone cannot make a company compliant.

### 🧠 AI datacenter

- **Today, on a development branch (not in this repository's main branch yet):** a server image without a desktop, and a supervisor that gives each AI workload a fixed budget, blocks every
  network address that is not on its list, keeps an audit log and can stop the workload from outside. The isolation is not
  complete yet, so it runs workloads only in test mode.
- **Planned:** complete isolation and small virtual machines, GPU computing, fast cluster networking, containers,
  Kubernetes and Slurm, and `ocarina-node`, one terminal program for operators.
- **How it works:** an AI gets only what its policy lists. If the kernel lacks a protection the policy needs, the workload
  does not start. No operating system can promise that an AI never escapes; this one aims to make it hard and visible.

<p align="center">
  <img src="docs/design/node-top-mockup.png" width="85%" alt="Design of ocarina-node top: load graphs, GPUs, running AIs, blocked connections and alarms in a terminal">
  <br><sub>Design of <code>ocarina-node top</code> with example data. The program is not written yet.</sub>
</p>

<details>
<summary><b>More operator screens: health check, versions, vulnerabilities</b> (designs with example data)</summary>
<p align="center">
  <img src="docs/design/node-doctor-mockup.png" width="85%" alt="Design of ocarina-node doctor: a list of checks with results">
  <br><sub><code>doctor</code> checks the whole server and names the command that helps.</sub>
</p>
<p align="center">
  <img src="docs/design/node-components-mockup.png" width="85%" alt="Design of ocarina-node components: installed and newest versions">
  <br><sub><code>components</code> lists each component with its installed and newest version.</sub>
</p>
<p align="center">
  <img src="docs/design/node-vulnerabilities-mockup.png" width="85%" alt="Design of ocarina-node vulnerabilities: known vulnerabilities by severity">
  <br><sub><code>vulnerabilities</code> sorts known vulnerabilities by severity and shows the version that fixes them.</sub>
</p>
</details>

## How it works

- **Linux programs** call the kernel's Linux system calls directly.
- **Windows programs** run on Wine, which translates Windows calls into Linux ones. DirectX becomes Vulkan through DXVK and VKD3D.
- **Graphics** runs in Mesa, outside the kernel, as on Linux.
- **macOS programs** are a long-term goal through Darling (dashed in the diagram).

<details>
<summary><b>Diagram of the layers</b></summary>

```mermaid
flowchart TB
    subgraph applications["Applications"]
        direction LR
        elf["Linux ELF"]
        pe["Windows PE"]
        macho["macOS Mach-O"]
    end
    subgraph compatibility["Ocarina Layer"]
        direction LR
        linuxuser["Linux userspace<br/>glibc · musl · SDL"]
        wine["Wine<br/>Win32 and NT APIs on a Unix layer"]
        darling["Darling (long-term goal)<br/>Mach-O loader · Darwin · Mach IPC"]
    end
    subgraph graphics["Graphics userspace"]
        direction LR
        dxvk["DXVK / VKD3D<br/>DirectX to Vulkan"]
        mesa["Mesa<br/>Vulkan · OpenGL"]
        libdrm["libdrm"]
    end
    desktop["Desktop<br/>Wayland compositor · shell · setup"]
    subgraph kernel["OcarinaOs kernel"]
        direction TB
        subgraph interfaces["Kernel interfaces"]
            direction LR
            syscalls["Linux system calls<br/>VFS · IPC · futex · epoll · mmap"]
            devices["Device files<br/>DRM/KMS · evdev · ALSA"]
        end
        core["Kernel core<br/>scheduler · memory · processes · networking · security"]
        drivers["Drivers<br/>GPU · USB · NVMe · AHCI · audio · Ethernet"]
    end
    hardware["Hardware<br/>AMD · Intel · NVIDIA · storage · peripherals"]
    elf --> linuxuser --> syscalls
    pe --> wine --> syscalls
    macho -.-> darling -.-> syscalls
    wine -- "DirectX" --> dxvk -- "Vulkan" --> mesa
    linuxuser -- "Vulkan / OpenGL" --> mesa
    mesa --> libdrm -- "DRM ioctls" --> devices
    desktop --> syscalls
    desktop --> devices
    syscalls --> core
    devices --> drivers
    core --> drivers
    drivers --> hardware
```

</details>

More: [architecture](docs/architecture.md) and [source layout](docs/source-layout.md).

## Try it

You need Ubuntu 24.04, also inside WSL2 on Windows. Install the [packages](CONTRIBUTING.md#build-packages), then in the repository folder:

```bash
make && make iso   # build ocarina.iso
make run-uefi      # start it in a QEMU window
```

`make test` runs every automated test and takes much longer.

<details>
<summary><b>Install it onto a virtual disk</b></summary>

QEMU falls back to slow software emulation when KVM is not available; add yourself to the `kvm` group to make it fast.

```bash
# 1. build the ISO
make && make iso

# 2. create an empty 64 GB disk (sparse: it takes almost no space until the install writes to it)
mkdir -p ~/ocarina-try && truncate -s 64G ~/ocarina-try/disk.img && cp /usr/share/OVMF/OVMF_VARS_4M.fd ~/ocarina-try/vars.fd

# 3. boot the ISO: the setup wizard installs onto the disk
qemu-system-x86_64 -machine q35 -accel kvm -accel tcg -cpu max -smp 2 -m 2G -vga none -device VGA,xres=1920,yres=1080 \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file=$HOME/ocarina-try/vars.fd \
  -drive file=$HOME/ocarina-try/disk.img,if=none,id=disk0,format=raw -device virtio-blk-pci,drive=disk0 \
  -device qemu-xhci -device usb-tablet -nic user,model=e1000 -cdrom ocarina.iso -boot d

# 4. boot the installed system: the same command without the last two options (-cdrom ocarina.iso -boot d)

# 5. delete the disk
rm -rf ~/ocarina-try
```

Use `-device virtio-vga` instead of `-device VGA,xres=1920,yres=1080` to run the desktop as on a real graphics card.
On Windows, open a WSL shell first (`wsl`): PowerShell replaces `$HOME` with the Windows folder.

</details>

## Contributing

Bug reports, hardware reports and pull requests are welcome: see [CONTRIBUTING.md](CONTRIBUTING.md) and the
[code of conduct](CODE_OF_CONDUCT.md). Report security problems privately, as [SECURITY.md](SECURITY.md) describes.

[Roadmap](docs/roadmap.md) · [Open tickets](docs/backlog.md) · [Hardware](docs/hardware.md) · [All docs](docs/README.md) · [Credits](CREDITS.md)
