#!/usr/bin/env bash
# UI-1 acceptance test (docs/desktop/setup-wizard.md#end-to-end-test): QMP walks the setup wizard of ocarina.iso through every page, it installs
# onto an empty disk and restarts; then the installed system boots from that disk alone with the wizard's answers in /etc (UEFI, OVMF).
# Usage: setup_install_test.sh [<OVMF code> <OVMF variables template> <qemu cpu>]; prints one PASS/FAIL line per check.
# OCARINA_SETUP_SCREENSHOTS=<directory> keeps a screendump (PPM) of every page, for comparing it with docs/design.
set -u
cd "$(dirname "$0")/../../.."
source tools/test/boot_helpers.sh
source tools/test/system/disk_helpers.sh
uefi_code=${1:-/usr/share/OVMF/OVMF_CODE_4M.fd}
uefi_variables_template=${2:-/usr/share/OVMF/OVMF_VARS_4M.fd}
cpu=${3:-qemu64,+rdrand,+rdseed,+ssse3,+sse4.1,+sse4.2,+popcnt}
LIVE_TIMEOUT_SECONDS=900        # boot, every page, the whole install under TCG on a loaded host
INSTALLED_TIMEOUT_SECONDS=720   # boot, then the desktop walk opens Start three times
DISK_BYTES=64G                  # sparse; the Disk page offers only disks that hold a 40 GB root
SCREEN_WIDTH=1920
SCREEN_HEIGHT=1080
BOOT_TIMEOUT_SECONDS=$INSTALLED_TIMEOUT_SECONDS   # qmp_when_ready's bound
QMP_TIMEOUT_SECONDS=60

# The answers the walk below gives (the defaults, the account "kovacs anna", Steam unticked, LibreOffice ticked), as "<path>|<content>".
answer_checks=(
    "/etc/locale.conf|LANG=hu_HU.UTF-8"
    "/etc/ocarina/keyboard.conf|"$'layout=hu\nvariant='
    "/etc/timezone|Europe/Budapest"
    "/etc/ocarina/accessibility.conf|"$'text_scale=1.25\nread_aloud=yes\nvoice=f1\nspeech_speed=1.0\nhigh_contrast=no\nreduce_motion=no'
    "/etc/ocarina/edition.conf|edition=personal"
    "/etc/ocarina/privacy.conf|"$'camera=ask\nmicrophone=ask\nlocation=never\nfiles=ask\nerror_reports=no'
    "/etc/ocarina/apps.conf|"$'chrome=yes\nsteam=no\nvlc=yes\nlibreoffice=yes'
)

[ -n "${OCARINA_TEST_SLOT_HELD-}" ] || acquire_test_slot
work=$(mktemp -d) || exit 1
trap 'rm -rf "$work"' EXIT
truncate -s "$DISK_BYTES" "$work/disk.img"
cp "$uefi_variables_template" "$work/variables.fd"
common=(-machine q35 -cpu "$cpu" -smp 2 -m 1G -nic none -vga none -device VGA,xres=$SCREEN_WIDTH,yres=$SCREEN_HEIGHT
        -drive if=pflash,format=raw,readonly=on,file="$uefi_code" -drive if=pflash,format=raw,file="$work/variables.fd"
        -drive file="$work/disk.img",if=none,id=target0,format=raw -device virtio-blk-pci,drive=target0)

