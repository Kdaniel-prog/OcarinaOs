#!/usr/bin/env bash
# Shared helpers for the smoke tests: PASS/FAIL reporting and QEMU boots that stop as soon as every expected line appears.

failures=0
passes=0
skips=0
hardware_required=0
POLL_INTERVAL_SECONDS=0.3
TERMINATE_GRACE_SECONDS=10   # a process that ignores SIGTERM this long is killed with SIGKILL and its step fails
SLOT_COUNT=${OCARINA_TEST_SLOTS:-2}
EXCLUSIVE_LOCK=$HOME/.ocarina-test-exclusive.lock
CRASH_PATTERN='\[EXCEPTION\]|PANIC|Kernel panic|network lock not held'   # a CPU exception, a panic, or the network stack entered without its lock

# HARDWARE: the check needs a physical device QEMU cannot provide (a real GPU); it is neither passed nor failed.
report() {                # report <PASS|FAIL|SKIP|HARDWARE> <name>
    case "$1" in
        PASS) passes=$((passes + 1)) ;;
        SKIP) skips=$((skips + 1)) ;;
        HARDWARE) hardware_required=$((hardware_required + 1)); printf '  PHYSICAL HARDWARE REQUIRED %s\n' "$2"; return ;;
        *) failures=$((failures + 1)) ;;
    esac
    printf '  %-4s %s\n' "$1" "$2"
}

write_expected_lines() {  # write_expected_lines <file> <checks...>: the "expected line|test name" pairs' lines, for boot_until
    local file="$1"; shift
    : >"$file"
    for check in "$@"; do printf '%s\n' "${check%%|*}" >>"$file"; done
}

report_checks() {         # report_checks <log> <checks...>
    local log="$1"; shift
    for check in "$@"; do expect_line "$log" "${check%%|*}" "${check#*|}"; done
}

# A guest timing check that could not be measured on a busy host prints <name>-SKIP: <measured values> instead of <name>-OK (docs/testing.md, "Timing checks").
expect_line() {           # expect_line <log> <fixed string> <test name>
    local skipped
    if grep -qF -- "$2" "$1" 2>/dev/null; then report PASS "$3"
    elif [ "${2%-OK}" != "$2" ] && skipped=$(grep -aF -m1 -- "${2%-OK}-SKIP" "$1" 2>/dev/null); then report SKIP "$3 (${skipped#*-SKIP})"
    else report FAIL "$3"; fi
}

# A check whose program prints <prefix>OK, <prefix>FAIL or <prefix>SKIP (no hardware for it): <fixed prefix>|<test name>.
report_skippable_checks() {  # report_skippable_checks <log> <checks...>
    local log="$1" check prefix
    shift
    for check in "$@"; do
        prefix="${check%%|*}"
        if grep -qF -- "${prefix}OK" "$log" 2>/dev/null; then report PASS "${check#*|}"
        elif grep -qF -- "${prefix}SKIP" "$log" 2>/dev/null; then report SKIP "${check#*|} ($(grep -aF -- "${prefix}SKIP" "$log" | head -1 | sed 's/.*SKIP: //; s/\r$//'))"
        else report FAIL "${check#*|}"; fi
    done
}

expect_line_count() {     # expect_line_count <log> <fixed string> <minimum count> <test name>
    if [ "$(grep -cF -- "$2" "$1" 2>/dev/null)" -ge "$3" ]; then report PASS "$4"; else report FAIL "$4"; fi
}

expect_no_crash() {       # expect_no_crash <log> <test name>
    if grep -qE "$CRASH_PATTERN" "$1" 2>/dev/null; then report FAIL "$2"; else report PASS "$2"; fi
}

# Takes one of SLOT_COUNT run slots (docs/testing.md "Parallel runs"); the descriptor stays open, so the slot is held until this shell and its children exit.
acquire_test_slot() {
    local slot descriptor
    for ((slot = 0; slot < SLOT_COUNT; slot++)); do
        exec {descriptor}>"$HOME/.ocarina-test-slot-$slot.lock"
        if flock -n "$descriptor"; then echo "Test slot $((slot + 1)) of $SLOT_COUNT"; return 0; fi
        exec {descriptor}>&-
    done
    slot=$((BASHPID % SLOT_COUNT))   # all busy: block on one slot, no polling
    exec {descriptor}>"$HOME/.ocarina-test-slot-$slot.lock"
    flock "$descriptor"
    echo "Test slot $((slot + 1)) of $SLOT_COUNT"
}

# stop_process <pid> <log>: SIGTERM, then SIGKILL after the grace time; a forced kill leaves <log>.stuck for report_stuck_processes.
stop_process() {
    local process="$1" log="$2" grace_deadline=$((SECONDS + TERMINATE_GRACE_SECONDS))
    kill "$process" 2>/dev/null
    while kill -0 "$process" 2>/dev/null; do
        if [ "$SECONDS" -ge "$grace_deadline" ]; then
            kill -KILL "$process" 2>/dev/null
            echo "ignored SIGTERM for $TERMINATE_GRACE_SECONDS s, killed with SIGKILL" >"$log.stuck"
            break
        fi
        sleep "$POLL_INTERVAL_SECONDS"
    done
    wait "$process" 2>/dev/null
}

# run_bounded <log> <timeout seconds> <command...>: runs the command, SIGTERM at the timeout, SIGKILL after the grace time (exit 137 leaves <log>.stuck).
run_bounded() {
    local log="$1" timeout_seconds="$2"
    shift 2
    timeout --kill-after="$TERMINATE_GRACE_SECONDS" "$timeout_seconds" "$@"
    local status=$?
    [ "$status" -ne 137 ] || echo "ignored SIGTERM for $TERMINATE_GRACE_SECONDS s, killed with SIGKILL" >"$log.stuck"
    return "$status"
}

