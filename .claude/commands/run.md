Run OcarinaOs in QEMU (assumes ISO already built at b:\codes\OcarinaOs\ocarina.iso).

Run via Bash tool:
```
cd "b:\codes\OcarinaOs" && "C:\Program Files\qemu\qemu-system-x86_64.exe" -cdrom ocarina.iso -m 256M -serial stdio -no-reboot -no-shutdown 2>&1 | head -60
```

Use `-display none` for headless (serial only). Remove it if you want the QEMU window.
After starting, observe serial output for:
- `[OcarinaOs] Kernel booted.`
- `[OcarinaOs] All subsystems initialized.`
- `[EXEC] Entering userspace` and `[PE] Entering Windows userspace`
- Output from the Linux hello and Windows wintest programs

If the ISO doesn't exist, run /build first.
