#!/usr/bin/env bash
# Ubuntu packages for the test disks, downloaded once into ~/.cache/ocarina-os/packages (never committed). Sourced.
package_cache="${XDG_CACHE_HOME:-$HOME/.cache}/ocarina-os/packages"
mkdir -p "$package_cache"

package_archive() {   # package_archive <package>: path of the cached .deb
    ls "$package_cache/${1}_"*.deb | head -1
}

# fetch_packages <packages...>: downloads the missing ones into a private directory and renames them into the cache,
# so a disk builder running in parallel never sees half a file.
fetch_packages() {
    local download_directory package
    download_directory=$(mktemp -d "$package_cache/.download-XXXXXX")
    for package in "$@"; do
        if ! ls "$package_cache/${package}_"*.deb >/dev/null 2>&1; then
            (cd "$download_directory" && apt-get download "$package" >/dev/null) || { rm -rf "$download_directory"; return 1; }
            mv -n "$download_directory/${package}_"*.deb "$package_cache/"
        fi
    done
    rm -rf "$download_directory"
}

extract_packages() {  # extract_packages <root> <packages...>: unpacks whole packages into <root>
    local root="$1" package
    shift
    fetch_packages "$@" || return 1
    for package in "$@"; do dpkg-deb -x "$(package_archive "$package")" "$root"; done
}
