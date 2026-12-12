#!/usr/bin/env bash
# Usage: kbuild_objects.sh <linux source> <.config> <directory>...
# Prints the .c files a Kbuild Makefile builds into the kernel (obj-y, composite objects, subdirectories) for that config.
set -eu
source_directory=$1
config=$2
shift 2
for directory in "$@"; do
    printed=$(make --no-print-directory -s -f - <<MAKEFILE
include $config
src := $source_directory/$directory
obj := $directory
include $source_directory/$directory/Makefile
composite = \$(foreach object,\$(obj-y),\$(if \$(filter %/,\$(object)),,\$(or \$(strip \$(\$(object:.o=-y)) \$(\$(object:.o=-objs))),\$(object))))
print: ; @echo \$(sort \$(composite)) \$(filter %/,\$(obj-y))
MAKEFILE
)
    for entry in $printed; do
        case "$entry" in
            */) bash "$0" "$source_directory" "$config" "$directory/${entry%/}" ;;
            *)  echo "$directory/${entry%.o}.c" ;;
        esac
    done
done
