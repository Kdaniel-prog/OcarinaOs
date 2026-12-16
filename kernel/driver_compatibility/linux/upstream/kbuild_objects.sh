#!/usr/bin/env bash
# Usage: kbuild_objects.sh <linux source> <.config> <make variable> <directory>...
# Prints make lines for the .c files a Kbuild Makefile builds into the kernel (obj-y, composite objects, subdirectories)
# for that config: "<variable> += <file>.c" and the file's KBUILD_MODNAME (its composite object's name).
set -eu
source_directory=$1
config=$2
variable=$3
shift 3
for directory in "$@"; do
    printed=$(env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL make --no-print-directory -s -f - <<MAKEFILE   # no "Entering directory" lines from a parent make
include $config
src := $source_directory/$directory
obj := $directory
include $source_directory/$directory/Makefile
parts = \$(or \$(strip \$(\$(1:.o=-y)) \$(\$(1:.o=-objs))),\$(1))
composite = \$(foreach object,\$(obj-y),\$(if \$(filter %/,\$(object)),,\$(foreach part,\$(call parts,\$(object)),\$(part):\$(object))))
print: ; @echo \$(sort \$(composite)) \$(filter %/,\$(obj-y))
MAKEFILE
)
    for entry in $printed; do
        case "$entry" in
            */) bash "$0" "$source_directory" "$config" "$variable" "$directory/${entry%/}" ;;
            *)  part=${entry%%:*} module=${entry##*:}
                echo "$variable += $directory/${part%.o}.c"
                echo "\$(LINUX_UPSTREAM_OUTPUT)/$directory/${part%.o}.o: LINUX_MODULE_NAME = $(echo "${module%.o}" | tr - _)" ;;
        esac
    done
done
