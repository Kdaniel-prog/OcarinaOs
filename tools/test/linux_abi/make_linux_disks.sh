#!/usr/bin/env bash
# Builds in <directory> the step-6 disks ext4.img (busybox, ABI test, autostart) and fat32.img, the step-14 wifi.img (iw, hostapd, wpa_supplicant) and the step-15 panic.img. See docs/testing.md.
set -eu
cd "$(dirname "$0")/../../.."
source tools/test/package_cache.sh
directory=$1
tools_root="$directory/tools"
disk_root="$directory/ext4-root"
mkdir -p "$tools_root" "$disk_root/bin"

# iw, hostapd, wpa_supplicant and their libraries are unmodified Ubuntu packages; glibc comes from the ISO. Fetched here, never committed.
extract_packages "$tools_root" busybox-static dosfstools mtools iw libnl-3-200 libnl-genl-3-200 libnl-route-3-200 \
    hostapd wpasupplicant libssl3t64 libpcsclite1 libdbus-1-3 libsystemd0 libcap2 libgcrypt20 liblz4-1 \
    liblzma5 libzstd1 libgpg-error0

cp "$(find "$tools_root" -name busybox -type f | head -1)" "$disk_root/bin/busybox"
for applet in sh ls cat echo ping ip kill; do ln -s busybox "$disk_root/bin/$applet"; done
gcc -static -O2 -Itools/test -pthread -o "$disk_root/bin/linux_abi_test" tools/test/linux_abi/linux_abi_test.c
gcc -static -O2 -Itools/test -pthread -o "$disk_root/bin/linux_network_test" tools/test/linux_abi/linux_network_test.c \
    tools/test/linux_abi/tcp_timeouts.c
gcc -static -O2 -Itools/test -pthread -o "$disk_root/bin/gaming_abi_test" tools/test/linux_abi/gaming_abi_test.c
gcc -static -O2 -Itools/test -pthread -o "$disk_root/bin/io_uring_test" tools/test/linux_abi/io_uring_test.c
gcc -static -O2 -Itools/test -o "$disk_root/bin/process_security_test" tools/test/linux_abi/process_security_test.c
gcc -static -O2 -Itools/test -pthread -o "$disk_root/bin/process_abi_test" tools/test/linux_abi/process_abi_test.c
gcc -static -O2 -Itools/test -o "$disk_root/bin/terminal_abi_test" tools/test/linux_abi/terminal_abi_test.c
gcc -static -O2 -Itools/test -o "$disk_root/bin/namespace_abi_test" tools/test/linux_abi/namespace_abi_test.c
gcc -O2 -fPIE -pie -o "$disk_root/bin/aslr_probe" tools/test/linux_abi/aslr_probe.c   # dynamic: needs the ISO's glibc and ld.so
printf 'OCARINA-EXT4-SYMLINK-OK\n' >"$disk_root/message.txt"
ln -s message.txt "$disk_root/link-to-message"
cat >"$disk_root/ocarina-autostart" <<'EOF'
#!/mnt/sda/bin/sh
export PATH=/mnt/sda/bin
linux_abi_test
gaming_abi_test
io_uring_test
linux_network_test
echo devices >/sys/power/pm_test && echo mem >/sys/power/state && busybox dd if=/dev/sda of=/dev/null bs=512 count=1 2>/dev/null \
    && ping -c 1 -q 10.0.2.2 >/dev/null && echo OCARINA-DEVICE-POWER-CYCLE-OK
