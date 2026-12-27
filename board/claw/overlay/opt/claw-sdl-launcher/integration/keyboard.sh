#!/bin/sh
# Candidate PNG keyboard; the original remains the fallback outside SDL trials.
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
runtime=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
{
flock -x 9 || {
    printf '%s\n' 'Cannot acquire keyboard launch lock.' >&2
    exit 1
}
pid=$(pgrep -u "$(id -u)" -f "^$root/keyboard/wvkbd-claw --auto" | head -n 1)
if [ -z "$pid" ]; then
    "$root/keyboard/wvkbd-claw" --auto --hidden --no-popup -L 360 -H 360 -R 0 \
      --glyph-atlas "$root/assets/font.png" --glyph-size 37.333333 \
      --control-fifo "$runtime/claw-sdl-keyboard.fifo" \
      --state-file "$runtime/claw-sdl-keyboard.json" \
      -l german,coding,shortcuts --landscape-layers german,coding,shortcuts \
      --bg 060606 --fg 0d0b09 --fg-sp 0d0b09 --text f2ebde --text-sp d8b477 \
      --press 271f15 --press-sp 271f15 --text-press d8b477 --text-press-sp d8b477 \
      --swipe d8b47740 --swipe-sp d8b47740 --text-swipe d8b477 --text-swipe-sp d8b477 \
      9>&- >/dev/null 2>&1 &
    pid=$!
fi
# Wait until Wayland setup is complete and the signal loop is ready.
/usr/local/libexec/claw/claw-wait-signals "$pid" USR1 USR2 RTMIN || exit 1
case "${1:-toggle}" in
    show) kill -USR2 "$pid" ;;
    hide) kill -USR1 "$pid" ;;
    toggle) kill -s RTMIN "$pid" ;;
    *) exit 2 ;;
esac
} 9>"$runtime/claw-keyboard.launch.lock" || exit 1
