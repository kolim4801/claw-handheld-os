#!/bin/sh
export MOZ_ENABLE_WAYLAND=1
export MOZ_APP_REMOTINGNAME=${CLAW_BROWSER_APP_ID:-claw-browser}
expected_app_id=$(printf '%s' "$MOZ_APP_REMOTINGNAME" | tr '[:upper:]' '[:lower:]')
export GTK_THEME=Adwaita:dark
base=/opt/claw-sdl-launcher
profile=/home/claw/.local/share/claw-sdl/browser-profile
runtime=${XDG_RUNTIME_DIR:-/run/user/1000}/claw-browser
home_page=file://$(printf '%s\n' "$runtime/home.html" | sed 's/%/%25/g; s/#/%23/g; s/?/%3F/g; s/ /%20/g') || exit 1
start_page=$home_page
external=0
case ${1:-} in
    --site|--recent)
        route=${1#--}
        case ${2:-} in
            [0-5]) start_page="$start_page#$route=$2"; [ "$route" != site ] || external=1 ;;
            -1) [ "$route" = recent ] || exit 2; start_page="$start_page#recent" ;;
            *) exit 2 ;;
        esac ;;
    --address) start_page="$start_page#address" ;;
    -*) printf 'Invalid browser destination: %s\n' "$1" >&2; exit 2 ;;
    "") ;;
    *) external=1; start_page=$1 ;;
esac
install -d -m 0700 "$runtime" || exit 1
log_dir=${XDG_RUNTIME_DIR:-$HOME/.cache}
mkdir -p -m 0700 "$log_dir" || exit 1
firefox_log=$log_dir/claw-firefox.log
exec 9>"$runtime/history.lock" || exit 1
flock -n 9 || exit 1
install -m 0600 "$base/integration/browser-home-runtime.html" "$runtime/home.html" || exit 1
install -m 0600 "$base/assets/icons/browser.png" "$runtime/browser.png" || exit 1
history_script=$base/integration/browser-history.py
history_file=$runtime/history.pid
is_history() {
    tr '\0' '\n' 2>/dev/null < "/proc/$1/cmdline" |
        awk -v script="$history_script" -v output="$runtime/history-data.js" '
            NR == 2 { script_ok = ($0 == script) }
            NR == 4 { output_ok = ($0 == output) }
            END { exit !(script_ok && output_ok) }'
}
kill_history() {
    if [ "$#" -gt 0 ]; then
        history_target=$1
    else
        [ -f "$history_file" ] || return 0
        history_target=$(cat "$history_file") || return 1
    fi
    case "$history_target" in
        ''|0*|1|*[!0-9]*) ;;
        *)
            if is_history "$history_target"; then
                kill "$history_target" 2>/dev/null || :
                retries=40
                while is_history "$history_target"; do
                    [ "$retries" -gt 0 ] || return 1
                    sleep 0.05
                    retries=$((retries - 1))
                done
                if ! kill -0 "$history_target" 2>/dev/null; then
                    wait "$history_target" 2>/dev/null || :
                fi
            fi ;;
    esac
    rm -f "$history_file"
}
kill_history || exit 1
history_pid=
spawning=0
stop_requested=0
caption_pid=
browser_pid=
is_own_child() {
    awk -v parent="$$" '/^PPid:/ { child=($2 == parent) } END { exit !child }' \
        "/proc/$1/status" 2>/dev/null
}
cleanup() {
    trap '' TERM INT HUP
    if [ -n "$browser_pid" ] && is_own_child "$browser_pid" && kill -TERM "$browser_pid" 2>/dev/null; then
        retries=40
        while kill -0 "$browser_pid" 2>/dev/null && [ "$retries" -gt 0 ]; do
            sleep 0.05
            retries=$((retries - 1))
        done
        if [ "$retries" -eq 0 ] && is_own_child "$browser_pid"; then
            kill -KILL "$browser_pid" 2>/dev/null || :
        fi
        wait "$browser_pid" 2>/dev/null || :
        browser_pid=
    fi
    if [ -n "$caption_pid" ]; then
        if is_own_child "$caption_pid"; then
            kill "$caption_pid" 2>/dev/null || :
        fi
        wait "$caption_pid" 2>/dev/null || :
    fi
    if [ -n "$history_pid" ]; then
        if is_own_child "$history_pid"; then
            kill_history "$history_pid" || :
        fi
    fi
    rm -f "$history_file" "$runtime/history-data.js"
}
trap cleanup EXIT
trap 'stop_requested=1; [ "$spawning" -eq 1 ] || exit 1' TERM INT HUP
exec 8>"$history_file" || exit 1
rm -f "$runtime/history-data.js" || exit 1
spawning=1
python3 "$history_script" "$profile/places.sqlite" "$runtime/history-data.js" --parent-pid "$$" 8>&- 9>&- >/dev/null 2>&1 &
history_pid=$!
printf '%s\n' "$history_pid" >&8 || exit 1
exec 8>&-
spawning=0
[ "$stop_requested" -eq 0 ] || exit 1
# The watcher publishes its first complete export by atomic rename.
retries=100
while [ ! -f "$runtime/history-data.js" ]; do
    [ "$retries" -gt 0 ] && kill -0 "$history_pid" 2>/dev/null || break
    sleep 0.05 || break
    retries=$((retries - 1))
