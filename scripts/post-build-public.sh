#!/bin/sh
set -eu

root=${1:?Expected Buildroot target directory}
nl='
'; case "$1" in *"$nl"*) exit 2 ;; esac
[ -d "$root" ] || { echo "Invalid Buildroot target" >&2; exit 1; }
case "$1" in /*) arg=$1 ;; *) arg=./$1 ;; esac
root=$(CDPATH= cd -P -- "$arg" && pwd -P && printf x); root=${root%x}; root=${root%$nl}
root_id=$(stat -c '%d:%i' -- "$root")
host_id=$(stat -c '%d:%i' -- /)
[ "$root_id" != "$host_id" ] || { echo "Invalid Buildroot target" >&2; exit 1; }
root_dev=${root_id%:*}
# Decode backslashes last so literal octal-looking names stay literal.
LC_ALL=C TARGET_ROOT="$root" awk '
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

is_real_dir() (
    cur=$1; IFS=/; set -f
    for part in $2; do
        cur=$cur/$part
        [ ! -L "$cur" ] && [ -d "$cur" ] || exit 1
        [ "$(stat -c %d -- "$cur")" = "$root_dev" ] || exit 1
    done
)

remove_paths() (
    cd -P -- "$root" && LC_ALL=C find -P . -xdev -depth -regextype posix-extended \( "$@" \) -delete
)

startup_error() { echo "Expected plain startup files in real directories." >&2; exit 1; }
[ ! -L "$root/etc" ] && [ -d "$root/etc" ] || startup_error
[ ! -L "$root/etc/init.d" ] && [ -d "$root/etc/init.d" ] || startup_error
for file in "$root/etc/inittab" "$root/etc/init.d/rcS"; do
    [ ! -L "$file" ] && [ -f "$file" ] || startup_error
done
for dir in "$root/etc/init.d" "$root"/etc/rc*.d; do
    [ ! -L "$dir" ] || startup_error
    [ -d "$dir" ] || continue
    for file in "$dir"/S*; do
        [ ! -L "$file" ] || startup_error
        [ -e "$file" ] || continue
        [ -f "$file" ] || startup_error
    done
done

if is_real_dir "$root" home; then
    for dir in "$root"/home/* "$root"/home/.[!.]* "$root"/home/..?*; do
        [ -e "$dir" ] || [ -L "$dir" ] || continue
        [ "${dir##*/}" = claw ] && continue
        echo "Public build failed: unexpected entry under /home" >&2
        exit 1
    done
fi
if [ -L "$root/home" ] || [ -L "$root/home/claw" ]; then
    echo "Public build failed: unsafe home directory" >&2
    exit 1
fi

remove_paths \
    -path './etc/init.d/disabled' -o -path './etc/init.d/disabled/*' -o \
    -path './etc/cron*' -o -path './etc/cron*/*' -o \
    -path './var/spool/cron*' -o -path './var/spool/cron*/*' -o \
    -path './etc/dropbear' -o -path './etc/dropbear/*' -o \
    -path './etc/cloudflared' -o -path './etc/cloudflared/*' -o \
    -path './root/.ssh' -o -path './root/.ssh/*' -o \
    -path './root/.cloudflared' -o -path './root/.cloudflared/*' -o \
    \( -type d -regex '\./etc/rc[^/]*\.d' -empty \) -o \
    \( -type f -regex '\./etc/(init\.d|rc[^/]*\.d)/S[^/]*(ssh|dropbear|cron|tunnel|cloudflared)[^/]*' \) -o \
    \( \( -type f -o -type l \) \( -name sshd -o -name dropbear -o -name dropbearmulti -o \
        -name crond -o -name autossh -o -name cloudflared -o -name sftp-server \) \) -o \
    \( ! -type d \( \
        -regex '\./etc/(wpa_supplicant|hostapd)[^/]*\.conf' -o \
        -regex '\./(etc|usr/lib|lib)/systemd/network/[^/]+\.netdev' -o \
        -path './etc/.shadow-public.??????????' -o \
        -path './etc/security/opasswd' -o -path './etc/security/opasswd.old' -o \
        -path './etc/shadow-' -o -path './etc/gshadow-' -o -path './etc/passwd-' -o -path './etc/group-' -o \
        -regex '\./etc/ssh/ssh_host_[^/]*' -o -path './etc/ssh/sshd_config' \
    \) \)

for dir in etc/NetworkManager/system-connections usr/lib/NetworkManager/system-connections \
    var/lib/NetworkManager var/lib/iwd etc/hostapd etc/wpa_supplicant var/lib/bluetooth var/lib/connman \
    etc/wireguard etc/openvpn var/lib/tailscale etc/ssl/private etc/ppp etc/network/interfaces.d etc/ssh/ssh_config.d; do
    is_real_dir "$root" "$dir" || continue
    remove_paths -path "./$dir/*"
done
for dir in etc/NetworkManager/dispatcher.d usr/lib/NetworkManager/dispatcher.d; do
    is_real_dir "$root" "$dir" || continue
    remove_paths -path "./$dir/*" ! -type d
done

if is_real_dir "$root" etc && [ ! -L "$root/etc/shadow" ] && [ -f "$root/etc/shadow" ]; then
    (
        umask 077
        cd -P -- "$root/etc"
        tmp=$(mktemp .shadow-public.XXXXXXXXXX)
        trap 'find -P . -xdev -depth -maxdepth 1 -name "$tmp" -delete' EXIT
        trap 'exit 1' HUP INT TERM
        sed -E 's/^([^:]+)::/\1:*:/' shadow > "$tmp"
        chmod 0600 -- "$tmp"
        mv -f -- "$tmp" "$root/etc/shadow"
        trap - EXIT
    )
fi
mkdir -p -- "$root/home/claw"
remove_paths \
    -regex '\./(root|home/claw)/(.*/)?\.(netrc|git-credentials|gnupg|history|[^/]*_history|aws|npmrc|pypirc|codex|claude|gemini)(/.*)?' -o \
    -regex '\./(root|home/claw)/(.*/)?\.(docker/config\.json|config/(gh|codex|claude))(/.*)?' -o \
    -path './home/claw/.ssh' -o -path './home/claw/.ssh/*' -o \
    -path './home/claw/.cloudflared' -o -path './home/claw/.cloudflared/*'

exec "$(dirname "$0")/audit-public-image.sh" "$root"
