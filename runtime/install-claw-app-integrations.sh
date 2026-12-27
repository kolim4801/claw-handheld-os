#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    echo "Usage: $0 mounted-device-test-image" >&2
    exit 2
fi
target=$(realpath "$1")
case "$target" in /var/lib/claw-graphics/buildroot-apps.*/mount-input) ;; *) exit 2 ;; esac
case "$(findmnt -nro SOURCE --mountpoint "$target")" in /dev/loop[0-9]*) ;; *) exit 2 ;; esac
test -x "$target/bin/busybox"

integration=/opt/claw-sdl-launcher/integration
install -d -m 0755 "$target$integration"
for file in browser.sh browser-history.py terminal.sh terminal-shell.sh agy.sh claude.sh codex-remote.sh codex.sh; do
    if [ -x "$integration/$file" ]; then mode=0755; else mode=0644; fi
    install -m "$mode" "$integration/$file" "$target$integration/$file"
    cmp "$integration/$file" "$target$integration/$file"
done
for file in browser-home.html browser-home-runtime.html foot.ini; do
    install -m 0644 "$integration/$file" "$target$integration/$file"
    cmp "$integration/$file" "$target$integration/$file"
done
# The browser refreshes its URL list in this directory under the desktop user's UID.
chown 1000:1000 "$target$integration"
install -D -m 0755 /usr/bin/chpst "$target/usr/bin/chpst"
ln -sfn /opt/claw-sdl-launcher/services/build/claw-miracast-panel "$target/usr/local/bin/claw-miracast-panel"
printf '%s\n' 'Installed the original launcher integrations on the device-local test filesystem.'