ping -c 1 -q 10.0.2.2 >/dev/null && echo OCARINA-BUSYBOX-PING-OK
ip route add 192.0.2.0/24 via 10.0.2.2 && ip route del 192.0.2.0/24 && echo OCARINA-BUSYBOX-IP-ROUTE-OK
cat /mnt/sda/link-to-message
cat "/mnt/sdb/Long File Name.txt"
echo OCARINA-FAT-WRITE-OK >/mnt/sdb/written.txt
cat /mnt/sdb/written.txt
busybox dmesg | busybox grep -qE '^\[ *[0-9]+\.[0-9]{6}\] \[OcarinaOs\] All subsystems ready' && echo OCARINA-DMESG-OK
busybox head -n 1 /dev/kmsg | busybox grep -qE '^[0-9]+,0,[0-9]+,-;' && echo OCARINA-KMSG-READ-OK
echo '<5>kmsg write test' >/dev/kmsg
busybox dmesg -r | busybox grep -q '^<13>\[.*\] kmsg write test$' && echo OCARINA-KMSG-WRITE-OK
busybox sh -c 'echo OCARINA-BUSYBOX-OK; ls /'
/mnt/sda/bin/process_security_test
/mnt/sda/bin/process_abi_test
/mnt/sda/bin/terminal_abi_test
/mnt/sda/bin/namespace_abi_test
kill -TERM 1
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

# Step 14: busybox brings wlan0 up, iw lists the hwsim interfaces, then hostapd on wlan0 and wpa_supplicant on wlan1
# associate with WPA2-PSK (CCMP) and WPA3-SAE (GCMP); the kernel's DHCP client leases from udhcpd and pings across.
wifi_root="$directory/wifi-root"
mkdir -p "$wifi_root/bin" "$wifi_root/lib" "$wifi_root/etc"
cp "$disk_root/bin/busybox" "$wifi_root/bin/busybox"
for applet in sh ip sleep kill grep ping udhcpd; do ln -s busybox "$wifi_root/bin/$applet"; done
for program in iw hostapd wpa_supplicant; do cp "$(find "$tools_root" -name "$program" -type f | head -1)" "$wifi_root/bin/"; done
find "$tools_root" -path '*x86_64-linux-gnu*' -name '*.so.*' ! -type d -exec cp -a {} "$wifi_root/lib/" \;
for security in wpa2 wpa3; do
    cat >"$wifi_root/etc/hostapd-$security.conf" <<HOSTAPD
interface=wlan0
driver=nl80211
ssid=ocarina-$security
hw_mode=g
channel=1
wpa=2
wpa_passphrase=ocarina-wifi-test
sae_password=ocarina-wifi-test
HOSTAPD
    cat >"$wifi_root/etc/wpa_supplicant-$security.conf" <<SUPPLICANT