# report_stuck_processes <directory>: one FAIL per helper that needed SIGKILL.
report_stuck_processes() {
    local marker
    for marker in "$1"/*.stuck; do
        [ -e "$marker" ] && report FAIL "$(basename "${marker%.stuck}"): $(cat "$marker")"
    done
}

# boot_until <log> <timeout seconds> <expected lines file> -- <qemu arguments...>
# Runs QEMU with serial output to <log>; stops when every line of the expected file is in the log, on a CPU exception, or at the timeout.
# With EXCLUSIVE=1 it first waits for the host-wide exclusive lock (GPU and scheduler timing boots).
# With EXPECT_PANIC=1 a panic does not end the boot and the guest reboots in the same QEMU (crash capture, step 18).
boot_until() {
    local log="$1" timeout_seconds="$2" expected_file="$3"
    shift 4
    if [ -n "${EXCLUSIVE-}" ]; then
        local lock_descriptor
        exec {lock_descriptor}>"$EXCLUSIVE_LOCK"
        flock "$lock_descriptor"
    fi
    : >"$log"
    [[ " $* " == *" -display "* ]] || set -- "$@" -display none   # headless unless the caller picked a display (virgl needs sdl,gl=on)
    local stop_pattern=${STOP_PATTERN-$CRASH_PATTERN}   # STOP_PATTERN= (empty): the expected lines include a crash message, so a crash does not end the boot
    if [ -n "${EXPECT_PANIC-}" ]; then stop_pattern='\[EXCEPTION\]'; else set -- "$@" -no-reboot; fi
    "${QEMU_BINARY:-qemu-system-x86_64}" "$@" -serial file:"$log" >"$log.qemu" 2>&1 &   # QEMU_BINARY: a build with usb-redir (usb_audio.sh)
    local qemu_process=$!
    local deadline=$((SECONDS + timeout_seconds))
    while kill -0 "$qemu_process" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do
        if [ -n "$stop_pattern" ] && grep -qE "$stop_pattern" "$log"; then break; fi
        if grep -qvxFf <({ grep -oFf "$expected_file" "$log"; grep -aoE 'OCARINA-[A-Z0-9-]+-SKIP' "$log" | sed 's/-SKIP$/-OK/'; } | sort -u) "$expected_file"; then
            sleep "$POLL_INTERVAL_SECONDS"
            continue
        fi
        break
    done
    stop_process "$qemu_process" "$log"
    return 0
}

# boot_until_panic_screen <log> <timeout seconds> <screen file> -- <qemu arguments...>
# Waits for the end of a kernel panic report, saves the screen over QMP (PPM), then stops QEMU.
boot_until_panic_screen() {
    local log="$1" timeout_seconds="$2" screen="$3"
    shift 4
    local socket="$log.qmp"
    : >"$log"
    qemu-system-x86_64 "$@" -display none -no-reboot -serial file:"$log" -qmp unix:"$socket",server,nowait >"$log.qemu" 2>&1 &
    local qemu_process=$!
    local deadline=$((SECONDS + timeout_seconds))
    until grep -qF -- "---[ end Kernel panic" "$log" 2>/dev/null; do
        if ! kill -0 "$qemu_process" 2>/dev/null || [ "$SECONDS" -ge "$deadline" ]; then break; fi
        sleep "$POLL_INTERVAL_SECONDS"
    done
    if grep -qF -- "---[ end Kernel panic" "$log" 2>/dev/null; then
        python3 - "$socket" "$screen" <<'PYTHON'
import json, socket, sys
connection = socket.socket(socket.AF_UNIX)
connection.connect(sys.argv[1])
stream = connection.makefile("rw")
stream.readline()
for command in [{"execute": "qmp_capabilities"}, {"execute": "screendump", "arguments": {"filename": sys.argv[2]}}]:
    stream.write(json.dumps(command) + "\n")
    stream.flush()
    stream.readline()
PYTHON
    fi
    kill "$qemu_process" 2>/dev/null
    wait "$qemu_process" 2>/dev/null
    rm -f "$socket"
    return 0
}

# qmp_when_ready <log> <QMP socket> <ready line> <command>...: once the line is logged, sends each QMP command
# (JSON text); a number instead of a command waits that many seconds. Uses BOOT_TIMEOUT_SECONDS and QMP_TIMEOUT_SECONDS.
qmp_when_ready() {
    local log="$1" socket="$2" ready="$3"; shift 3
    local deadline=$((SECONDS + BOOT_TIMEOUT_SECONDS))
    until grep -qF -- "$ready" "$log" 2>/dev/null; do
        [ "$SECONDS" -lt "$deadline" ] && ! grep -qE '\[EXCEPTION\]|PANIC' "$log" 2>/dev/null || return 0
        sleep "$POLL_INTERVAL_SECONDS"
    done
    run_bounded "$log.qmp" "$QMP_TIMEOUT_SECONDS" python3 - "$socket" "$@" <<'PYTHON'
import json, socket, sys, time
connection = socket.socket(socket.AF_UNIX)
connection.connect(sys.argv[1])
stream = connection.makefile("rw")
stream.readline()
for command in ['{"execute": "qmp_capabilities"}'] + sys.argv[2:]:
    if command.isdigit():
        time.sleep(int(command))
        continue
    stream.write(command + "\n")
    stream.flush()
    while "event" in json.loads(stream.readline()): pass   # wait for the reply: QEMU drops queued commands on disconnect
PYTHON
}
