#!/usr/bin/env bash
# Builds in <directory> the step-6 disks ext4.img (busybox, ABI test, autostart) and fat32.img, and the step-15 panic.img. See docs/testing.md.
set -eu
cd "$(dirname "$0")/../.."
directory=$1
package_cache="${XDG_CACHE_HOME:-$HOME/.cache}/ocarina-os/packages"
tools_root="$directory/tools"
disk_root="$directory/ext4-root"
mkdir -p "$package_cache" "$tools_root" "$disk_root/bin"

for package in busybox-static dosfstools mtools; do
    if ! ls "$package_cache/${package}_"*.deb >/dev/null 2>&1; then
        (cd "$package_cache" && apt-get download "$package" >/dev/null)
    fi
    for archive in "$package_cache/${package}_"*.deb; do dpkg-deb -x "$archive" "$tools_root"; done
done

cp "$(find "$tools_root" -name busybox -type f | head -1)" "$disk_root/bin/busybox"
for applet in sh ls cat echo ping; do ln -s busybox "$disk_root/bin/$applet"; done
gcc -static -O2 -pthread -o "$disk_root/bin/linux_abi_test" tools/test/linux_abi_test.c
gcc -static -O2 -pthread -o "$disk_root/bin/linux_network_test" tools/test/linux_network_test.c
gcc -O2 -fPIE -pie -o "$disk_root/bin/aslr_probe" tools/test/aslr_probe.c   # dynamic: needs the ISO's glibc and ld.so
printf 'OCARINA-EXT4-SYMLINK-OK\n' >"$disk_root/message.txt"
ln -s message.txt "$disk_root/link-to-message"
cat >"$disk_root/ocarina-autostart" <<'EOF'
#!/mnt/sda/bin/sh
export PATH=/mnt/sda/bin
linux_abi_test
linux_network_test
ping -c 1 -q 10.0.2.2 >/dev/null && echo OCARINA-BUSYBOX-PING-OK
cat /mnt/sda/link-to-message
cat "/mnt/sdb/Long File Name.txt"
echo OCARINA-FAT-WRITE-OK >/mnt/sdb/written.txt
cat /mnt/sdb/written.txt
busybox dmesg | busybox grep -qE '^\[ *[0-9]+\.[0-9]{6}\] \[OcarinaOs\] All subsystems ready' && echo OCARINA-DMESG-OK
busybox head -n 1 /dev/kmsg | busybox grep -qE '^[0-9]+,0,[0-9]+,-;' && echo OCARINA-KMSG-READ-OK
echo '<5>kmsg write test' >/dev/kmsg
busybox dmesg -r | busybox grep -q '^<13>\[.*\] kmsg write test$' && echo OCARINA-KMSG-WRITE-OK
busybox sh -c 'echo OCARINA-BUSYBOX-OK; ls /'
EOF
chmod +x "$disk_root/ocarina-autostart"
/usr/sbin/mkfs.ext4 -q -F -d "$disk_root" "$directory/ext4.img" 64M >/dev/null

panic_root="$directory/panic-root"
mkdir -p "$panic_root/bin"
cp "$disk_root/bin/busybox" "$panic_root/bin/busybox"
ln -s busybox "$panic_root/bin/sh"
printf '#!/mnt/sda/bin/sh\necho c >/proc/sysrq-trigger\n' >"$panic_root/ocarina-autostart"
chmod +x "$panic_root/ocarina-autostart"
/usr/sbin/mkfs.ext4 -q -F -d "$panic_root" "$directory/panic.img" 16M >/dev/null

printf 'OCARINA-FAT32-READ-OK\n' >"$directory/fat-message.txt"
"$(find "$tools_root" -name mkfs.fat -type f | head -1)" -F 32 -C "$directory/fat32.img" 65536 >/dev/null
MTOOLS_SKIP_CHECK=1 "$(find "$tools_root" -name mcopy | head -1)" -i "$directory/fat32.img" \
    "$directory/fat-message.txt" "::/Long File Name.txt"
