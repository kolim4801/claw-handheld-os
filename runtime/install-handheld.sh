#!/bin/sh
set -eu

if [ "$#" -ne 3 ]; then
    echo "Usage: $0 mounted-test-image compatibility-root board-overlay" >&2
    exit 2
fi
target=$(realpath "$1")
runtime=$(realpath "$2")
overlay=$(realpath "$3")
case "$target" in /var/lib/claw-graphics/buildroot-apps.*/mount|/var/lib/claw-graphics/buildroot-apps.*/mount-input) ;; *) exit 2 ;; esac
case "$(findmnt -nro SOURCE --mountpoint "$target")" in /dev/loop[0-9]*) ;; *) exit 2 ;; esac
test -x "$target/bin/busybox"
test -x "$target/usr/bin/bwrap"
test -f "$runtime/packages.txt"

install -d "$target/etc/claw/labwc" "$target/usr/share/dbus-1/services" \
    "$target/etc/xdg/xdg-desktop-portal" "$target/opt/claw-miracast/bin"
rsync -a --chown=root:root -- "$overlay/" "$target/"
sed -i 's@^::sysinit:/etc/init.d/rcS$@::sysinit:/usr/libexec/claw-rc-start@' "$target/etc/inittab"
grep -Fxq '::sysinit:/usr/libexec/claw-rc-start' "$target/etc/inittab"
rsync -a --chown=root:root -- "$runtime/" "$target/opt/claw-app-runtime/"
install -d -m 0755 "$target/opt/claw-app-runtime/var/cache/ldconfig"
install -m 0644 /dev/null "$target/opt/claw-app-runtime/etc/ld.so.cache"
install -m 0644 /dev/null "$target/opt/claw-app-runtime/var/cache/ldconfig/ld.so.cache"

app_lib=$target/opt/claw-app-runtime/usr/lib
media_driver=$target/usr/lib/va/iHD_drv_video.so
media_gmm=$target/usr/lib/libigdgmm.so.12
if [ -f "$media_driver" ] && [ -f "$media_gmm" ] && [ ! -e "$app_lib/dri/iHD_drv_video.so" ]; then
    # Keep an already bundled, different GmmLib paired with its own driver.
    if [ ! -e "$app_lib/libigdgmm.so.12" ]; then
        install -D -m 0644 "$media_gmm" "$app_lib/libigdgmm.so.12"
    fi
    if cmp -s "$media_gmm" "$app_lib/libigdgmm.so.12"; then
        install -D -m 0644 "$media_driver" "$app_lib/dri/iHD_drv_video.so"
    fi
fi

add_group() {
    if ! grep -q "^$1:" "$target/etc/group"; then
        grep -q "^[^:]*:[^:]*:$2:" "$target/etc/group" && exit 1
        printf '%s:x:%s:\n' "$1" "$2" >> "$target/etc/group"
    fi
}
add_group claw 1000
render_gid=$(awk -F: '{ used[$3] = 1 } END { for (id = 109; id < 1000; ++id) if (!used[id]) { print id; exit } }' "$target/etc/group")
test -n "$render_gid"
add_group render "$render_gid"
if ! grep -q '^claw:' "$target/etc/passwd"; then
    printf '%s\n' 'claw:x:1000:1000:Claw user:/home/claw:/bin/sh' >> "$target/etc/passwd"
    printf '%s\n' 'claw:!:0:0:99999:7:::' >> "$target/etc/shadow"
fi
groups=$target/etc/group
awk -F: 'BEGIN {OFS=FS}
    $1 ~ /^(video|render|audio|input|plugdev|netdev)$/ && $4 !~ /(^|,)claw(,|$)/ {
        $4 = ($4 == "" ? "claw" : $4 ",claw")
    }
    { print }
' "$groups" > "$groups.claw"
chmod --reference="$groups" "$groups.claw"
mv "$groups.claw" "$groups"
install -d -m 0750 -o 1000 -g 1000 "$target/home/claw"
chown -hR 1000:1000 "$target/home/claw"

for file in rc.xml themerc-override; do
    source=/home/claw/.config/labwc/$file
    [ ! -f "$source" ] || install -m 0644 "$source" "$target/etc/claw/labwc/$file"
done
for cmd in firefox steam gamescope antimicrox mako wtype wayvnc xdotool pactl foot python3 pgrep flatpak retroarch; do
    test -e "$runtime/usr/bin/$cmd"
    if [ ! -e "$target/usr/bin/$cmd" ] && [ ! -L "$target/usr/bin/$cmd" ]; then
        ln -s /usr/libexec/claw-app-runtime "$target/usr/bin/$cmd"
    fi
done
ln -sfn /usr/libexec/claw-app-runtime "$target/opt/claw-miracast/bin/gnome-network-displays"
install -d "$target/usr/local/bin"
ln -sfn /usr/libexec/claw-app-runtime "$target/usr/local/bin/claw-touchpad"
ln -sfn /usr/libexec/claw-app-runtime "$target/usr/local/bin/lanevertex"

for service in org.freedesktop.portal.Desktop org.freedesktop.portal.Documents \
    org.freedesktop.impl.portal.PermissionStore org.freedesktop.impl.portal.desktop.gtk \
    org.freedesktop.impl.portal.desktop.wlr; do
    source=$runtime/usr/share/dbus-1/services/$service.service
    test -f "$source"
    dest=$target/usr/share/dbus-1/services/$service.service
    sed 's#^Exec=#Exec=/usr/libexec/claw-app-runtime #' "$source" > "$dest"
    chmod 0644 "$dest"
done
sed -i 's#/usr/libexec/xdg-desktop-portal-wlr#/opt/claw-miracast/bin/xdg-desktop-portal-wlr#' \
    "$target/usr/share/dbus-1/services/org.freedesktop.impl.portal.desktop.wlr.service"
sed -i 's#^Exec=.*#Exec=/usr/libexec/claw-desktop-portal#' \
    "$target/usr/share/dbus-1/services/org.freedesktop.portal.Desktop.service"
cat > "$target/etc/xdg/xdg-desktop-portal/labwc-portals.conf" <<'CONF'
[preferred]
default=gtk
org.freedesktop.impl.portal.ScreenCast=wlr
org.freedesktop.impl.portal.Screenshot=wlr
CONF
chmod 0644 "$target/etc/xdg/xdg-desktop-portal/labwc-portals.conf"
install -m 0644 "$target/etc/xdg/xdg-desktop-portal/labwc-portals.conf" \
    "$target/opt/claw-app-runtime/usr/share/xdg-desktop-portal/portals/labwc-portals.conf"

for rule in /usr/lib/udev/rules.d/*steam* /etc/udev/rules.d/62-claw-ish-pm.rules; do
    [ ! -f "$rule" ] || install -D -m 0644 "$rule" "$target$rule"
done
printf '%s\n' 'Installed the handheld session and isolated application runtime on the test filesystem.'
