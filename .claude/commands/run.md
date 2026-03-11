Run OcarinaOs in QEMU (assumes ISO already built at C:\Projects\OcarinaOs\ocarina.iso).

Run via Bash tool:
```
& "C:\Program Files\qemu\qemu-system-x86_64.exe" -cdrom "C:\Projects\OcarinaOs\ocarina.iso" -m 256M -serial stdio -no-reboot -no-shutdown -display none
```

Use `-display none` for headless (serial only). Remove it if you want the QEMU window.
After starting, observe serial output for:
- `[OcarinaOs] Kernel booted.`
- `[OcarinaOs] All subsystems initialized.`
- `[EXEC] Entering userspace` and `[PE] Entering Windows userspace`
- Output from the Linux hello and Windows wintest programs

If the ISO doesn't exist, run /build first.
