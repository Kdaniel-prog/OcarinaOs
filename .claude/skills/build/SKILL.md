---
name: build
description: Build the OcarinaOs kernel + userspace and create ocarina.iso (via WSL).
---
1. Run: `wsl.exe -e bash -c "cd /mnt/b/codes/OcarinaOs && make 2>&1 | grep -E 'error|warning' ; make iso 2>&1 | tail -3"`
   - Use `make clean` first only if headers changed and the build looks stale.
2. Report errors with file:line. Treat `-Wunused-*` warnings as bugs: delete the unused code (CLAUDE.md rule 1).
3. On success, report that the ISO is at `b:\codes\OcarinaOs\ocarina.iso`.

Missing tools: `sudo apt-get install -y gcc-x86-64-linux-gnu nasm xorriso qemu-system-x86`
