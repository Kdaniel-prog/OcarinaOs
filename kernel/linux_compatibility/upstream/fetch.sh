#!/usr/bin/env bash
# Usage: fetch.sh <tag> <destination> <sparse path>... — shallow, sparse clone of the Linux files the shim proof builds.
set -eu
tag=$1
destination=$2
shift 2
patch_directory="$(dirname "$0")/patches"

if [ "$(cat "$destination/.fetched" 2>/dev/null)" = "$tag" ]; then
    exit 0
fi
rm -rf "$destination"
mkdir -p "$(dirname "$destination")"
git -c advice.detachedHead=false clone --quiet --depth 1 --filter=blob:none --sparse --branch "$tag" \
    https://github.com/torvalds/linux.git "$destination"
git -C "$destination" sparse-checkout set --no-cone "$@"
for patch in "$patch_directory"/*.patch; do
    [ -e "$patch" ] || continue
    git -C "$destination" apply "$(realpath "$patch")"
done
echo "$tag" > "$destination/.fetched"
echo "[FETCH] Linux $tag sources in $destination"
