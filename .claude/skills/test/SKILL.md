---
name: test
description: Run the OcarinaOs smoke tests (clean build, warning ratchet, BIOS boot with e1000/DHCP, UEFI boot with VirtIO-GPU). Required at the end of every task.
---
1. Run: `wsl.exe -e bash -c "cd /mnt/b/codes/OcarinaOs && make test"` (takes about 2 minutes).
2. Report the PASS/FAIL table. Anything except `ALL TESTS PASSED` means the task is not done: fix the code.
3. Details and rules (keep the suite small, warning ratchet): `docs/testing.md`.
