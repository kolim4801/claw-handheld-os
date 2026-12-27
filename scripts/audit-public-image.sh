#!/bin/sh
# Release hygiene check for known public-image indicators on a Buildroot Claw Handheld OS rootfs.
# Checks known Buildroot startup files, accounts, state directories, and text credential indicators;
# it is not a general-purpose static analyzer for arbitrary scripts or binary formats.
set -eu
[ "$#" -eq 1 ] && [ -d "$1" ] || exit 2
LC_ALL=C; export LC_ALL
nl='
'; case "$1" in *"$nl"*) exit 2 ;; esac
case "$1" in /*) arg=$1 ;; *) arg=./$1 ;; esac
ROOT=$(CDPATH= cd -P -- "$arg" && pwd -P && printf x); ROOT=${ROOT%x}; ROOT=${ROOT%$nl}
# Decode backslashes last so literal octal-looking names stay literal.
LC_ALL=C TARGET_ROOT="${ROOT%/}" awk '
    NF < 6 { exit 1 }
    {
        path = $5
        gsub(/\\040/, " ", path)
        gsub(/\\011/, "\t", path)
        gsub(/\\012/, "\n", path)
        gsub(/\\134/, "\\", path)
        if (index(path, ENVIRON["TARGET_ROOT"] "/") == 1) exit 1
    }
    END { if (!NR) exit 1 }
' /proc/self/mountinfo || {
    echo "Cannot verify target is free of nested mounts" >&2
    exit 1
}
bad() { echo 'Public image audit failed.' >&2; exit 1; }
check_no_symlink_parents() (
    cur=$1; IFS=/; set -f
    for part in $2; do cur=$cur/$part; [ ! -L "$cur" ] || exit 1; done
)
for p in etc home root var var/lib usr usr/lib opt; do check_no_symlink_parents "$ROOT" "$p" || bad; done
if [ -L "$ROOT/var/spool" ]; then
    [ "$(readlink -- "$ROOT/var/spool")" = "../tmp" ] || bad
    check_no_symlink_parents "$ROOT" tmp || bad
elif [ -e "$ROOT/var/spool" ]; then
    [ -d "$ROOT/var/spool" ] || bad
fi
for p in "$ROOT/etc"/cron* "$ROOT/var/spool"/cron* "$ROOT/tmp"/cron* "$ROOT/etc"/wpa_supplicant*.conf "$ROOT/etc"/hostapd*.conf; do
    [ ! -e "$p" ] && [ ! -L "$p" ] || bad
done
[ -d "$ROOT/home" ] && [ ! -L "$ROOT/home" ] || bad
[ -d "$ROOT/home/claw" ] && [ ! -L "$ROOT/home/claw" ] || bad
for p in "$ROOT/home"/* "$ROOT/home"/.[!.]* "$ROOT/home"/..?*; do
    [ -e "$p" ] || [ -L "$p" ] || continue
    [ "${p##*/}" = claw ] && [ -d "$p" ] && [ ! -L "$p" ] || bad
done
for f in passwd shadow group; do [ ! -L "$ROOT/etc/$f" ] && [ -f "$ROOT/etc/$f" ] || bad; done
awk -F: 'FILENAME==ARGV[1] { if ($2 !~ /^(x|\*|!|!!|!\*)$/ || $3 !~ /^[0-9]+$/ || ++u[$3+0] > 1 || ++n[$1] > 1) exit 1; if ($3+0==0 && $1!="root") exit 1; if ($3+0>=1000 && $1!="claw" && !($1=="nobody" && $3+0==65534)) exit 1; if ($1=="claw") { if ($6!="/home/claw") exit 1; c++ } else if ($6 ~ /^\/home\//) exit 1; users[$1]=1; next } !($1 in users) || $2 !~ /^(\*|!|!!|!\*)$/ { exit 1 } END { if (c!=1) exit 1 }' "$ROOT/etc/passwd" "$ROOT/etc/shadow" || bad
awk -F: '$2 !~ /^(|x|\*|!|!!|!\*)$/ { exit 1 }' "$ROOT/etc/group" || bad
if [ -e "$ROOT/etc/gshadow" ] || [ -L "$ROOT/etc/gshadow" ]; then
    [ ! -L "$ROOT/etc/gshadow" ] && [ -f "$ROOT/etc/gshadow" ] || bad
    awk -F: '$2 !~ /^(|x|\*|!|!!|!\*)$/ { exit 1 }' "$ROOT/etc/gshadow" || bad
