Build OcarinaOs and run it in QEMU for a quick smoke test.

1. Build: `wsl bash -c "cd /mnt/c/Projects/OcarinaOs && make clean && make && make iso"`
   - If build fails, stop and report errors.

2. Run QEMU headless (serial output only, auto-exit after 10s):
   ```
   Start-Process -NoNewWindow -Wait "C:\Program Files\qemu\qemu-system-x86_64.exe" -ArgumentList @("-cdrom","C:\Projects\OcarinaOs\ocarina.iso","-m","256M","-serial","stdio","-no-reboot","-no-shutdown","-display","none")
   ```
   Or via Bash: capture output and verify expected strings are present.

3. Expected serial output lines (confirm each):
   - `[OcarinaOs] Kernel booted.`
   - `[PMM] Physical memory manager initialized.`
   - `[OcarinaOs] All subsystems initialized.`
   - `[EXEC] Linux process queued.`
   - `[PE] Windows process queued.`
   - `Hello from OcarinaOs!` (or similar from Linux hello binary)
   - Output from Windows wintest.exe

4. Report PASS or FAIL per check.
