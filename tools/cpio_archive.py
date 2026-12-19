#!/usr/bin/env python3
"""cpio (newc) archives, the format of Linux initramfs, for boot modules the kernel unpacks ("archive:<name>",
docs/kernel/filesystems.md#boot-archives). As a program it packs a directory tree: cpio_archive.py <root> <output>."""
import os
import sys

CPIO_MAGIC = "070701"
CPIO_TRAILER = "TRAILER!!!"
MODE_DIRECTORY = 0o040755
MODE_FILE = 0o100644
MODE_SYMLINK = 0o120777


def cpio_entry(name, mode, data, inode):
    header = (f"{CPIO_MAGIC}{inode:08X}{mode:08X}{0:08X}{0:08X}{1:08X}{0:08X}{len(data):08X}"
              f"{0:08X}{0:08X}{0:08X}{0:08X}{len(name) + 1:08X}{0:08X}").encode("ascii")
    entry = header + name.encode("utf-8") + b"\0"
    entry += b"\0" * (-len(entry) % 4)
    entry += data
    return entry + b"\0" * (-len(data) % 4)


def write_entries(entries, path):
    """entries: (name, mode, data) in order, directories before what they hold."""
    with open(path, "wb") as output:
        for inode, (name, mode, data) in enumerate(entries, start=1):
            output.write(cpio_entry(name, mode, data, inode))
        output.write(cpio_entry(CPIO_TRAILER, 0, b"", 0))


def tree_entries(root):
    entries = []
    for directory, subdirectories, files in os.walk(root):
        subdirectories.sort()
        relative = os.path.relpath(directory, root).replace(os.sep, "/")
        if relative != ".":
            entries.append((relative, MODE_DIRECTORY, b""))
        for name in sorted(files):
            with open(os.path.join(directory, name), "rb") as file:
                entries.append((f"{relative}/{name}" if relative != "." else name, MODE_FILE, file.read()))
    return entries


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: cpio_archive.py <root directory> <output.cpio>")
    write_entries(tree_entries(sys.argv[1]), sys.argv[2])
