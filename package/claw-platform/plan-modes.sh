#!/bin/bash
set -euo pipefail
export LC_ALL=C
target=$1
dirs=$2

# Keep paths intact, including embedded tabs and trailing spaces.
sed -n 's/^f\t\([0-7]*\)\t/\1 /p' MODES
while IFS= read -r entry; do
    [[ $entry == d$'\t'* ]] || continue
    entry=${entry#*$'\t'}
    mode=${entry%%$'\t'*}
    path=${entry#*$'\t'}
    dst=$path
    if [[ -L $target/lib && ( $path == lib || $path == lib/* ) ]]; then
        dst=usr/$path
    fi
    [[ ! -d $target/$dst ]] || continue
    depth=${path//[^\/]/}
    printf '%d %s %s\n' "${#depth}" "$mode" "$path"
done < MODES | sort -rn |
while IFS= read -r entry; do
    entry=${entry#* }
    path=${entry#* }
    printf '%s\n' "$entry"
    case "$path" in
        boot|lib|lib/firmware|lib/modules|usr|usr/share|usr/share/alsa) ;;
        *) printf '%s\n' "$path" >&3 ;;
    esac
done 3> "$dirs"
