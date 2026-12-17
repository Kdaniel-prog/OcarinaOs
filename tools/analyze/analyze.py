#!/usr/bin/env python3
"""Static analysis with a 0-new-warnings ratchet (docs/testing.md, "Static analysis")."""

import argparse
import collections
import concurrent.futures
import os
import re
import shlex
import subprocess
import sys

import function_shape

DIRECTORY = os.path.dirname(os.path.abspath(__file__))
BASELINE_DIRECTORY = os.path.join(DIRECTORY, "baseline")
CPPCHECK_SUPPRESSIONS = os.path.join(DIRECTORY, "cppcheck_suppressions.txt")
THIRD_PARTY = "third_party/"
WAYLAND_LIBRARY = os.path.join(DIRECTORY, "wayland.cfg")   # libwayland list macros: cppcheck runs without system headers
CHECKS = ("gcc-analyzer", "cppcheck", "sparse", "function-shape")

GCC_FUNCTION = re.compile(r"^(?P<file>[^:\s]+): In function '(?P<function>[^']+)':$")
GCC_WARNING = re.compile(r"^(?P<file>[^:\s]+):(?P<line>\d+):\d+: warning: (?P<message>.*) \[(?P<option>-Wanalyzer-[^\]]+)\]$")
SPARSE_WARNING = re.compile(r"^(?P<file>[^:\s]+):(?P<line>\d+):\d+: (?P<kind>warning|error): (?P<message>.*)$")


def run(command, **options):
    environment = dict(os.environ, LC_ALL="C", **options.pop("environment", {}))
    return subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=environment, **options).stdout


def location(match):
    return os.path.normpath(match.group("file")).replace(os.sep, "/"), int(match.group("line"))


def compile_command(arguments, source):
    if source in arguments.wayland_sources:
        flags = shlex.split(arguments.wayland_flags)
    else:
        flags = shlex.split(arguments.user_flags if source.startswith("distribution/") else arguments.kernel_flags)
    return flags + [source, "-c", "-o", "/dev/null"]


def gcc_analyzer_findings(arguments, source):
    output = run(["x86_64-linux-gnu-gcc", "-fanalyzer", "-Wno-error"] + compile_command(arguments, source))
    function = ""
    findings = []
    for line in output.splitlines():
        match = GCC_FUNCTION.match(line)
        if match:
            function = match.group("function")
            continue
        match = GCC_WARNING.match(line)
        if match:
            path, line_number = location(match)
            findings.append((path, line_number, "%s|%s|%s" % (function, match.group("option"), match.group("message"))))
    return findings


def sparse_findings(arguments, source):
    # libwayland's wl_resource_for_each macros assign 0 to a pointer.
    quiet = ["-Wno-non-pointer-null"] if source in arguments.wayland_sources else []
    output = run(["cgcc", "-no-compile"] + quiet + compile_command(arguments, source), environment={"REAL_CC": "x86_64-linux-gnu-gcc"})
    findings = []
    for line in output.splitlines():
        match = SPARSE_WARNING.match(line)
        if match:
            path, line_number = location(match)
            findings.append((path, line_number, match.group("message")))
    return findings


def include_flags(flags):
    return sorted(set(flag for flag in shlex.split(flags) if flag.startswith("-I")))


def cppcheck_run(includes, sources):
    command = ["cppcheck", "-q", "--enable=warning,performance,portability", "--inline-suppr",
               "--suppressions-list=" + CPPCHECK_SUPPRESSIONS, "--max-configs=1", "-D__x86_64__", "-D__GNUC__",
               "-j", str(os.cpu_count()), "--template={file}|{id}|{message}"] + includes + sources
    return [line for line in run(command).splitlines()
            if line.count("|") >= 2 and not line.startswith("...") and not line.startswith(THIRD_PARTY)]


def cppcheck_findings(arguments, sources):
    wayland = [source for source in sources if source in arguments.wayland_sources]
    others = [source for source in sources if source not in arguments.wayland_sources]
    return (cppcheck_run(include_flags(arguments.kernel_flags + " " + arguments.user_flags), others) +
            cppcheck_run(include_flags(arguments.wayland_flags) + ["--library=" + WAYLAND_LIBRARY], wayland))


def per_file(function, arguments, sources):
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count()) as executor:
        results = executor.map(lambda source: function(arguments, source), sources)
    # A header finding repeats in every includer; vendored code is never edited (clean-code skill).
    unique = {finding for result in results for finding in result if not finding[0].startswith(THIRD_PARTY)}
    return ["%s|%s" % (path, message) for path, _, message in sorted(unique)]


def collect(check, arguments, sources):
    if check == "gcc-analyzer":
        return per_file(gcc_analyzer_findings, arguments, sources)
    if check == "sparse":
        return per_file(sparse_findings, arguments, sources)
    if check == "cppcheck":
        return cppcheck_findings(arguments, sources)
    return function_shape.findings(sources)


def read_baseline(check):
    path = os.path.join(BASELINE_DIRECTORY, check + ".txt")
    if not os.path.exists(path):
        return collections.Counter()
    with open(path, encoding="utf-8") as stream:
        return collections.Counter(line.rstrip("\n") for line in stream if line.strip())


def write_baseline(check, findings):
    os.makedirs(BASELINE_DIRECTORY, exist_ok=True)
    with open(os.path.join(BASELINE_DIRECTORY, check + ".txt"), "w", encoding="utf-8", newline="\n") as stream:
        stream.write("".join(finding + "\n" for finding in sorted(findings)))


def compare(check, findings):
    current = collections.Counter(findings)
    baseline = read_baseline(check)
    new = sorted((current - baseline).elements())
    fixed = sum((baseline - current).values())
    print("  %-14s %4d findings, baseline %4d, new %d, fixed %d" % (check, len(findings), sum(baseline.values()), len(new), fixed))
    for finding in new:
        print("    NEW  " + finding)
    return len(new)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel-flags", required=True, help="the kernel compiler flags")
    parser.add_argument("--user-flags", required=True, help="the userspace compiler flags")
    parser.add_argument("--kernel-sources", nargs="+", required=True)
    parser.add_argument("--wayland-flags", required=True, help="the compiler flags of the glibc Wayland programs")
    parser.add_argument("--wayland-sources", nargs="+", required=True)
    parser.add_argument("--update", action="store_true", help="rewrite the baselines with today's findings")
    parser.add_argument("--only", choices=CHECKS, action="append", help="run only this check (repeatable)")
    arguments = parser.parse_args()

    user_sources = sorted(os.path.join(root, name) for root, _, names in os.walk("distribution/userspace") for name in names if name.endswith(".c"))
    user_sources = [source.replace(os.sep, "/") for source in user_sources]
    if not user_sources:
        parser.error("no C sources found in distribution/userspace")
    sources = list(arguments.kernel_sources) + sorted(set(user_sources) | set(arguments.wayland_sources))
    new_total = 0
    for check in arguments.only or CHECKS:
        findings = collect(check, arguments, sources)
        if arguments.update:
            write_baseline(check, findings)
            print("  %-14s baseline rewritten: %d findings" % (check, len(findings)))
        else:
            new_total += compare(check, findings)
    if new_total:
        print("FAIL: %d new finding(s). Fix them; never add them to the baseline (docs/testing.md)." % new_total)
        return 1
    print("ANALYZE PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