# walk_pages <log> <QMP socket>: on each "[setup] page <N>:" line presses that page's keys; Enter (Next) where the table has none.
walk_pages() {
    run_bounded "$1.walk" "$LIVE_TIMEOUT_SECONDS" python3 - "$1" "$2" "${OCARINA_SETUP_SCREENSHOTS-}" <<'PYTHON'
import json, os, re, socket, sys, time
log_path, socket_path, screenshots = sys.argv[1], sys.argv[2], sys.argv[3]
# Tab order on a page: the heading's read-aloud button, the page's controls, Back, Next, the step list. Keys are QEMU key codes, so
# the Hungarian layout the walk keeps would turn "y" into "z": the typed text avoids y, z and 0.
PASSWORD = list("secretpass42")
ACTIONS = {
    9: list("kovacs") + ["spc"] + list("anna") + ["tab", "tab"] + PASSWORD + ["tab"] + PASSWORD + ["ret"],   # the name has the focus
    11: ["tab", "tab", "tab", "spc", "tab", "tab", "spc", "tab", "tab", "ret"],   # untick Steam, tick LibreOffice, then Next
    13: [],                                                                       # the installer runs alone, then Done opens
    14: ["ret"],                                                                  # Enter is "Restart now"
}
EXTRA_SCREENSHOTS = {b"[setup] install step: system": "page-13-copying"}
SETTLE_SECONDS, KEY_GAP_SECONDS, POLL_SECONDS = 3, 0.4, 0.3
RETRY_SECONDS, RETRY_LIMIT = 30, 4   # a loaded host can lose a key sent before the window has the keyboard: Enter again
END = re.compile(rb"reboot: Restarting system|\[EXCEPTION\]|PANIC|Kernel panic|\[setup\] install failed")
PAGE = re.compile(rb"\[setup\] page (\d+): ")

while not os.path.exists(socket_path): time.sleep(POLL_SECONDS)
connection = socket.socket(socket.AF_UNIX)
connection.connect(socket_path)
stream = connection.makefile("rw")
stream.readline()

def command(name, arguments=None):
    stream.write(json.dumps({"execute": name, "arguments": arguments or {}}) + "\n")
    stream.flush()
    while "event" in json.loads(stream.readline()): pass   # wait for the reply: QEMU drops queued commands on disconnect

def screendump(name):
    if screenshots: command("screendump", {"filename": os.path.join(screenshots, name + ".ppm")})

command("qmp_capabilities")
handled, extra_done, keys, retries, pressed_at, page = 0, set(), [], 0, 0.0, 0
while True:
    log = open(log_path, "rb").read()
    if END.search(log): break
    for line, name in EXTRA_SCREENSHOTS.items():
        if line in log and name not in extra_done:
            extra_done.add(name)
            time.sleep(SETTLE_SECONDS)
            screendump(name)
    pages = PAGE.findall(log)
    if len(pages) <= handled:
        if keys == ["ret"] and retries < RETRY_LIMIT and time.monotonic() - pressed_at > RETRY_SECONDS:
            retries, pressed_at = retries + 1, time.monotonic()
            command("send-key", {"keys": [{"type": "qcode", "data": "ret"}]})
            print("page %d: ret again" % page, flush=True)
        time.sleep(POLL_SECONDS)
        continue
    page = int(pages[handled])
    handled, retries = handled + 1, 0
    time.sleep(SETTLE_SECONDS)
    screendump("page-%02d" % page)
    keys = ACTIONS.get(page, ["ret"])
    for key in keys:
        command("send-key", {"keys": [{"type": "qcode", "data": key}]})
        time.sleep(KEY_GAP_SECONDS)
    pressed_at = time.monotonic()
    print("page %d: %s" % (page, " ".join(keys) or "no keys"), flush=True)
PYTHON
}