fi
OVERLAY=$(CDPATH= cd -P -- "$(dirname "$0")/../board/claw/overlay" && pwd -P && printf x); OVERLAY=${OVERLAY%x}; OVERLAY=${OVERLAY%$nl}
[ -d "$OVERLAY" ] || { echo "Cannot locate repository overlay directory" >&2; exit 1; }
verify_overlay_file() {
    [ ! -L "$ROOT/$1" ] && [ -f "$ROOT/$1" ] && [ -f "$OVERLAY/$1" ] && cmp -s "$ROOT/$1" "$OVERLAY/$1" || bad
}
check_stock_init_script() {
    [ ! -L "$1" ] && [ -f "$1" ] || bad
    rc=0
    grep -aEi -e '(^|[^[:alnum:]_-])(ssh|sshd|dropbear|dropbearmulti|crond|autossh|cloudflared)([^[:alnum:]_-]|$)' -- "$1" >/dev/null 2>&1 || rc=$?
    [ "$rc" -eq 1 ] || bad
}
[ -d "$ROOT/etc/init.d" ] && [ ! -L "$ROOT/etc/init.d" ] || bad
for f in "$ROOT/etc/init.d"/* "$ROOT/etc/init.d"/.[!.]* "$ROOT/etc/init.d"/..?*; do
    [ -e "$f" ] || [ -L "$f" ] || continue
    [ ! -L "$f" ] && [ -f "$f" ] || bad
    name=${f##*/}
    case "$name" in
        rcS|S15claw-power-tune|S25claw-game-gate|S65claw-apps|S75claw-home-data|S90claw-session|S91claw-home|S92claw-idle-power|S93claw-miracast-panel)
            verify_overlay_file "etc/init.d/$name"
            ;;
        rcK|S01seedrng|S01syslogd|S02klogd|S02sysctl|S10udevd|S11modules|S30dbus-daemon|S40bluetoothd|S40network|S45NetworkManager|S70seatd)
            check_stock_init_script "$f"
            ;;
        *) bad ;;
    esac
done
check_no_symlink_parents "$ROOT" etc/default || bad
if [ -e "$ROOT/etc/default" ] || [ -L "$ROOT/etc/default" ]; then
    [ -d "$ROOT/etc/default" ] && [ ! -L "$ROOT/etc/default" ] || bad
    for f in "$ROOT/etc/default"/* "$ROOT/etc/default"/.[!.]* "$ROOT/etc/default"/..?*; do
        [ -e "$f" ] || [ -L "$f" ] || continue
        verify_overlay_file "etc/default/${f##*/}"
    done
fi
check_no_symlink_parents "$ROOT" usr/libexec || bad
if [ -e "$ROOT/usr/libexec" ] || [ -L "$ROOT/usr/libexec" ]; then
    [ -d "$ROOT/usr/libexec" ] && [ ! -L "$ROOT/usr/libexec" ] || bad
    for f in "$ROOT/usr/libexec"/claw-*; do
        [ -e "$f" ] || [ -L "$f" ] || continue
        verify_overlay_file "usr/libexec/${f##*/}"
    done
fi
check_no_symlink_parents "$ROOT" opt/claw-sdl-launcher/integration || bad
if [ -e "$ROOT/opt/claw-sdl-launcher/integration" ] || [ -L "$ROOT/opt/claw-sdl-launcher/integration" ]; then
    [ -d "$ROOT/opt/claw-sdl-launcher/integration" ] && [ ! -L "$ROOT/opt/claw-sdl-launcher/integration" ] || bad
    for f in "$ROOT/opt/claw-sdl-launcher/integration"/* "$ROOT/opt/claw-sdl-launcher/integration"/.[!.]* "$ROOT/opt/claw-sdl-launcher/integration"/..?*; do
        [ -e "$f" ] || [ -L "$f" ] || continue
        name=${f##*/}
        if [ "$name" = speech ] && [ -d "$f" ] && [ ! -L "$f" ]; then
            continue
        fi
        verify_overlay_file "opt/claw-sdl-launcher/integration/$name"
    done
fi
f=$ROOT/etc/fstab
if [ -e "$f" ] || [ -L "$f" ]; then
    [ ! -L "$f" ] && [ -f "$f" ] || bad
    awk '/^[[:space:]]*($|#)/ { next } $3 !~ /^(ext[234]|vfat|proc|devpts|tmpfs|sysfs|swap|devtmpfs|efivarfs)$/ || $4 ~ /(^|,)(password|pass|username|user|credentials)=/ || $4 ~ /(^|,)(r?bind|move)(,|$)/ { exit 1 }' "$f" || bad
