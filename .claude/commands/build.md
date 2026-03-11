Build the OcarinaOs kernel and create an ISO image.

Steps:
1. Run `wsl bash -c "cd /mnt/c/Projects/OcarinaOs && make clean && make && make iso"` via Bash tool
2. Report any compilation or linking errors in detail
3. On success confirm: ISO is at `C:\Projects\OcarinaOs\ocarina.iso`
4. Show any warnings too (they may indicate future bugs)

If tools are missing (x86_64-linux-gnu-gcc, nasm, xorriso), first run:
`wsl bash -c "sudo apt-get update -qq && sudo apt-get install -y gcc-x86-64-linux-gnu nasm xorriso"`
