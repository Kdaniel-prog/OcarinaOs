#!/usr/bin/env bash
# Builds the step-8 test disk <directory>/wine.img: ext4 with busybox, a minimal Wine 9 tree and hello.exe. See docs/windows-compatibility.md.
set -eu
cd "$(dirname "$0")/../.."
source tools/test/package_cache.sh
directory=$1
tools_root="$directory/wine-tools"
disk_root="$directory/wine-root"
wine_dll_directory=usr/lib/x86_64-linux-gnu/wine
wine_files=(
    usr/lib/wine/wine64
    usr/lib/wine/wine64-preloader
    usr/lib/wine/wine64-preloader.static
    usr/lib/wine/wineserver64
    "$wine_dll_directory/x86_64-unix/ntdll.so"
    "$wine_dll_directory/x86_64-windows/ntdll.dll"
    "$wine_dll_directory/x86_64-windows/apisetschema.dll"
    "$wine_dll_directory/x86_64-windows/kernelbase.dll"
    "$wine_dll_directory/x86_64-windows/kernel32.dll"
    "$wine_dll_directory/x86_64-windows/msvcrt.dll"
    "$wine_dll_directory/x86_64-windows/ucrtbase.dll"
    usr/share/wine/nls/locale.nls
    usr/share/wine/nls/l_intl.nls
    usr/share/wine/nls/normnfc.nls
    usr/share/wine/nls/sortdefault.nls
    usr/share/wine/nls/c_1252.nls
    usr/share/wine/nls/c_437.nls
    usr/share/wine/nls/c_20127.nls
)
mkdir -p "$tools_root" "$disk_root/bin"

fetch_packages busybox-static wine64 wine64-preloader libwine libunwind8 liblzma5
if ! command -v x86_64-w64-mingw32-gcc >/dev/null; then
    extract_packages "$tools_root" gcc-mingw-w64-x86-64-win32 gcc-mingw-w64-x86-64-win32-runtime gcc-mingw-w64-base \
        binutils-mingw-w64-x86-64 mingw-w64-x86-64-dev mingw-w64-common
    PATH="$tools_root/usr/bin:$PATH"
    ln -sf x86_64-w64-mingw32-gcc-win32 "$tools_root/usr/bin/x86_64-w64-mingw32-gcc"
fi

for package in busybox-static libunwind8 liblzma5; do
    dpkg-deb --fsys-tarfile "$(package_archive "$package")" | tar -x -C "$tools_root"
done
for package in wine64 wine64-preloader libwine; do
    dpkg-deb --fsys-tarfile "$(package_archive "$package")" | tar -x -C "$disk_root" --wildcards "${wine_files[@]/#/./}" 2>/dev/null || true
done
for file in "${wine_files[@]}"; do [ -e "$disk_root/$file" ] || { echo "missing $file" >&2; exit 1; }; done
ln -s wineserver64 "$disk_root/usr/lib/wine/wineserver"   # replaces Debian's wrapper script, which hardcodes /usr/lib/wine
cp -L "$tools_root"/usr/lib/x86_64-linux-gnu/{libunwind.so.8,liblzma.so.5} "$disk_root/usr/lib/x86_64-linux-gnu/"

# The prefix wineboot would create, minus the registry: drive links and system32 links to the builtin DLLs.
prefix="$disk_root/wine-prefix"
mkdir -p "$prefix/dosdevices" "$prefix/drive_c/windows/system32"
ln -s ../drive_c "$prefix/dosdevices/c:"
ln -s / "$prefix/dosdevices/z:"
for dll in "$disk_root/$wine_dll_directory/x86_64-windows/"*; do
    ln -s "/mnt/sda/$wine_dll_directory/x86_64-windows/${dll##*/}" "$prefix/drive_c/windows/system32/${dll##*/}"
done

cp "$tools_root/usr/bin/busybox" "$disk_root/bin/busybox"
for applet in sh cat cp; do ln -s busybox "$disk_root/bin/$applet"; done
x86_64-w64-mingw32-gcc -O2 -o "$disk_root/hello.exe" tools/test/wine_hello.c
cat >"$disk_root/ocarina-autostart" <<'EOF'
#!/mnt/sda/bin/sh
export PATH=/mnt/sda/bin
export LD_LIBRARY_PATH=/mnt/sda/usr/lib/x86_64-linux-gnu
export WINEPREFIX=/tmp/wine-prefix
cp -R /mnt/sda/wine-prefix /tmp/wine-prefix
/mnt/sda/usr/lib/wine/wine64 /mnt/sda/hello.exe </dev/null 2>&1 | cat
EOF
chmod +x "$disk_root/ocarina-autostart"
/usr/sbin/mkfs.ext4 -q -F -d "$disk_root" "$directory/wine.img" 64M >/dev/null
