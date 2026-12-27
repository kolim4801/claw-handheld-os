#!/bin/bash
set -euo pipefail
target=$1
installed=$2
dirs=$3
modes=$4

# Restore surviving directories child-first, including on an interrupted install.
install_ok=0
declare -A saved=() applied=()
unlocked=()
restore_modes() {
	local status=$? i dst parent
	for ((i=${#unlocked[@]}-1; i>=0; i--)); do
		dst=${unlocked[i]}
		[[ $install_ok == 1 && ${applied[$dst]:-} ]] && continue
		# A partial copy may have replaced an old parent with a symlink.
		parent=${dst%/*}
		while [[ $parent != "$target" ]]; do
			[[ ! -L $parent ]] || continue 2
			parent=${parent%/*}
		done
		[[ ! -L $dst && -d $dst ]] || continue
		chmod -- "0${saved[$dst]}" "$dst" || status=1
	done
	exit "$status"
}
trap restore_modes EXIT
trap 'exit 1' HUP INT TERM

# The directory manifest is deepest first. Unlock parents before their children.
for action in unlock files dirs; do
	case "$action" in
		unlock) test -f "$dirs" || continue
			list="$dirs.topdown"
			tac "$dirs" > "$list" ;;
		files) list="$installed" ;;
		dirs) list="$dirs" ;;
	esac
	test -f "$list" || continue
	while IFS= read -r p; do
		case "/$p/" in */../*|*/./*|*//*) exit 1 ;; esac
		if test "$action" != files; then
			case "$p" in lib/firmware|lib/modules|usr/share|usr/share/alsa) continue ;; esac
		fi
		case "$p" in
			boot/*|usr/*) ;;
			lib/*) if test -L "$target/lib"; then
				test "$(readlink -- "$target/lib")" = usr/lib || exit 1
				p="usr/$p"
			fi ;;
			*) exit 1 ;;
		esac
		parent="$target"; rest="$p"
		while test "$rest" != "${rest#*/}"; do
			parent="$parent/${rest%%/*}"; rest="${rest#*/}"
			test ! -L "$parent" || { echo "claw-platform: symlink parent $parent" >&2; exit 1; }
			test -e "$parent" || continue 2
			test -d "$parent" || { echo "claw-platform: not a directory: $parent" >&2; exit 1; }
		done
		dst="$target/$p"
		if test "$action" = unlock; then
			if [[ ! -L $dst && -d $dst && ! ${saved[$dst]:-} ]]; then
				saved["$dst"]=$(stat -c '%a' -- "$dst")
				unlocked+=("$dst")
				chmod u+rwx -- "$dst"
			fi
			continue
		fi
		if test "$action" = dirs; then
			rmdir -- "$dst" 2>/dev/null || true
			continue
		fi
		if [ -L "$dst" ] || [ ! -d "$dst" ]; then rm -f -- "$dst" || exit 1; fi
	done < "$list"
	if test "$action" = unlock; then rm -f -- "$list" || exit 1; fi
done
# Save modes before creating roots. Apply file modes first, then directories deepest first.
bash "${BASH_SOURCE[0]%/*}/plan-modes.sh" "$target" "$dirs.new" > "$modes"
mkdir -p -- "$target/boot" "$target/usr"
if test -L "$target/lib"; then mkdir -p -- "$target/usr/lib"; else mkdir -p -- "$target/lib"; fi
# Record all paths before copying so a retry can clean a partial install.
mv -f -- "$installed.new" "$installed"
mv -f -- "$dirs.new" "$dirs"
rsync -rlt --no-specials --no-devices boot/ "$target/boot/"
rsync -rlt --no-specials --no-devices lib/ "$target/lib/"
rsync -rlt --no-specials --no-devices usr/ "$target/usr/"
while IFS= read -r entry; do
	p=${entry#* }
	if [[ -L $target/lib && ( $p == lib || $p == lib/* ) ]]; then p="usr/$p"; fi
	dst="$target/$p"
	chmod -- "${entry%% *}" "$dst" || exit 1
	if [[ ${saved[$dst]:-} ]]; then applied["$dst"]=1; fi
done < "$modes"
install_ok=1
