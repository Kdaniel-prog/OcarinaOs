#!/usr/bin/env bash
# Usage: fetch_busybox.sh <output>: the static busybox of Ubuntu's busybox-static package, the recovery shell (docs/kernel/boot.md).
set -eu
output=$1
package_cache="${XDG_CACHE_HOME:-$HOME/.cache}/ocarina-os/packages"
mkdir -p "$package_cache"
if ! ls "$package_cache"/busybox-static_*.deb >/dev/null 2>&1; then
    download=$(mktemp -d)
    (cd "$download" && apt-get download busybox-static >/dev/null)
    mv "$download"/busybox-static_*.deb "$package_cache/"
    rmdir "$download"
fi
unpacked=$(mktemp -d)
trap 'rm -rf "$unpacked"' EXIT
dpkg-deb -x "$(ls "$package_cache"/busybox-static_*.deb | head -1)" "$unpacked"
cp "$unpacked/usr/bin/busybox" "$output"
