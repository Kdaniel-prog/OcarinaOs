#!/usr/bin/env python3
"""Packs the icons that the given sources name into one file the toolkit searches by name (docs/desktop/compositor.md).

C sources name an icon as a "ic_fluent_..." string (or "folder", the CC0 colour folder); desktop entries as Icon=ic_fluent_...
"""

import argparse
import os
import re
import struct

MAGIC = b"OCIP"
ICON_NAME = re.compile(rb'(?:"|^Icon=)(ic_fluent_[a-z0-9_]+|folder)(?="|\r?$)', re.MULTILINE)
HEADER = struct.Struct("<4sI")   # magic, icon count
ENTRY = struct.Struct("<III")    # name offset, SVG offset, SVG length (the SVG text ends with a zero byte)


def referenced_names(sources):
    names = set()
    for source in sources:
        with open(source, "rb") as stream:
            names.update(match.decode() for match in ICON_NAME.findall(stream.read()))
    return sorted(names)


def pack(names, icon_directory):
    strings, svgs = bytearray(), bytearray()
    entries = []
    for name in names:
        with open(os.path.join(icon_directory, name + ".svg"), "rb") as stream:
            svg = stream.read() + b"\0"
        entries.append((len(strings), len(svgs), len(svg) - 1))
        strings += name.encode() + b"\0"
        svgs += svg
    table_end = HEADER.size + ENTRY.size * len(entries)
    blob = bytearray(HEADER.pack(MAGIC, len(entries)))
    for name_offset, svg_offset, length in entries:
        blob += ENTRY.pack(table_end + name_offset, table_end + len(strings) + svg_offset, length)
    return bytes(blob + strings + svgs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--icons", required=True, help="directory with the Fluent SVG files")
    parser.add_argument("--output", required=True)
    parser.add_argument("sources", nargs="+", help="C sources and desktop entries that name icons")
    arguments = parser.parse_args()
    names = referenced_names(arguments.sources)
    with open(arguments.output, "wb") as stream:
        stream.write(pack(names, arguments.icons))
    print("[ICONS] %d icons packed into %s" % (len(names), arguments.output))


if __name__ == "__main__":
    main()
