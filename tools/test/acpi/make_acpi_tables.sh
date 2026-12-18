#!/usr/bin/env bash
# Compiles the test SSDTs into <directory>/acpi-{thermal,cppc,critical,power}.aml with iasl from acpica-tools (docs/testing.md).
set -eu
cd "$(dirname "$0")/../../.."
directory=$1
package_cache="${XDG_CACHE_HOME:-$HOME/.cache}/ocarina-os/packages"
tools_root="$directory/acpi-tools"
mkdir -p "$package_cache" "$tools_root"
if ! ls "$package_cache/acpica-tools_"*.deb >/dev/null 2>&1; then
    download_directory=$(mktemp -d "$package_cache/.download-XXXXXX")
    (cd "$download_directory" && apt-get download acpica-tools >/dev/null)
    mv -n "$download_directory/acpica-tools_"*.deb "$package_cache/"
    rm -rf "$download_directory"
fi
for archive in "$package_cache/acpica-tools_"*.deb; do dpkg-deb -x "$archive" "$tools_root"; done
# iasl rejects CRLF line ends of a Windows checkout
for source in acpi_test_tables acpi_test_table; do tr -d '\r' <"tools/test/acpi/$source.asl" >"$directory/$source.asl"; done
for variant in thermal cppc critical; do
    "$tools_root/usr/bin/iasl" -D "${variant^^}" -p "$directory/acpi-$variant" "$directory/acpi_test_tables.asl" >/dev/null
done
"$tools_root/usr/bin/iasl" -p "$directory/acpi-power" "$directory/acpi_test_table.asl" >/dev/null
