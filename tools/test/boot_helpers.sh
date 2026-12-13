#!/usr/bin/env bash
# Shared helpers for the smoke tests: PASS/FAIL reporting and QEMU boots that stop as soon as every expected line appears.

failures=0
POLL_INTERVAL_SECONDS=0.3

report() {                # report <PASS|FAIL> <name>
    printf '  %-4s %s\n' "$1" "$2"
    [ "$1" = PASS ] || failures=$((failures + 1))
}

expect_line() {           # expect_line <log> <fixed string> <test name>
    if grep -qF -- "$2" "$1" 2>/dev/null; then report PASS "$3"; else report FAIL "$3"; fi
}

expect_line_count() {     # expect_line_count <log> <fixed string> <minimum count> <test name>
    if [ "$(grep -cF -- "$2" "$1" 2>/dev/null)" -ge "$3" ]; then report PASS "$4"; else report FAIL "$4"; fi
}

expect_no_crash() {       # expect_no_crash <log> <test name>
    if grep -qE '\[EXCEPTION\]|PANIC' "$1" 2>/dev/null; then report FAIL "$2"; else report PASS "$2"; fi
}

# boot_until <log> <timeout seconds> <expected lines file> -- <qemu arguments...>
# Runs QEMU with serial output to <log>; stops when every line of the expected file is in the log, on a CPU exception, or at the timeout.
boot_until() {
    local log="$1" timeout_seconds="$2" expected_file="$3"
    shift 4
    : >"$log"
    [[ " $* " == *" -display "* ]] || set -- "$@" -display none   # headless unless the caller picked a display (virgl needs sdl,gl=on)
    qemu-system-x86_64 "$@" -no-reboot -serial file:"$log" >"$log.qemu" 2>&1 &
    local qemu_process=$!
    local deadline=$((SECONDS + timeout_seconds))
    while kill -0 "$qemu_process" 2>/dev/null && [ "$SECONDS" -lt "$deadline" ]; do
        if grep -qE '\[EXCEPTION\]|PANIC' "$log"; then break; fi
        if grep -qvxFf <(grep -oFf "$expected_file" "$log" | sort -u) "$expected_file"; then
            sleep "$POLL_INTERVAL_SECONDS"
            continue
        fi
        break
    done
    kill "$qemu_process" 2>/dev/null
    wait "$qemu_process" 2>/dev/null
    return 0
}