fi
for p in "$ROOT"/etc/rc*.d; do [ ! -e "$p" ] && [ ! -L "$p" ] || bad; done
[ ! -L "$ROOT/etc/inittab" ] && [ -f "$ROOT/etc/inittab" ] || bad
hooks=$(awk -F: '
BEGIN {
    allowed["::sysinit:/bin/mount -t proc proc /proc"] = 1
    allowed["::sysinit:/bin/mount -o remount,rw /"] = 1
    allowed["::sysinit:/bin/mount -o remount,rw,noatime /"] = 1
    allowed["::sysinit:/bin/mount -o remount,rw,noatime,commit=60 /"] = 1
    allowed["::sysinit:/bin/mkdir -p /dev/pts /dev/shm"] = 1
    allowed["::sysinit:/bin/mount -a"] = 1
    allowed["::sysinit:/bin/mkdir -p /run/lock/subsys"] = 1
    allowed["::sysinit:/sbin/swapon -a"] = 1
    allowed["null::sysinit:/bin/ln -sf /proc/self/fd /dev/fd"] = 1
    allowed["null::sysinit:/bin/ln -sf /proc/self/fd/0 /dev/stdin"] = 1
    allowed["null::sysinit:/bin/ln -sf /proc/self/fd/1 /dev/stdout"] = 1
    allowed["null::sysinit:/bin/ln -sf /proc/self/fd/2 /dev/stderr"] = 1
    allowed["::sysinit:/bin/hostname -F /etc/hostname"] = 1
    allowed["::sysinit:/usr/libexec/claw-rc-start"] = 1
    allowed["::sysinit:/etc/init.d/rcS"] = 1
    allowed["::ctrlaltdel:/sbin/reboot"] = 1
    allowed["::shutdown:/etc/init.d/rcK"] = 1
    allowed["::shutdown:/sbin/swapoff -a"] = 1
    allowed["::shutdown:/bin/umount -a -r"] = 1
}
/^[[:space:]]*($|#)/ { next }
!($0 in allowed) { exit 1 }
$0 == "::sysinit:/usr/libexec/claw-rc-start" || $0 == "::sysinit:/etc/init.d/rcS" { boot = 1; print $4 }
$0 == "::shutdown:/etc/init.d/rcK" { print $4 }
END { if (!boot) exit 1 }
' "$ROOT/etc/inittab") || bad
for h in $hooks; do
    [ ! -L "$ROOT$h" ] && [ -f "$ROOT$h" ] && [ -x "$ROOT$h" ] || bad
done
check_no_symlink_parents "$ROOT" "etc/network" || bad
if [ -e "$ROOT/etc/network/interfaces" ] || [ -L "$ROOT/etc/network/interfaces" ]; then
    f=$ROOT/etc/network/interfaces; [ ! -L "$f" ] && [ -f "$f" ] || bad
    awk '!/^[[:space:]]*($|#)/ && $0 !~ /^[[:space:]]*(auto lo|iface lo inet loopback)[[:space:]]*$/ { exit 1 }' "$f" || bad
fi
check_no_symlink_parents "$ROOT" "etc/ssh" || bad
if [ -e "$ROOT/etc/ssh/ssh_config" ] || [ -L "$ROOT/etc/ssh/ssh_config" ]; then
    f=$ROOT/etc/ssh/ssh_config; [ ! -L "$f" ] && [ -f "$f" ] || bad
    awk '!/^[[:space:]]*($|#)/ { exit 1 }' "$f" || bad
fi
hit=$(find -P "$ROOT" -xdev \( -type f -o -type d -o -type l \) \( -name sshd -o -name dropbear -o -name dropbearmulti -o -name crond -o -name autossh -o -name cloudflared -o -name .cloudflared -o -name sftp-server -o -name .ssh -o \
    -name .netrc -o -name .git-credentials -o -name .gnupg -o -name .aws -o \
    -name .history -o -name '.*_history' -o -name .npmrc -o -name .pypirc -o \
    -name .codex -o -name .claude -o -name .gemini -o -path '*/.docker/config.json' -o \
    -path '*/.config/gh' -o -path '*/.config/codex' -o -path '*/.config/claude' -o \
    -name 'authorized_keys*' -o -name 'ssh_host_*' -o -name 'dropbear_*_host_key' -o -name 'id_rsa*' -o -name 'id_dsa*' -o -name 'id_ecdsa*' -o -name 'id_ed25519*' -o -name 'id_dropbear*' -o -name 'known_hosts*' -o -name '*.ppk' -o -name '*.p12' -o -name '*.pfx' -o -name '*.ovpn' -o -name '*.nmconnection' -o -name '*.psk' -o -name '*.open' -o -name '*.8021x' -o -name '*.netdev' -o -name pap-secrets -o -name chap-secrets -o -name shadow- -o -name gshadow- -o -name passwd- -o -name group- -o -name opasswd -o -name opasswd.old -o -name 'claw-aio*' -o -name 'claw-tunnel*' -o -name 'reverse-ssh*' -o -name 'reverse-tunnel*' \) -print -quit) || bad
[ -z "$hit" ] || bad
for d in etc/NetworkManager/system-connections usr/lib/NetworkManager/system-connections var/lib/NetworkManager var/lib/iwd etc/hostapd etc/wpa_supplicant var/lib/bluetooth var/lib/connman etc/wireguard etc/openvpn var/lib/tailscale etc/ssl/private etc/ppp etc/network/interfaces.d etc/ssh/ssh_config.d; do
    check_no_symlink_parents "$ROOT" "$d" || bad
    [ -e "$ROOT/$d" ] || continue
    [ -d "$ROOT/$d" ] && [ ! -L "$ROOT/$d" ] || bad
    hit=$(find -P "$ROOT/$d" -xdev -mindepth 1 -print -quit) || bad
    [ -z "$hit" ] || bad
done
for d in etc/NetworkManager/dispatcher.d usr/lib/NetworkManager/dispatcher.d; do
    check_no_symlink_parents "$ROOT" "$d" || bad
    [ -e "$ROOT/$d" ] || continue
    hit=$(find -P "$ROOT/$d" -xdev ! -type d -print -quit) || bad
    [ -z "$hit" ] || bad
done
pem='-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----'
pem_check='{
    n = split($0, lines, /\\r\\n|\\r|\\n|\r/)
    for (i = 1; i <= n; i++) {
        s = lines[i]
        if (match(s, marker)) { s = substr(s, RSTART + RLENGTH); active = 1; chars = 0 }
        if (!active || s ~ /^[[:space:]]*(Proc-Type:|DEK-Info:)/) continue
        gsub(/[[:space:]]/, "", s)
        sub(/^["\047+]+/, "", s)
        sub(/["\047,;}]+$/, "", s)
        if (match(s, /^[A-Za-z0-9+\/]+/)) chars += RLENGTH
        if (chars >= 16) exit 1
        if (s ~ /[^A-Za-z0-9+\/]/) active = 0
    }
}'
indicator='PuTTY-User-Key-File-|-----BEGIN OpenVPN Static key V1-----|-----BEGIN OpenVPN tls-crypt-v2|"?TunnelSecret"?[[:space:]]*[:=]|reverse-ssh|reverse-tunnel|<(auth-user-pass|secret|tls-crypt(-v2)?|tls-auth)>'
creds='^[[:space:]]*((network|cred)[[:space:]]*=[[:space:]]*\{|(Passphrase|PreSharedKey|PrivateKey|PresharedKey|PrivateKeyFile|PresharedKeyFile|wpa_passphrase|wpa_psk|wpa_psk_file|sae_password|sae_password_file|auth_server_shared_secret|acct_server_shared_secret|radius_auth_server_shared_secret)[[:space:]]*=[[:space:]]*[^[:space:]]+|([^[:space:]#][^#]*)?"?(CLOUDFLARE_)?TUNNEL_TOKEN"?[[:space:]]*[:=][[:space:]]*[^[:space:]]+|auth-user-pass[[:space:]]+[^[:space:]]+|\[LinkKey\]|\[LongTermKey\])'
config_creds="$creds|^[[:space:]]*psk[[:space:]]*=[[:space:]]*[^[:space:]]+"
find -P "$ROOT" -xdev -type f -exec sh -c '
    ind=$1; creds=$2; config_creds=$3; root=$4; etc=$5; pem=$6; pem_check=$7; shift 7
    for f do
        rc=0; grep -aE -e "$pem" -- "$f" >/dev/null || rc=$?
        case "$rc" in
            0) awk -v marker="$pem" "$pem_check" "$f" || exit 1 ;;
            1) ;;
            *) exit 1 ;;
        esac
        case "$f" in
            "$root"/usr/bin/*|"$root"/usr/sbin/*|"$root"/usr/lib/*|"$root"/lib/*)
                if [ "$(dd if="$f" bs=4 count=1 2>/dev/null | od -An -tx1 | tr -d " \n")" = "7f454c46" ]; then
                    continue
                fi
                ;;
        esac
        rc=0; grep -aEi -e "$ind" -- "$f" >/dev/null 2>&1 || rc=$?; [ "$rc" -eq 1 ] || exit 1
        case "$f" in
            "$etc"/*|*.conf|*.cfg|*.ini|*.config|*.nmconnection) pat=$config_creds ;;
            *) pat=$creds ;;
        esac
        rc=0; grep -aEi -e "$pat" -- "$f" >/dev/null || rc=$?; [ "$rc" -eq 1 ] || exit 1
    done
    exit 0
' sh "$indicator" "$creds" "$config_creds" "$ROOT" "$ROOT/etc" "$pem" "$pem_check" {} + || bad
if [ -n "${CLAW_AUDIT_BLOCKLIST:-}" ]; then
    find -P "$ROOT" -xdev -type f -exec sh -c 'pat=$1; shift; rc=0; grep -aEi -e "$pat" -- "$@" >/dev/null 2>&1 || rc=$?; [ "$rc" -eq 1 ] || exit 1; exit 0' sh "$CLAW_AUDIT_BLOCKLIST" {} + || bad
fi
echo 'No configured public-image indicators found.'
