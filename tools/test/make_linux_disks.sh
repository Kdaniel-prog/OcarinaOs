#!/usr/bin/env bash
# Builds the step-6 test disks in <directory>: ext4.img (busybox, ABI test, autostart) and fat32.img, and the step-14 wifi.img (iw). See docs/testing.md.
set -eu
cd "$(dirname "$0")/../.."
directory=$1
package_cache="${XDG_CACHE_HOME:-$HOME/.cache}/ocarina-os/packages"
tools_root="$directory/tools"
disk_root="$directory/ext4-root"
mkdir -p "$package_cache" "$tools_root" "$disk_root/bin"

# iw, libnl and iasl (acpica-tools) are unmodified Ubuntu packages; glibc comes from the ISO. Fetched here, never committed.
for package in busybox-static dosfstools mtools iw libnl-3-200 libnl-genl-3-200 acpica-tools; do
    if ! ls "$package_cache/${package}_"*.deb >/dev/null 2>&1; then
        (cd "$package_cache" && apt-get download "$package" >/dev/null)
    fi
    for archive in "$package_cache/${package}_"*.deb; do dpkg-deb -x "$archive" "$tools_root"; done
done

cp "$(find "$tools_root" -name busybox -type f | head -1)" "$disk_root/bin/busybox"
for applet in sh ls cat echo ping ip poweroff; do ln -s busybox "$disk_root/bin/$applet"; done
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
ip route add 192.0.2.0/24 via 10.0.2.2 && ip route del 192.0.2.0/24 && echo OCARINA-BUSYBOX-IP-ROUTE-OK
cat /mnt/sda/link-to-message
cat "/mnt/sdb/Long File Name.txt"
echo OCARINA-FAT-WRITE-OK >/mnt/sdb/written.txt
cat /mnt/sdb/written.txt
busybox sh -c 'echo OCARINA-BUSYBOX-OK; ls /'
poweroff -f
EOF
chmod +x "$disk_root/ocarina-autostart"
/usr/sbin/mkfs.ext4 -q -F -d "$disk_root" "$directory/ext4.img" 64M >/dev/null

printf 'OCARINA-FAT32-READ-OK\n' >"$directory/fat-message.txt"
"$(find "$tools_root" -name mkfs.fat -type f | head -1)" -F 32 -C "$directory/fat32.img" 65536 >/dev/null
MTOOLS_SKIP_CHECK=1 "$(find "$tools_root" -name mcopy | head -1)" -i "$directory/fat32.img" \
    "$directory/fat-message.txt" "::/Long File Name.txt"

# Step 14: busybox brings wlan0 up (SIOCSIFFLAGS, so dev_open in the shim) and iw lists the hwsim interfaces over nl80211.
wifi_root="$directory/wifi-root"
mkdir -p "$wifi_root/bin" "$wifi_root/lib"
cp "$disk_root/bin/busybox" "$wifi_root/bin/busybox"
for applet in sh ip sleep; do ln -s busybox "$wifi_root/bin/$applet"; done
cp "$(find "$tools_root" -name iw -type f | head -1)" "$wifi_root/bin/iw"
find "$tools_root" -name 'libnl-*.so.*' -exec cp -a {} "$wifi_root/lib/" \;
cat >"$wifi_root/ocarina-autostart" <<'EOF'
#!/mnt/sda/bin/sh
export PATH=/mnt/sda/bin LD_LIBRARY_PATH=/mnt/sda/lib
for attempt in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do   # the shim probes hwsim after autostart begins
    ip link show wlan0 >/dev/null 2>&1 && break
    sleep 1
done
ip link set wlan0 up && echo OCARINA-WIFI-LINK-UP-OK
iw dev
EOF
chmod +x "$wifi_root/ocarina-autostart"
/usr/sbin/mkfs.ext4 -q -F -d "$wifi_root" "$directory/wifi.img" 16M >/dev/null

# Step 18: the test SSDT gives q35 a battery, an AC adapter, a lid and a C2 state; the script reads them from /sys.
"$(find "$tools_root" -name iasl -type f | head -1)" -p "$directory/acpi_test_table" tools/test/acpi_test_table.asl >/dev/null
power_root="$directory/power-root"
mkdir -p "$power_root/bin"
cp "$disk_root/bin/busybox" "$power_root/bin/busybox"
for applet in sh cat echo sleep; do ln -s busybox "$power_root/bin/$applet"; done
cat >"$power_root/ocarina-autostart" <<'EOF'
#!/mnt/sda/bin/sh
export PATH=/mnt/sda/bin
supply=/sys/class/power_supply
echo "OCARINA-POWER-SUPPLY BAT0 capacity=$(cat $supply/BAT0/capacity) status=$(cat $supply/BAT0/status) energy_now=$(cat $supply/BAT0/energy_now) AC online=$(cat $supply/AC/online)"
echo "OCARINA-CPUIDLE state1=$(cat /sys/devices/system/cpu/cpu0/cpuidle/state1/name)"
exec sleep 600
EOF
chmod +x "$power_root/ocarina-autostart"
/usr/sbin/mkfs.ext4 -q -F -d "$power_root" "$directory/power.img" 8M >/dev/null