# walk_desktop <log> <QMP socket> <screenshot folder>: on the installed system opens Start with the Windows key, hovers a tile
# and back, starts Task Manager, File Explorer and Settings by typing into its search, closes each with Alt+F4, searches
# with Win+S, then presses the power button.
walk_desktop() {
    run_bounded "$1.walk" "$INSTALLED_TIMEOUT_SECONDS" python3 - "$1" "$2" "$3" <<'PYTHON'
import json, os, re, socket, sys, time
log_path, socket_path, screenshots = sys.argv[1], sys.argv[2], sys.argv[3]
# (line to wait for or a tuple of lines in any order, screenshot name or None, actions); an action is a key ("alt-f4"
# holds both), "move:x,y" moves the mouse and "shot:name" takes a screenshot. The typed words avoid y and z (Hungarian layout).
STEPS = [
    ((b"[wayland] layer surface desktop mapped", b"[wayland] layer surface taskbar mapped"), "desktop", ["meta_l"]),   # two programs: either maps first
    (b"[shell] start menu opened", "start-menu",
     ["move:160,0", "shot:start-menu-hover", "move:-160,0", "shot:start-menu-back"] + list("task") + ["ret"]),
    (b"[task manager] showing", "task-manager", ["alt-f4", "meta_l"]),
    (b"[shell] start menu opened", None, list("file") + ["ret"]),
    (b"[files] showing", "file-explorer", ["alt-f4", "meta_l"]),
    (b"[shell] start menu opened", None, list("sett") + ["ret"]),
    (b"[settings] showing", "settings", ["alt-f4", "meta_l-s"]),
    (b"[shell] search opened", None, list("sett") + ["shot:search", "esc", "esc"]),
]
SETTLE_SECONDS, KEY_GAP_SECONDS, POLL_SECONDS, HOVER_SECONDS = 4, 0.4, 0.3, 2
TASKBAR_ROWS = 80   # the clock may turn over between two screenshots
END = re.compile(rb"\[EXCEPTION\]|PANIC|Kernel panic")
while not os.path.exists(socket_path): time.sleep(POLL_SECONDS)
connection = socket.socket(socket.AF_UNIX)
connection.connect(socket_path)
stream = connection.makefile("rw")
stream.readline()
def command(name, arguments=None):
    stream.write(json.dumps({"execute": name, "arguments": arguments or {}}) + "\n")
    stream.flush()
    while "event" in json.loads(stream.readline()): pass   # wait for the reply: QEMU drops queued commands on disconnect
command("qmp_capabilities")
position = 0
for wanted, screenshot, keys in STEPS:
    lines = wanted if isinstance(wanted, tuple) else (wanted,)
    while True:
        log = open(log_path, "rb").read()
        found = [log.find(line, position) for line in lines]
        if min(found) >= 0 or END.search(log): break
        time.sleep(POLL_SECONDS)
    named = " and ".join(line.decode() for line in lines)
    if min(found) < 0: sys.exit("desktop walk: stopped before " + named)
    position = max(index + len(line) for index, line in zip(found, lines))
    time.sleep(SETTLE_SECONDS)
    if screenshot: command("screendump", {"filename": os.path.join(screenshots, "desktop-%s.ppm" % screenshot)})
    for key in keys:
        if key.startswith("shot:"):
            command("screendump", {"filename": os.path.join(screenshots, "desktop-%s.ppm" % key[5:])})
            continue
        if key.startswith("move:"):
            x, y = (int(value) for value in key[5:].split(","))
            command("input-send-event", {"events": [{"type": "rel", "data": {"axis": "x", "value": x}}, {"type": "rel", "data": {"axis": "y", "value": y}}]})
            time.sleep(HOVER_SECONDS)
            continue
        command("send-key", {"keys": [{"type": "qcode", "data": part} for part in key.split("-")]})
        time.sleep(KEY_GAP_SECONDS)
    print("desktop: %s -> %s" % (named, " ".join(keys) or "no keys"), flush=True)
def screen_rows(name):
    data = open(os.path.join(screenshots, "desktop-%s.ppm" % name), "rb").read()
    header = data.split(b"\n", 3)
    width, height = (int(value) for value in header[1].split())
    return header[3][:width * 3 * (height - TASKBAR_ROWS)]
same = screen_rows("start-menu") == screen_rows("start-menu-back")
print("desktop walk: hover and back repaint Start %s" % ("exactly" if same else "differently"), flush=True)
time.sleep(SETTLE_SECONDS)
command("system_powerdown")
print("desktop walk: done", flush=True)
PYTHON
}
# disk_checks <stage>: the GPT, both volumes, the answer files and the services the installed system starts.
disk_checks() {
    local stage="$1" check path content
    partition_extract "$work/disk.img" 512 1 "$work/esp.img"
    partition_extract "$work/disk.img" 512 2 "$work/root.img"
    if sgdisk -v "$work/disk.img" 2>&1 | grep -q "No problems found"; then report PASS "$stage: GPT valid (sgdisk -v)"; else report FAIL "$stage: GPT valid (sgdisk -v)"; fi
    if e2fsck -fn "$work/root.img" >"$work/e2fsck.log" 2>&1; then report PASS "$stage: root is a consistent ext4 volume (e2fsck -fn)"; else report FAIL "$stage: root is a consistent ext4 volume (e2fsck -fn)"; tail -5 "$work/e2fsck.log"; fi
    if dumpe2fs -h "$work/root.img" 2>/dev/null | grep -q "Filesystem state: *clean"; then report PASS "$stage: ext4 marked clean"; else report FAIL "$stage: ext4 marked clean"; fi
    for check in "${answer_checks[@]}"; do
        path=${check%%|*} content=${check#*|}
        if root_file_is "$work/root.img" "$path" "$content"; then report PASS "$stage: $path holds the wizard's answer"; else report FAIL "$stage: $path holds the wizard's answer"; fi
    done
    if debugfs -R "cat /etc/passwd" "$work/root.img" 2>/dev/null | grep -q "^anna:x:1000:1000:kovacs anna:/home/anna:"; then report PASS "$stage: the account page's user is in /etc/passwd"; else report FAIL "$stage: the account page's user is in /etc/passwd"; fi
    if debugfs -R "stat /etc/ocarina/services/compositor" "$work/root.img" 2>/dev/null | grep -q "Type: regular"; then report PASS "$stage: the compositor service is installed"; else report FAIL "$stage: the compositor service is installed"; fi
    if debugfs -R "stat /etc/ocarina/services/setup" "$work/root.img" 2>&1 | grep -q "File not found"; then report PASS "$stage: the setup service stays on the live medium (--configured)"; else report FAIL "$stage: the setup service stays on the live medium (--configured)"; fi
}

echo "== Live session: every setup page, install onto /dev/vda, Restart now"
printf '%s\n' "reboot: Restarting system" >"$work/live.expected"
walk_pages "$work/live.log" "$work/live.qmp" >"$work/walk.report" 2>&1 &
boot_until "$work/live.log" "$LIVE_TIMEOUT_SECONDS" "$work/live.expected" -- "${common[@]}" -cdrom ocarina.iso -qmp unix:"$work/live.qmp",server,nowait
wait
cat "$work/walk.report"
grep -qF "[setup] page 14: Done" "$work/live.log" || { echo "  the live session ended with:"; tail -n 25 "$work/live.log" | sed 's/^/    /'; }
for line in "[setup] page 1: Language" "[setup] page 7: Personal or work" "[setup] page 9: Account" "[setup] account anna saved" \
            "[setup] page 11: Apps" "[setup] page 12: Summary" \
            "[setup] page 13: Install" "[setup] installing on /dev/vda" "[installer] GPT written on /dev/vda" "[setup] install step: system" \
            "[setup] install step: account" "[setup] installed" "[setup] page 14: Done" "[setup] restarting" "reboot: Restarting system"; do
    expect_line "$work/live.log" "$line" "live: $line"
done
if grep -qF "[installer] FAILED" "$work/live.log"; then report FAIL "live: the installer reported no failure"; else report PASS "live: the installer reported no failure"; fi
if grep -qE "\[init\] started (desktop|taskbar)" "$work/live.log"; then report FAIL "live: the desktop and taskbar wait until setup is over"; else report PASS "live: the desktop and taskbar wait until setup is over"; fi
expect_no_crash "$work/live.log" "live: no CPU exception"
disk_checks live

echo "== Installed system: boots from the disk alone, then the power button"
partuuid=$(grep -ao 'installed: boot with root=PARTUUID=[0-9a-f-]*' "$work/live.log" | head -1 | sed 's/.*PARTUUID=//')
printf '%s\n' "[init] compositor is ready" "[ACPI] entering S5 (power off)" >"$work/installed.expected"
walk_desktop "$work/installed.log" "$work/installed.qmp" "${OCARINA_SETUP_SCREENSHOTS:-$work}" >"$work/desktop.report" 2>&1 &
boot_until "$work/installed.log" "$INSTALLED_TIMEOUT_SECONDS" "$work/installed.expected" -- "${common[@]}" -qmp unix:"$work/installed.qmp",server,nowait
wait
cat "$work/desktop.report"
if [ -n "$partuuid" ] && grep -qF "(PARTUUID=$partuuid)" "$work/installed.log"; then report PASS "installed: root=PARTUUID= of the install picked the partition"; else report FAIL "installed: root=PARTUUID= of the install picked the partition"; fi
expect_line "$work/installed.log" "[init] compositor is ready" "installed: init starts the compositor from the disk"
if grep -qF "[init] started setup" "$work/installed.log"; then report FAIL "installed: the setup wizard does not start again"; else report PASS "installed: the setup wizard does not start again"; fi
for line in "[wayland] layer surface desktop mapped" "[wayland] layer surface taskbar mapped" "[shell] start menu opened" \
            "[shell] started ocarina-task-manager" "[task manager] showing processes" "[shell] started ocarina-files" "[files] showing /home/anna" \
            "[shell] started ocarina-settings" "[settings] showing display" "[shell] search opened"; do
    expect_line "$work/installed.log" "$line" "desktop: $line"
done
expect_line "$work/desktop.report" "desktop walk: hover and back repaint Start exactly" "desktop: a hover change repaints only what it changed, without traces"
expect_line "$work/installed.log" "[ACPI] entering S5 (power off)" "installed: orderly power-off on the power button"
expect_no_crash "$work/installed.log" "installed: no CPU exception"
disk_checks installed
report_stuck_processes "$work"
echo "setup install: $passes passed, $failures failed"
exit $((failures > 0))
