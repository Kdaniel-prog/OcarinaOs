# OcarinaOs

Hybrid kernel OS – natívan futtat Linux (ELF) és Windows (PE) binárisokat egyetlen kernelből.

## Architektúra

```
User Space
  ├── Linux Programs (ELF)   → libc / glibc
  └── Windows Programs (PE)  → ntdll.dll / kernel32

Subsystem Interface Layer
  ├── Linux Personality  – ELF loader, Linux syscalls, signals, /proc /dev
  └── Windows Personality – PE loader, NT syscalls, Win32 subsystem, Registry

Common Kernel Core
  ├── Unified Scheduler  (CFS + NT Priority Classes)
  ├── Memory Manager     (buddy + VMM + dual heap)
  ├── VFS Layer          (ext4, NTFS, FAT32, procfs, Registry)
  └── IPC Bridge         (POSIX ↔ NT handle translation)

HAL – Hardware Abstraction Layer
  └── x86_64 | UEFI | ACPI | SMP | IDT
```

## Könyvtárstruktúra

```
OcarinaOs/
├── boot/          – UEFI bootloader (Limine konfig + stub)
├── kernel/
│   ├── core/      – belépési pont, init
│   ├── mm/        – memory manager (PMM, VMM)
│   ├── sched/     – scheduler
│   ├── vfs/       – Virtual File System
│   └── ipc/       – IPC bridge
├── hal/           – Hardware Abstraction Layer
├── personality/
│   ├── linux/     – ELF loader, Linux syscall tábla
│   └── windows/   – PE loader, NT syscall tábla
├── drivers/       – kernel driverek
├── userspace/
│   ├── libc/      – minimális C runtime (Linux side)
│   └── ntdll/     – ntdll.dll implementáció (Windows side)
├── tools/         – build segédeszközök
└── iso/           – bootolható image kimenet
```

## Build követelmények

- `nasm` – assembly fordító
- `x86_64-elf-gcc` – cross-compiler
- `xorriso` – ISO készítés
- `qemu-system-x86_64` – tesztelés

## Fejlesztési fázisok

| # | Fázis | Állapot |
|---|-------|---------|
| 1 | UEFI bootloader + PMM | 🔧 következő |
| 2 | VMM + Scheduler + VFS skeleton | ⏳ |
| 3 | Linux Personality (ELF loader + ~50 syscall) | ⏳ |
| 4 | Windows Personality (PE loader + ntdll + NT syscalls) | ⏳ |
| 5 | IPC Bridge + polish | ⏳ |
