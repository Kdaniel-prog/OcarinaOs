# Contributing to OcarinaOs

Everyone can help, the way Linux is built: you send a change, the maintainer reviews it, and only the maintainer
merges. Nobody else has write access to this repository.

## Reporting bugs and hardware

Open an issue with one of the forms (**Bug report**, **Hardware report**, **Feature idea**). Include the commit, the
machine or QEMU command line and the serial log. Security problems go to **Security → Report a vulnerability**, never to
a public issue ([SECURITY.md](SECURITY.md)). Questions belong in Discussions.

## Sending a change

1. Fork the repository and make a branch for one topic.
2. Read [docs/architecture.md](docs/architecture.md) before designing anything, and pick a ticket from
   [docs/backlog.md](docs/backlog.md) or an issue. For a large change, open an issue first so we agree on the design.
3. Build and test in WSL2 or Linux as [docs/testing.md](docs/testing.md) describes. `make test` must end with
   `ALL TESTS PASSED`.
4. Sign off every commit (`git commit -s`). The `Signed-off-by:` line certifies the
   [Developer Certificate of Origin](https://developercertificate.org/): you wrote the change or may submit it under
   the project's license (GPL-2.0, [LICENSE](LICENSE)).
5. Open a pull request against `main` and fill in the template. The maintainer reviews it; changes are merged only
   after the maintainer's approval and a green CI run.

## Build packages

On Ubuntu 24.04:
```bash
sudo apt-get install build-essential g++ gcc-x86-64-linux-gnu nasm xorriso mtools sbsigntool python3-virt-firmware \
  libwayland-dev wayland-protocols libpixman-1-dev libxkbcommon-dev libfreetype-dev libpng-dev libjpeg-dev \
  qemu-system-x86 ovmf curl unzip xz-utils python3 python3-pil
```
The Vulkan test needs QEMU 11.1 and virglrenderer 1.3 built from source ([docs/testing.md](docs/testing.md)).

## Code rules

- Everything is in English: code, comments, kernel messages, docs.
- Full names, no abbreviations: `buffer`, not `buf`; `keyboard_initialize`, not `init_kbd`. Hardware and ABI names
  (`GDT`, `IRQ`, `sys_mmap`, `NtCreateFile`) stay as their spec writes them.
- No dead code: every function, variable, macro, file and asset is used. Warnings are bugs.
- Comments are at most one line. Longer explanations go into `docs/`.
- A function takes at most 4 parameters. Use the best known algorithm and data structure; no linear scans that can grow.
- One folder per subsystem and one subfolder per element (`kernel/net/ipv4/dhcp/`). Include headers by their path from
  `kernel/`, never with `../`.
- No busy-waiting in the kernel or the compositor; idle means no work.
- No GUI code in the kernel. The UI follows the mockups in `docs/design/` and uses only CC0 or MIT icon sets.
- Every third-party component gets a row in [CREDITS.md](CREDITS.md).
- Update every doc your change touches.

## Behaviour

Be kind and stay on topic. Read the [code of conduct](CODE_OF_CONDUCT.md): spam, insults and trolling are removed and
the account is blocked.
