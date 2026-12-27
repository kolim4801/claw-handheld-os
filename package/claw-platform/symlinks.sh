#!/bin/bash
set -euo pipefail
export LC_ALL=C

# Read NUL-delimited fields so even trailing newlines survive validation.
find boot lib usr -printf '%p\0%l\0' |
while IFS= read -r -d '' path && IFS= read -r -d '' target; do
    if [[ $path == *$'\n'* || $target == *$'\n'* ]]; then
        printf 'Newline in platform path or link target: %q\n' "$path" >&2
        exit 1
    fi
    if [[ $path == *\\* && ! -L $path && ( -f $path || -d $path ) ]]; then
        printf 'Backslash in platform file or directory path: %q\n' "$path" >&2
        exit 1
    fi
    [[ -n $target ]] || continue
    printf '%d:%s\t%d:%s\n' "${#path}" "$path" "${#target}" "$target"
done | sort
