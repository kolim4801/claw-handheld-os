#!/bin/bash
set -euo pipefail
export LC_ALL=C
target=$1
installed=$2
dirs=$3
declare -A owned=() owned_dirs=() replacing=() incoming=() incoming_kind=()

# Check directories in parent-first order before looking up any leaf paths.
merged=no
if [[ -L $target/lib ]]; then
    [[ $(readlink -- "$target/lib") == usr/lib ]] || {
        echo "claw-platform: unexpected symlink $target/lib" >&2
        exit 1
    }
    merged=yes
fi
normalize_path() {
    normalized=$1
    if [[ $merged == yes && ( $1 == lib || $1 == lib/* ) ]]; then
        normalized=usr/$1
    fi
}

for list in "$installed" "$dirs"; do
    [[ -f $list ]] || continue
    while IFS= read -r path; do
        normalize_path "$path"
        if [[ $list == "$dirs" ]]; then
            owned_dirs["$normalized"]=1
        else
            owned["$normalized"]=1
        fi
    done < "$list"
done

directory_is_owned() {
    local root=$1 entry child
    [[ ${owned_dirs[$root]:-} ]] || return 1
    # Physical traversal keeps symlink targets outside the ownership check.
    find -P "$target/$root" -mindepth 1 -printf '%y%P\0' |
    while IFS= read -r -d '' entry; do
        child=$root/${entry:1}
        case ${entry:0:1} in
            d) [[ ${owned_dirs[$child]:-} ]] || return 1 ;;
            f|l) [[ ${owned[$child]:-} ]] || return 1 ;;
            *) return 1 ;;
        esac
    done
}

check_path() {
    normalize_path "$1"
    local path=$normalized kind=$2 dst=$target/$normalized parent=$normalized
    if [[ ${incoming[$path]:-} && ${incoming[$path]} != "$1" &&
          ( $kind != d || ${incoming_kind[$path]} != d ) ]]; then
        echo "claw-platform: ${incoming[$path]} and $1 both map to $dst" >&2
        exit 1
    fi
    incoming["$path"]=$1
    incoming_kind["$path"]=$kind
    # Cleanup removes owned leaves before plan-modes records the new directories.
    # Never inspect descendants through a symlink scheduled for removal.
    while [[ $parent == */* ]]; do
        parent=${parent%/*}
        if [[ ${replacing[$parent]:-} ]]; then return 0; fi
    done
    if [[ ! -L $dst && -d $dst ]]; then
        if [[ $kind == d ]] || directory_is_owned "$path"; then return 0; fi
    fi
    if [[ -L $dst || -e $dst ]]; then
        if [[ ${owned[$path]:-} && ( -L $dst || -f $dst ) ]]; then
            if [[ $kind == d ]]; then replacing["$path"]=1; fi
            return 0
        fi
        echo "claw-platform: refusing to overwrite existing path $dst" >&2
        exit 1
    fi
}

check_path usr d
# Keep the directory loop's replacement records for the file checks below.
shopt -s lastpipe
sed -n 's/^d\t[0-7]*\t//p' MODES | sort |
while IFS= read -r path; do check_path "$path" d; done
while IFS= read -r path; do check_path "$path" file; done < "$installed.new"
