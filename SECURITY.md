# Security

OcarinaOs is in development. Do not use it yet on a machine that holds data you care about.

## Reporting a problem

Use **Report a vulnerability** on this repository's Security tab (GitHub private reporting).
Please do not open a public issue for a security bug.

## How the kernel protects itself

| Area | In short | Details |
|------|----------|---------|
| 🧱 **User memory** | the kernel touches user memory only through checked copy helpers; a bad pointer gives `EFAULT`, never a crash | [User memory](docs/kernel/kernel-hardening.md#user-memory-sec-2) |
| 🛡️ **CPU protection** | SMEP, SMAP and UMIP on every CPU; kernel data and MMIO are never executable | [CPU protection bits](docs/kernel/kernel-hardening.md#cpu-protection-bits) |
| 📚 **Kernel stacks** | guard pages and a stack canary in every function that needs one | [Kernel stacks](docs/kernel/kernel-hardening.md#kernel-stacks-sec-7) |
| 🗺️ **Page tables** | no lower-half identity map; firmware memory mapped only on request | [Kernel page tables](docs/kernel/kernel-hardening.md#kernel-page-tables-sec-3) |
| 🎲 **Randomness** | a ChaCha20 / BLAKE2s generator like Linux's; address-space layout randomization on every `execve` | [Random numbers](docs/kernel/kernel-hardening.md#random-numbers-sec-5) · [ASLR](docs/kernel/kernel-hardening.md#address-space-layout-randomization-sec-6) |
| 👤 **Users** | Linux-style credentials and capabilities, file permissions checked by the VFS | [Credentials](docs/kernel/kernel-hardening.md#credentials-sec-8) · [File permissions](docs/kernel/kernel-hardening.md#file-permissions-sec-9) |
| 🧪 **Testing** | every protection has a QEMU test; fuzzers for the file systems; UBSAN builds | [Tests](docs/kernel/kernel-hardening.md#tests) · [Testing](docs/testing.md) |

## Not there yet

- Secure Boot and TPM measured boot
- Permission prompts for camera, microphone, files and screen (planned for the desktop)
- An outside audit
