#!/usr/bin/env bash
# Usage: fetch.sh <tag> <destination> <sparse path>... — shallow, sparse clone of the Linux files the shim proof builds.
set -eu
tag=$1
destination=$2
shift 2
patch_directory="$(dirname "$0")/patches"
stamp="$tag $*"

if [ "$(cat "$destination/.fetched" 2>/dev/null)" = "$stamp" ]; then
    exit 0
fi
# Same tag, new path list: widen the checkout; blobs come on demand, so no new clone is needed.
if [ "$(cut -d' ' -f1 "$destination/.fetched" 2>/dev/null)" != "$tag" ]; then
    rm -rf "$destination"
    mkdir -p "$(dirname "$destination")"
    git -c advice.detachedHead=false clone --quiet --depth 1 --filter=blob:none --sparse --branch "$tag" \
        https://github.com/torvalds/linux.git "$destination"
fi
git -C "$destination" sparse-checkout set --no-cone "$@"
for patch in "$patch_directory"/*.patch; do
    [ -e "$patch" ] || continue
    git -C "$destination" apply --reverse --check "$(realpath "$patch")" 2>/dev/null ||
        git -C "$destination" apply "$(realpath "$patch")"
done
echo "$stamp" > "$destination/.fetched"
echo "[FETCH] Linux $tag sources in $destination"
