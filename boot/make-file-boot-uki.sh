#!/bin/sh
set -eu

usage() {
    printf '%s\n' \
        "Usage: $0 stub.efi kernel microcode.cpio module-dir static-busybox carrier-fs-uuid image-path inner-gpt output.efi [extra-kernel-args]" \
        "       $0 --directory-root stub.efi kernel microcode.cpio static-busybox carrier-fs-uuid rootdir output.efi [extra-kernel-args]" >&2
    exit 2
}

if [ "${1:-}" = --directory-root ]; then
    shift
    [ "$#" -ge 7 ] && [ "$#" -le 8 ] || usage
    stub=$1 kernel=$2 microcode=$3 busybox=$4 carrier_uuid=$5 path=$6 output=$7 extra=${8:-quiet}
    directory_root=1
else
    [ "$#" -ge 9 ] && [ "$#" -le 10 ] || usage
    stub=$1 kernel=$2 microcode=$3 modules=$4 busybox=$5 carrier_uuid=$6 path=$7 inner=$8 output=$9 extra=${10:-quiet}
    directory_root=0
fi
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
if [ -e "$output" ] || [ -L "$output" ]; then
    echo "Output already exists: $output" >&2
    exit 1
fi
printf '%s\n' "$carrier_uuid" | grep -Eiq '^[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}$'
case "$path" in /*) ;; *) exit 2 ;; esac
case "$path" in *[!a-zA-Z0-9/_.-]*|*/../*|*/..|*/) exit 2 ;; esac
"${READELF:-readelf}" -h "$busybox" | grep -q 'Machine:.*X86-64'
if "${READELF:-readelf}" -l "$busybox" | grep -q INTERP; then
    echo "The SSD image loader needs statically linked BusyBox" >&2
    exit 2
fi

if [ "$directory_root" = 1 ]; then
    root_args="claw.rootdir=$path"
else
    test -f "$inner"
    geometry=$(python3 - "$inner" <<'PY'
import json
from pathlib import Path
import subprocess
import sys

image = Path(sys.argv[1])
table = json.loads(subprocess.check_output(["sfdisk", "--json", image]))["partitiontable"]
partitions = table["partitions"]
if table["label"] != "gpt" or len(partitions) != 2:
    sys.exit("Expected one EFI and one Linux partition in the inner GPT image")
esp, root = partitions
if (esp["type"].lower() != "c12a7328-f81f-11d2-ba4b-00a0c93ec93b" or
        root["type"].lower() != "0fc63daf-8483-4772-8e79-3d69d8477de4"):
    sys.exit("Expected EFI and Linux filesystem partition types")
sector = table["sectorsize"]
offset = root["start"] * sector
size = root["size"] * sector
if offset <= 0 or size <= 2048 or offset + size > image.stat().st_size:
    sys.exit("The inner Linux partition exceeds the image")
with image.open("rb") as stream:
    stream.seek(offset + 0x438)  # ext4 superblock at 1024 bytes, magic at byte 56.
    if stream.read(2) != b"\x53\xef":
        sys.exit("The inner Linux partition does not contain ext4")
print(offset, size)
PY
)
    root_args="claw.image=$path claw.offset=${geometry% *} claw.size=${geometry#* }"
fi

umask 077
output_dir=$(CDPATH='' cd -- "$(dirname "$output")" && pwd)
work=$(mktemp -d "$output_dir/.claw-file-boot.XXXXXXXX")
trap 'rm -r -- "$work"' EXIT
trap 'exit 1' HUP INT TERM
initramfs=$work/initramfs
mkdir -p "$initramfs/bin" "$initramfs/lib" "$initramfs/dev" "$initramfs/proc" "$initramfs/sys" \
    "$initramfs/state" "$initramfs/newroot"
install -m 0755 "$here/file-boot-init" "$initramfs/init"
install -m 0755 "$busybox" "$initramfs/bin/busybox"
for applet in blockdev cat findfs insmod losetup mkdir mount realpath reboot sleep stat switch_root sync umount; do
    ln -s busybox "$initramfs/bin/$applet"
done
if [ "$directory_root" = 0 ]; then
    zstd -qdc "$modules/kernel/drivers/block/loop.ko.zst" > "$initramfs/lib/loop.ko"
    zstd -qdc "$modules/kernel/fs/overlayfs/overlay.ko.zst" > "$initramfs/lib/overlay.ko"
fi
(cd "$initramfs" && find . -print0 > "$work/initramfs.files")
(cd "$initramfs" && "${CPIO:-cpio}" --null --quiet -o -H newc --owner=0:0 < "$work/initramfs.files") \
    > "$work/initramfs.cpio"
gzip -n -9 "$work/initramfs.cpio"
cat "$microcode" "$work/initramfs.cpio.gz" > "$work/initrd"
"$here/make-uki.sh" "$stub" "$kernel" "$work/initrd" \
    "panic=5 claw.carrier=$carrier_uuid $root_args $extra" \
    "$output"