network={
    ssid="ocarina-$security"
    psk="ocarina-wifi-test"
    sae_password="ocarina-wifi-test"
SUPPLICANT
done
printf 'wpa_key_mgmt=WPA-PSK\nrsn_pairwise=CCMP\n' >>"$wifi_root/etc/hostapd-wpa2.conf"
printf 'wpa_key_mgmt=SAE\nrsn_pairwise=GCMP\nieee80211w=2\n' >>"$wifi_root/etc/hostapd-wpa3.conf"
printf '    key_mgmt=WPA-PSK\n    pairwise=CCMP\n}\n' >>"$wifi_root/etc/wpa_supplicant-wpa2.conf"
printf '    key_mgmt=SAE\n    pairwise=GCMP\n    group=GCMP\n    ieee80211w=2\n}\n' >>"$wifi_root/etc/wpa_supplicant-wpa3.conf"
printf 'interface wlan0\nstart 192.168.77.100\nend 192.168.77.110\nlease_file /tmp/udhcpd.leases\noption subnet 255.255.255.0\n' \
    >"$wifi_root/etc/udhcpd.conf"
cat >"$wifi_root/ocarina-autostart" <<'EOF'
#!/mnt/sda/bin/sh
export PATH=/mnt/sda/bin LD_LIBRARY_PATH=/mnt/sda/lib
for attempt in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do   # the shim probes hwsim after autostart begins
    ip link show wlan0 >/dev/null 2>&1 && break
    sleep 1
done
ip link set wlan0 up && echo OCARINA-WIFI-LINK-UP-OK
iw dev
iw reg set DE && sleep 1 && iw reg get   # a country other than 00 needs regulatory.db
associate() {   # $1 = wpa2 or wpa3: AP on wlan0, station on wlan1, DHCP lease, ping
    hostapd /mnt/sda/etc/hostapd-$1.conf &
    access_point=$!
    sleep 3
    ip addr add 192.168.77.1/24 dev wlan0 2>/dev/null   # kept from the first round, as on Linux
    [ -n "$dhcp_server" ] || { : >/tmp/udhcpd.leases; udhcpd -f /mnt/sda/etc/udhcpd.conf & dhcp_server=$!; }
    wpa_supplicant -i wlan1 -c /mnt/sda/etc/wpa_supplicant-$1.conf &
    station=$!
    for attempt in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30; do
        iw dev wlan1 link | grep -q "Connected to" && ip -4 addr show wlan1 | grep -q 192.168.77. && break   # the wpa3 round keeps the lease
        sleep 1
    done
    # -I wlan1 sends the request and ARP over the air (the reply is local); one echo, since busybox needs alarm() for more (COMPAT-3).
    ping -c 1 -I wlan1 192.168.77.1 && echo "OCARINA-WIFI-$1-PING-OK"
    kill $station $access_point
    sleep 2
}
associate wpa2
associate wpa3
EOF
chmod +x "$wifi_root/ocarina-autostart"
/usr/sbin/mkfs.ext4 -q -F -d "$wifi_root" "$directory/wifi.img" 64M >/dev/null

# Step 20: the test SSDT (tools/test/acpi/make_acpi_tables.sh) gives q35 a battery, an AC adapter, a lid and a C2 state; the script reads them from /sys.
power_root="$directory/power-root"
mkdir -p "$power_root/bin"
cp "$disk_root/bin/busybox" "$power_root/bin/busybox"
for applet in sh cat echo sleep dd ping ls; do ln -s busybox "$power_root/bin/$applet"; done
truncate -s 16M "$directory/power-nvme.img"
cat >"$power_root/ocarina-autostart" <<'EOF'
#!/mnt/sda/bin/sh
export PATH=/mnt/sda/bin
supply=/sys/class/power_supply
sleep 5
for interface in eth0 eth1; do ping -c 1 -W 3 -I $interface 10.0.2.2 >/dev/null 2>&1 || echo "OCARINA-DEVICE-POWER-FAIL: $interface down before"; done
echo devices >/sys/power/pm_test && echo mem >/sys/power/state && dd if=/dev/sda of=/dev/null bs=512 skip=8000 count=1 2>/dev/null && echo OCARINA-DEVICE-POWER-AHCI-OK
dd if=/dev/nvme0n1 of=/dev/null bs=512 skip=100 count=1 2>/dev/null && echo OCARINA-DEVICE-POWER-NVME-OK
sleep 2
ping -c 1 -W 3 -I eth0 10.0.2.2 >/dev/null 2>&1 && echo OCARINA-DEVICE-POWER-E1000E-OK
ping -c 1 -W 3 -I eth1 10.0.2.2 >/dev/null 2>&1 && echo OCARINA-DEVICE-POWER-RTL8139-OK
echo "OCARINA-POWER-SUPPLY BAT0 capacity=$(cat $supply/BAT0/capacity) status=$(cat $supply/BAT0/status) energy_now=$(cat $supply/BAT0/energy_now) AC online=$(cat $supply/AC/online)"
backlight=/sys/class/backlight/acpi_video0
before=$(cat $backlight/actual_brightness)
echo 3 >$backlight/brightness && echo "OCARINA-BACKLIGHT max=$(cat $backlight/max_brightness) type=$(cat $backlight/type) before=$before after=$(cat $backlight/actual_brightness)"
echo OCARINA-ACPI-DRIVERS battery=$(ls /sys/bus/acpi/drivers/battery) ac=$(ls /sys/bus/acpi/drivers/ac)
echo OCARINA-POWER-SUPPLY-UEVENT $(cat $supply/BAT0/uevent)
echo "OCARINA-CPUIDLE state1=$(cat /sys/devices/system/cpu/cpu0/cpuidle/state1/name)"
exec sleep 600
EOF
chmod +x "$power_root/ocarina-autostart"
/usr/sbin/mkfs.ext4 -q -F -d "$power_root" "$directory/power.img" 8M >/dev/null
