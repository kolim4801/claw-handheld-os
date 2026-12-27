#!/bin/sh
set -eu

if [ "$#" -ne 2 ]; then
    echo "Usage: $0 private-disk-image staging-files" >&2
    exit 2
fi
image=$(realpath "$1")
kit=$(realpath "$2")
base=/var/lib/claw-system
case "$image" in /var/lib/claw-graphics/buildroot-nvme.*/claw-desktop-usb.img) ;; *) exit 2 ;; esac
test "$(stat -c '%a %u:%g' "$base")" = '700 0:0'
test "$(stat -c '%a %u %h' "$image")" = '600 0 1'
test ! -e "$base/system"
test ! -L "$base/system"
umask 077

temp=$(mktemp -d "$base/.system.XXXXXXXX")
source=$(mktemp -d "$base/.read-image.XXXXXXXX")
loop=
mounted=0
complete=0
trap 'if [ "$mounted" = 1 ]; then umount "$source"; fi; if [ -n "$loop" ]; then losetup -d "$loop"; fi; rmdir "$source"; if [ "$complete" = 0 ]; then rm -r "$temp"; fi' EXIT
(cd "$(dirname "$image")" && sha256sum -c "$(basename "$image").sha256")
geometry=$(sfdisk --json "$image" | python3 -c '
import json,sys
t=json.load(sys.stdin)["partitiontable"]
efi,p=t["partitions"]
assert t["label"]=="gpt" and p["type"].lower()=="0fc63daf-8483-4772-8e79-3d69d8477de4"
s=t["sectorsize"]
print(p["start"]*s,p["size"]*s)')
set -- $geometry
loop=$(losetup --read-only --show -f --offset "$1" --sizelimit "$2" "$image")
test "$(blockdev --getro "$loop")" = 1
mount -t ext4 -o ro,noload,nodev,nosuid "$loop" "$source"
mounted=1
rsync -aHAXSx --numeric-ids -- "$source/" "$temp/"
test "$(stat -c '%a %u:%g' "$temp")" = '755 0:0'
rsync -a --chown=root:root -- "$kit/board/claw/overlay/" "$temp/"
install -m 0755 "$kit/claw-launch-with-stock-apps" "$temp/opt/claw-sdl-launcher/services/build/claw-launch"
install -m 0755 /usr/bin/chpst "$temp/usr/bin/chpst"
sed -i 's@^::sysinit:/etc/init.d/rcS$@::sysinit:/usr/libexec/claw-rc-start@' "$temp/etc/inittab"
sed -i 's@^/dev/root\([[:space:]]\+/[[:space:]]\+\)ext2@/dev/root\1ext4@' "$temp/etc/fstab"

# Retain all already-saved WLAN profiles. The tested active copy takes precedence
# over the original file with the same NetworkManager UUID.
python3 - "$temp" <<'PY'
from pathlib import Path
import configparser
import shutil
import sys

dst = Path(sys.argv[1]) / "etc/NetworkManager/system-connections"
src = Path("/etc/NetworkManager/system-connections")

def uuid(file):
    parser = configparser.ConfigParser(interpolation=None)
    parser.read(file)
    return parser.get("connection", "uuid")

known = {uuid(f) for f in dst.glob("*.nmconnection")}
for file in sorted(src.glob("*.nmconnection")):
    identity = uuid(file)
    if identity in known:
        continue
    target = dst / file.name
    if target.exists():
        raise RuntimeError("A distinct saved WLAN profile has a colliding filename")
    shutil.copyfile(file, target)
    target.chmod(0o600)
    known.add(identity)
print(f"Preserved {len(known)} distinct saved WLAN profiles.")
PY
if [ -d /var/lib/bluetooth ]; then
  install -d -m 0700 "$temp/var/lib/bluetooth"
  rsync -aHAX --numeric-ids /var/lib/bluetooth/ "$temp/var/lib/bluetooth/"
fi

test -x "$temp/sbin/init"
test -x "$temp/usr/libexec/claw-rc-start"
test -x "$temp/etc/init.d/S65claw-apps"
test -x "$temp/etc/init.d/S91claw-home"
test -s "$temp/root/.ssh/authorized_keys"
test "$(readlink "$temp/etc/resolv.conf")" = ../run/NetworkManager/resolv.conf
grep -Fxq '::sysinit:/usr/libexec/claw-rc-start' "$temp/etc/inittab"
mv -T -- "$temp" "$base/system"
sync -f "$base/system"
complete=1
printf '%s\n' 'Permanent Buildroot root directory prepared on the existing ext4 filesystem.'