done
if [ -f "$firefox_log" ] && log_size=$(wc -c < "$firefox_log") && [ "$log_size" -gt 2097152 ]; then
    : > "$firefox_log"
fi
set --
if [ -x "$base/services/build/claw-bridge" ] && pidof claw-bridge >/dev/null 2>&1; then
    set -- --kiosk
else
    case $start_page in
        "$home_page"|"$home_page"#*) start_page="$home_page?nobridge=1${start_page#"$home_page"}" ;;
    esac
fi
spawning=1
firefox --no-remote --profile "$profile" "$@" -- \
    "$start_page" 9>&- >>"$firefox_log" 2>&1 &
browser_pid=$!
spawning=0
[ "$stop_requested" -eq 0 ] || exit 1
rm -f "${XDG_RUNTIME_DIR:-/run/user/1000}/claw-firefox-captions.disabled"
captions=$base/integration/speech/captions/claw-firefox-captions
if [ -x "$captions" ]; then
    spawning=1
    (
        captions_log=$log_dir/claw-firefox-captions.log
        if [ -f "$captions_log" ] && log_size=$(wc -c < "$captions_log") && [ "$log_size" -gt 2097152 ]; then
            : > "$captions_log"
        fi
        controller_pid=
        spawning=0
        trap 'stop_requested=1; [ "$spawning" -eq 1 ] || exit 0' TERM INT HUP
        trap '
            if [ -n "$controller_pid" ]; then
                kill "$controller_pid" 2>/dev/null || :
                wait "$controller_pid" 2>/dev/null || :
            fi
        ' EXIT
        while kill -0 "$browser_pid" 2>/dev/null; do
            spawning=1
            "$captions" "$browser_pid" "$MOZ_APP_REMOTINGNAME" >>"$captions_log" 2>&1 &
            controller_pid=$!
            spawning=0
            [ "$stop_requested" -eq 0 ] || exit 0
            wait "$controller_pid"
            controller_pid=
            kill -0 "$browser_pid" 2>/dev/null || break
            sleep 1
        done
    ) 9>&- &
    caption_pid=$!
    spawning=0
    [ "$stop_requested" -eq 0 ] || exit 1
fi
attempt=0
while kill -0 "$browser_pid" 2>/dev/null; do
    browser_app_id=$(wlrctl toplevel list | awk -F ': ' -v app="$expected_app_id" -v external="$external" '
        tolower($1) == app && (external || $2 ~ /^Browser Home/) { print $1; exit }')
    if [ -n "$browser_app_id" ] && wlrctl toplevel focus "app_id:$browser_app_id"; then
        /home/claw/.local/bin/claw-keyboard hide >/dev/null 2>&1
        if [ -n "${CLAW_LAUNCHER_PID:-}" ] && kill -0 "$browser_pid" 2>/dev/null; then
            kill -USR1 "$CLAW_LAUNCHER_PID" 2>/dev/null
        fi
        break
    fi
    if [ "$attempt" -lt 300 ]; then
        attempt=$((attempt + 1))
        sleep 0.05
    else
        sleep 0.5
    fi
done
wait "$browser_pid"
browser_pid= status=$?
exit "$status"
