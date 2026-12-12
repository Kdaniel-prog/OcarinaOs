#!/usr/bin/env bash
# Ubuntu packages for the test disks, downloaded once into ~/.cache/ocarina-os/packages (never committed). Sourced.
package_cache="${XDG_CACHE_HOME:-$HOME/.cache}/ocarina-os/packages"
PACKAGES_UNAVAILABLE=77  # exit code of a disk builder when apt-get cannot download a package
mkdir -p "$package_cache"

package_archive() {   # package_archive <package>: path of the cached .deb
    ls "$package_cache/${1}_"*.deb | head -1
}

fetch_packages() {    # fetch_packages <packages...>: downloads the missing ones, exits with PACKAGES_UNAVAILABLE on failure
    for package in "$@"; do
        if ! ls "$package_cache/${package}_"*.deb >/dev/null 2>&1; then
            (cd "$package_cache" && apt-get download "$package" >/dev/null) || exit "$PACKAGES_UNAVAILABLE"
        fi
    done
}

extract_packages() {  # extract_packages <root> <packages...>: unpacks whole packages into <root>
    local root="$1"; shift
    fetch_packages "$@"
    for package in "$@"; do dpkg-deb -x "$(package_archive "$package")" "$root"; done
}
