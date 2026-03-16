Build OcarinaOs and run it in QEMU for a quick smoke test.

1. Build: `wsl.exe -e bash -c "cd /mnt/b/codes/OcarinaOs && make clean && make && make iso 2>&1"`
   - If build fails, stop and report errors.

2. Run QEMU and capture output:
   ```
   cd "b:\codes\OcarinaOs" && "C:\Program Files\qemu\qemu-system-x86_64.exe" -cdrom ocarina.iso -m 256M -serial stdio -no-reboot -no-shutdown -display none 2>&1 | head -60
   ```

3. Expected serial output lines (confirm each):
   - `[OcarinaOs] Kernel booted.`
   - `[PMM] Physical memory manager initialized.`
   - `[OcarinaOs] All subsystems initialized.`
   - `[EXEC] Linux process queued.`
   - `[PE] Windows process queued.`
   - `Hello from Linux userspace!`
   - `Hello from Windows userspace!`
   - `[NT] NtTerminateProcess: process exiting.`

4. Report PASS or FAIL per check.
