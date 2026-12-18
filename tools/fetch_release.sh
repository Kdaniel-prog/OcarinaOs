#!/usr/bin/env bash
# Usage: fetch_release.sh <url> <sha256> <directory>: unpacks a release archive into directory, downloaded once into the cache (docs/desktop/compositor.md).
set -eu
url=$1 checksum=$2 directory=$3
cache="${XDG_CACHE_HOME:-$HOME/.cache}/ocarina-os/releases"
archive="$cache/$(basename "$url")"
mkdir -p "$cache"
if [ ! -f "$archive" ]; then
    curl -sfL --retry 3 -o "$archive.part" "$url"
    mv "$archive.part" "$archive"
fi
if ! echo "$checksum  $archive" | sha256sum -c --quiet; then
    rm -f "$archive"
    echo "fetch_release.sh: checksum mismatch for $url" >&2
    exit 1
fi
rm -rf "$directory" && mkdir -p "$directory"
case "$archive" in
    *.zip) python3 -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])' "$archive" "$directory" ;;
    *) tar -xf "$archive" -C "$directory" --strip-components=1 ;;
esac
