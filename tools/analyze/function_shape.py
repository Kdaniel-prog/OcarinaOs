#!/usr/bin/env python3
"""Function shape check: more than 4 parameters or more than 60 lines (CLAUDE.md rule 11, docs/testing.md)."""

import re
import sys

MAXIMUM_PARAMETERS = 4
MAXIMUM_LINES = 60
EXEMPT_PREFIXES = ("sys_", "Nt", "Zw", "bsd_", "mach_")
EXEMPT_DIRECTORIES = ("kernel/driver_compatibility/linux/", "third_party/")
WAYLAND_TYPES = ("struct wl_", "struct xdg_")
TOKENS = re.compile(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|^[ \t]*#(?:\\\n|[^\n])*', re.DOTALL | re.MULTILINE)
ATTRIBUTE_SUFFIX = re.compile(r"\s*__attribute__\s*\(\(.*\)\)\s*$", re.DOTALL)


def blank_out(match):
    return re.sub(r"[^\n]", " ", match.group(0))


def split_parameters(text):
    parameters, depth, current = [], 0, ""
    for character in text:
        depth += character in "(["
        depth -= character in ")]"
        if character == "," and depth == 0:
            parameters.append(current)
            current = ""
        else:
            current += character
    parameters.append(current)
    return [parameter for parameter in (item.strip() for item in parameters) if parameter and parameter != "void"]


def fixed_by_protocol(parameters):
    """Wayland request handlers (wl_client first) and client listeners (data, then the proxy) have the protocol's shape."""
    if parameters and parameters[0].startswith("struct wl_client"):
        return True
    return len(parameters) > 1 and parameters[0].startswith("void *") and parameters[1].startswith(WAYLAND_TYPES)


def parse_header(header):
    """Returns (name, parameter list) when the text before a top-level brace is a function head."""
    header = ATTRIBUTE_SUFFIX.sub("", header.strip())
    if not header.endswith(")") or "=" in re.sub(r"\(.*\)", "", header, flags=re.DOTALL):
        return None
    depth = 0
    for index in range(len(header) - 1, -1, -1):
        depth += header[index] == ")"
        depth -= header[index] == "("
        if depth == 0:
            name = re.search(r"([A-Za-z_]\w*)\s*$", header[:index])
            if name and name.group(1) not in ("if", "while", "for", "switch", "sizeof"):
                return name.group(1), split_parameters(header[index + 1:-1])
            return None
    return None


def functions(text):
    """Yields (name, parameter list, line count) for every function definition in C source text."""
    text = TOKENS.sub(blank_out, text)
    header_start, index = 0, 0
    while index < len(text):
        character = text[index]
        if character == "{":
            header = text[header_start:index]
            end, nesting = index, 0
            while end < len(text):
                nesting += text[end] == "{"
                nesting -= text[end] == "}"
                if nesting == 0:
                    break
                end += 1
            head = parse_header(header)
            if head:
                first_line = text.count("\n", 0, header_start + len(header) - len(header.lstrip())) + 1
                yield head[0], head[1], text.count("\n", 0, end) + 2 - first_line
            index = end
            header_start = end + 1
        elif character == ";":
            header_start = index + 1
        index += 1


def violations(sources):
    """Yields (path, function, kind, size) for every function over a limit that is not an external ABI signature."""
    for path in sources:
        if path.startswith(EXEMPT_DIRECTORIES):
            continue
        with open(path, encoding="utf-8", errors="replace") as stream:
            for name, parameters, lines in functions(stream.read()):
                if name.startswith(EXEMPT_PREFIXES):
                    continue
                if len(parameters) > MAXIMUM_PARAMETERS and not fixed_by_protocol(parameters):
                    yield path, name, "parameters", len(parameters)
                if lines > MAXIMUM_LINES:
                    yield path, name, "lines", lines


def findings(sources):
    return ["%s|%s|%s" % (path, name, kind) for path, name, kind, _ in violations(sources)]


if __name__ == "__main__":
    for path, name, kind, size in sorted(violations(sys.argv[1:])):
        print("%s %s: %d %s" % (path, name, size, kind))
