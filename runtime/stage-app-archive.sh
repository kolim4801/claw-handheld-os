#!/bin/sh
set -eu

base=/var/lib/claw-system
test "$(stat -c '%a %u:%g' "$base")" = '700 0:0'
test ! -e "$base/apps"
test ! -L "$base/apps"
umask 077
temp=$(mktemp -d "$base/.apps.XXXXXXXX")
complete=0
trap 'if [ "$complete" = 0 ]; then rm -r "$temp"; fi' EXIT
install -d -m 0755 "$temp/usr" "$temp/opt" "$temp/var/lib/flatpak"
chmod 0755 "$temp"
copy_usr() {
    rsync -aHAXSx --numeric-ids --exclude='/lib/modules/' --exclude='/lib/firmware/' \
        --exclude='/lib/xbps.d/' --exclude='/share/xbps.d/' --exclude='/bin/xbps-*' \
        --exclude='/bin/grub-*' --exclude='/lib/grub/' --exclude='/share/grub/' \
        --exclude='/bin/dracut*' --exclude='/lib/dracut/' \
        --exclude='/bin/s6-linux-init*' --exclude='/lib/s6-linux-init/' "$@"
}
copy_usr /usr/ "$temp/usr/"
rsync -aHAXSx --numeric-ids /opt/ "$temp/opt/"
install -D -m 0644 /etc/ld.so.cache "$temp/etc/ld.so.cache"
rsync -aHAXSx --numeric-ids /var/lib/flatpak/ "$temp/var/lib/flatpak/"
test -x "$temp/usr/bin/sh"
test -x "$temp/usr/bin/wine"
test -x "$temp/usr/bin/retroarch"
test -x "$temp/opt/eden/Eden-v0.2.1.AppImage"
test ! -d "$temp/usr/lib/modules"
test ! -d "$temp/usr/lib/firmware"
mv -T -- "$temp" "$base/apps"
sync -f "$base/apps"
complete=1
printf 'Independent app runtime is ready. Allocated MiB: '
du -sm "$base/apps" | cut -f1
