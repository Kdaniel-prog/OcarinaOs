Build the OcarinaOs kernel and create an ISO image.

Steps:
1. Run via Bash tool: `wsl.exe -e bash -c "cd /mnt/b/codes/OcarinaOs && make clean && make && make iso 2>&1"`
2. Report any compilation or linking errors in detail
3. On success confirm: ISO is at `b:\codes\OcarinaOs\ocarina.iso`
4. Show any warnings too (they may indicate future bugs)

If tools are missing (x86_64-linux-gnu-gcc, nasm, xorriso), first run:
`wsl.exe -e bash -c "sudo apt-get update -qq && sudo apt-get install -y gcc-x86-64-linux-gnu nasm xorriso"`
