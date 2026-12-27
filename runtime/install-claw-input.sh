#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    echo "Usage: $0 mounted-test-image" >&2
    exit 2
fi
target=$(realpath "$1")
case "$target" in /var/lib/claw-graphics/buildroot-apps.*/mount-input) ;; *) exit 2 ;; esac
case "$(findmnt -nro SOURCE --mountpoint "$target")" in /dev/loop[0-9]*) ;; *) exit 2 ;; esac
test -x "$target/bin/busybox"

launcher=/opt/claw-sdl-launcher
speech=/opt/claw-whisper-candidate-20261001
home=/home/claw
install_binary() {
    install -D -m 0755 "$1" "$target$1"
    cmp "$1" "$target$1"
}

# Use the same main-panel and eDP keyboard executables and unchanged F22 dispatch.
install_binary "$launcher/keyboard/wvkbd-claw"
install_binary /opt/claw-osk/wvkbd-claw
install_binary "$launcher/integration/keyboard.sh"
install_binary "$speech/build/bin/whisper-cli"
install_binary "$speech/build-vulkan/bin/whisper-cli"
for tool in /usr/bin/timeout /usr/bin/wlrctl /usr/bin/notify-send; do
    install_binary "$tool"
done
notify_lib=$(readlink -f /usr/lib/libnotify.so.4)
test -f "$notify_lib"
install -D -m 0644 "$notify_lib" "$target/usr/lib/${notify_lib##*/}"
ln -sfn "${notify_lib##*/}" "$target/usr/lib/libnotify.so.4"

install -d -m 0755 "$target/usr/local/libexec" "$target/usr/local/libexec/claw"
ln -sfn "$launcher/services/build/claw-wait-signals" "$target/usr/local/libexec/claw/claw-wait-signals"
install -m 0755 "$home/.local/bin/claw-keyboard" "$target/usr/local/libexec/claw/claw-keyboard"
install -d -m 0755 -o 1000 -g 1000 "$target$home/.local/bin"
ln -sfn /usr/local/libexec/claw/claw-keyboard "$target$home/.local/bin/claw-keyboard"
ln -sfn "$launcher/services/build/claw-dictation" "$target$home/.local/bin/claw-dictation"
chown -h 1000:1000 "$target$home/.local/bin/claw-keyboard" "$target$home/.local/bin/claw-dictation"

grep -Fq 'key="F22"' "$target/etc/claw/labwc/rc.xml"
grep -Fq 'command="/home/claw/.local/bin/claw-dictation toggle"' "$target/etc/claw/labwc/rc.xml"
printf '%s\n' 'Installed the original two keyboard backends, F22 dictation route and local speech engines.'
