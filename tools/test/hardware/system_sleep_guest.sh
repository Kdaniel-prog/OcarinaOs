# Guest half of tools/test/hardware/system_sleep.sh (busybox sh): sleep cycles and the device checks after each.
b=/boot/busybox
cycle=0
fail() { echo "OCARINA-SLEEP-FAIL: $* (cycle $cycle)"; exit 1; }

marker() { printf 'SLEEP%04d' "$cycle"; }

check_disks() {
    for disk in /dev/vda /dev/sda /dev/sdb /dev/nvme0n1; do
        marker | $b dd of="$disk" bs=512 seek=8 conv=fsync 2>/dev/null || fail "write $disk"
        [ "$($b dd if="$disk" bs=512 skip=8 count=1 2>/dev/null | $b head -c 9)" = "$(marker)" ] || fail "read back $disk"
    done
}

check_network() {
    for gateway in 10.0.2.2 10.0.3.2; do
        answered=0
        for attempt in 1 2 3 4 5 6 7 8; do
            if $b ping -c 1 -W 2 "$gateway" >/dev/null 2>&1; then answered=1; break; fi
            $b sleep 1
        done
        [ "$answered" = 1 ] || fail "ping $gateway"
    done
}

check_processors() {
    [ "$($b cat /sys/devices/system/cpu/online)" = 0-3 ] || fail "online CPUs $($b cat /sys/devices/system/cpu/online)"
    for processor in 0 1 2 3; do $b taskset -c "$processor" $b true || fail "no thread runs on CPU $processor"; done
}

check_audio() {
    /boot/alsa_test 2>&1 | $b grep -q 'all checks passed' || fail "ALSA playback on HDA and virtio-snd"
}

check_all() {
    check_disks
    check_network
    check_processors
    check_audio
}

# sleep <state> <name>: one cycle; an RTC alarm is armed first when the name says so.
sleep_once() {
    cycle=$((cycle + 1))
    case "$2" in *RTC*) echo 0 > /sys/class/rtc/rtc0/wakealarm; echo +4 > /sys/class/rtc/rtc0/wakealarm ;; esac
    echo "OCARINA-SLEEP-ENTER-$2"
    echo "$1" > /sys/power/state || fail "write $1 to /sys/power/state"
    check_all
    echo "OCARINA-SLEEP-$2-OK"
}

echo OCARINA-SLEEP-START
$b sleep 8   # the boot services (alsa_test, splash) finish first
[ "$($b cat /sys/power/state)" = "freeze mem" ] || fail "/sys/power/state lists $($b cat /sys/power/state)"
[ "$($b cat /sys/power/mem_sleep)" = "s2idle [deep]" ] || fail "/sys/power/mem_sleep lists $($b cat /sys/power/mem_sleep)"
check_all
echo OCARINA-SLEEP-BASELINE-OK
sleep_once mem S3-RTC
$b mkdir -p /tmp
($b taskset -c 3 $b sleep 3 && echo done > /tmp/sleep-timer) &
sleep_once mem S3-RTC-AGAIN
for attempt in 1 2 3 4 5 6 7 8 9 10; do [ -e /tmp/sleep-timer ] && break; $b sleep 1; done
[ -e /tmp/sleep-timer ] || fail "a 3 s sleep armed on CPU 3 before S3 never ended"
echo OCARINA-SLEEP-TIMER-OK
sleep_once mem S3-QMP
for attempt in 1 2 3 4 5 6 7 8 9 10; do [ -e /dev/sdc ] && break; $b sleep 1; done
[ "$($b head -c 6 /dev/sdc 2>/dev/null)" = HOTADD ] || fail "USB disk attached during S3 not found as /dev/sdc"
echo OCARINA-SLEEP-USB-HOTPLUG-OK
sleep_once freeze S2IDLE-RTC
sleep_once freeze S2IDLE-KEY
sleep_once freeze S2IDLE-BUTTON
echo OCARINA-SLEEP-SCREEN
$b sleep 4   # the host takes a screenshot
echo OCARINA-SYSTEM-SLEEP-OK
$b sync
$b poweroff -f
