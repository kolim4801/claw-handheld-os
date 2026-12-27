#!/bin/sh
# Run as the Claw desktop user in an isolated runtime directory.
set -eu

overlay=$(realpath "${1:-./claw-caption-overlay}")
[ -x "$overlay" ] || { printf '%s\n' "Missing executable: $overlay" >&2; exit 1; }
scratch=$(mktemp -d)
labwc_pid=
foot_pid=
overlay_pid=
cleanup() {
    exec 3>&-
    for pid in "$overlay_pid" "$foot_pid" "$labwc_pid"; do
        if [ -n "$pid" ]; then kill "$pid" 2>/dev/null || :; fi
    done
    wait || :
    if [ "${KEEP_CAPTION_FIXTURE:-0}" = 1 ]; then
        printf 'Saved fixture output: %s\n' "$scratch"
    else
        rm -rf "$scratch"
    fi
}
trap cleanup EXIT
mkdir -m 700 "$scratch/run" "$scratch/config"
cat > "$scratch/config/rc.xml" <<'XML'
<?xml version="1.0"?>
<labwc_config />
XML
export XDG_RUNTIME_DIR="$scratch/run"
export XDG_CONFIG_HOME="$scratch/config"
export WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1
labwc -C "$scratch/config" >"$scratch/labwc.log" 2>&1 &
labwc_pid=$!
unset WAYLAND_DISPLAY
for n in 1 2 3 4 5 6 7 8 9 10; do
    for socket in "$XDG_RUNTIME_DIR"/wayland-*; do
        if [ -S "$socket" ]; then WAYLAND_DISPLAY=${socket##*/}; break; fi
    done
    if [ -n "${WAYLAND_DISPLAY:-}" ]; then break; fi
    sleep .1
done
if [ -z "${WAYLAND_DISPLAY:-}" ]; then cat "$scratch/labwc.log" >&2; exit 1; fi
export WAYLAND_DISPLAY
fixture_size=${CAPTION_FIXTURE_SIZE:-1280x720}
wlr-randr --output HEADLESS-1 --custom-mode "$fixture_size@60Hz"
fixture_background=${CAPTION_FIXTURE_BACKGROUND:-303840}
foot -F -a claw-caption-fixture -o "colors-dark.background=$fixture_background" /bin/sh -c '
    stty -echo
    read -r line
    printf "%s\n" "$line" > "$1"
    exec sleep 15
' sh "$scratch/focus" >"$scratch/foot.log" 2>&1 &
foot_pid=$!
sleep .5
capture() {
    /usr/libexec/claw-app-runtime --game-shell -c "grim -t ppm '$scratch/$1.ppm'"
}
capture before
mkfifo "$scratch/captions"
WAYLAND_DEBUG=client "$overlay" <"$scratch/captions" 3>&- >"$scratch/overlay.log" 2>&1 &
overlay_pid=$!
exec 3>"$scratch/captions"
printf '%s\n' 'The Claw can show English captions over a fullscreen video. Long sentences wrap naturally and accented names such as André remain readable.' >&3
sleep .35
capture shown
wtype -s 150 -d 15 "underlay-still-focused" -k Return
sleep .15
test "$(cat "$scratch/focus")" = underlay-still-focused
printf '\n' >&3
sleep .25
capture cleared
printf '%s\r\n' 'Another caption appears after clearing.' >&3
sleep .25
capture restored
exec 3>&-
wait "$overlay_pid"
overlay_pid=
grep -q 'set_input_region(wl_region' "$scratch/overlay.log"
grep -q 'set_keyboard_interactivity(0)' "$scratch/overlay.log"
if grep -q 'wl_region.*\.add(' "$scratch/overlay.log"; then exit 1; fi
/usr/libexec/claw-app-runtime /usr/bin/python3 - "$scratch" "$fixture_size" <<'PY'
from pathlib import Path
import sys

def ppm(name):
    with (Path(sys.argv[1]) / (name + ".ppm")).open("rb") as file:
        assert file.readline().strip() == b"P6"
        width, height = map(int, file.readline().split())
        assert file.readline().strip() == b"255"
        return width, height, file.read()

width, height, before = ppm("before")
assert (width, height) == tuple(map(int, sys.argv[2].split("x")))
caption_start = width * (height * 3 // 4) * 3
assert before[caption_start:] == ppm("cleared")[2][caption_start:], "clearing did not restore the fullscreen underlay"
assert sum(before) > len(before), "fullscreen underlay failed to render"
for name in ("shown", "restored"):
    w, h, frame = ppm(name)
    assert (w, h) == (width, height)
    assert len(frame) == len(before)
    assert frame[w*40*3:caption_start] == before[w*40*3:caption_start], "caption changed pixels outside lower fourth"
    changed = sum(a != b for a,b in zip(frame[caption_start:], before[caption_start:]))
    assert changed > 1000, f"{name} did not render visibly"
    lo = frame[caption_start:]
    lower_before = before[caption_start:]
    # Every affected pixel should lie near the white glyphs, including its black
    # edge and subpixel antialiasing. A backdrop rectangle extends well beyond this mask.
    height_of_caption_area = h - h * 3 // 4
    near_glyph = bytearray(w * height_of_caption_area)
    white_rows = []
    for y in range(len(lo) // (w * 3)):
        rgb = lo[y * w * 3 : (y + 1) * w * 3]
        white = [x for x, pixel in enumerate(zip(rgb[::3], rgb[1::3], rgb[2::3])) if min(pixel) > 200]
        if len(white) > 25:
            white_rows.append(y)
        for x in white:
            left, right = max(0, x - 6), min(w, x + 7)
            for py in range(max(0, y - 6), min(height_of_caption_area, y + 7)):
                near_glyph[py*w + left:py*w + right] = b"\x01" * (right - left)
    assert len(white_rows) >= 10, "caption text failed to render"
    changed_away_from_glyphs = sum(
        1 for pos in range(len(near_glyph))
        if not near_glyph[pos] and lo[pos*3:pos*3+3] != lower_before[pos*3:pos*3+3]
    )
    assert changed_away_from_glyphs <= 20, f"{changed_away_from_glyphs} background pixels changed away from glyphs"
    assert sum(1 for r,g,b in zip(lo[::3],lo[1::3],lo[2::3]) if max(r,g,b) < 14) > 100, "black outline failed to render"
    if name == "shown":
        assert white_rows[-1] - white_rows[0] >= 34, "long caption did not wrap to two rows"
print(f"{width}×{height}: Outlined captions wrap over fullscreen and preserve the background around glyphs. Clearing, remapping and focus pass.")
PY
