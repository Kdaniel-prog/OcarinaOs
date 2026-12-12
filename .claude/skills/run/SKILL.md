---
name: run
description: Run OcarinaOs in QEMU with a window (BIOS/BGA or UEFI/VirtIO-GPU).
---
- BIOS + BGA (default): `wsl.exe -e bash -c "cd /mnt/b/codes/OcarinaOs && make run"`
- UEFI + VirtIO-GPU: `wsl.exe -e bash -c "cd /mnt/b/codes/OcarinaOs && make run-uefi"` (needs `ovmf`)

If `ocarina.iso` is missing, run /build first. Run it in the background and stop only that QEMU process afterwards.
