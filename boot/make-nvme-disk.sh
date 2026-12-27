#!/bin/sh
set -eu

if [ "$#" -lt 5 ] || [ "$#" -gt 6 ]; then
    echo "Usage: $0 rootfs.ext4 stub.efi kernel microcode.cpio output.img [extra-kernel-args]" >&2
    exit 2
fi

root=$1
output=$5
test -f "$root"
if [ -e "$output" ] || [ -L "$output" ]; then
    echo "Output already exists: $output" >&2
    exit 1
fi
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
umask 077
work=$(mktemp -d "$(dirname "$output")/.claw-nvme.XXXXXXXX")
stage=$work/output.img
mnt=$work/mount
loop=
finished=0
cleanup() {
    status=$?
    trap - EXIT HUP INT TERM
    if mountpoint -q "$mnt" 2>/dev/null; then
        umount "$mnt" || status=1
    fi
    if [ -n "${loop:-}" ]; then
        losetup -d "$loop" || status=1
    fi
    rm -rf -- "$work"
    if [ "$finished" -ne 1 ]; then
        rm -f -- "$output"
    fi
    exit "$status"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

root_bytes=$(stat -c %s "$root")
test "$root_bytes" -gt 0 && test "$((root_bytes % 512))" -eq 0
root_sectors=$((root_bytes / 512))
root_bytes=$((root_sectors * 512))
root_uuid=$(python3 -c 'import uuid; print(uuid.uuid4())')
esp_start=2048
esp_sectors=131072
root_start=$((esp_start + esp_sectors))
root_partition_bytes=$((root_sectors * 512))
test "$((root_start * 512 % 1048576))" -eq 0 || {
    echo "Root partition start is not aligned to 1 MiB" >&2
    exit 1
}
if [ "$root_partition_bytes" -lt "$root_bytes" ]; then
    echo "Rootfs image ($root_bytes bytes) exceeds root partition ($root_partition_bytes bytes)" >&2
    exit 1
fi
disk_sectors=$((root_start + root_sectors + 2048))

"$here/make-uki.sh" "$2" "$3" "$4" \
    "root=PARTUUID=$root_uuid rootfstype=ext4 rootwait rw ${6:-quiet}" "$work/BOOTX64.EFI"

truncate -s "$((esp_sectors * 512))" "$work/esp.fat"
mkfs.fat -F 32 -n CLAWEFI "$work/esp.fat" >/dev/null
mkdir "$work/mount"
unshare --mount --propagation private sh -eu -c '
    mount -t vfat -o loop,umask=077,nodev,nosuid,noexec "$1/esp.fat" "$1/mount"
    trap '\''umount "$1/mount"'\'' EXIT
    mkdir -p "$1/mount/EFI/BOOT"
    cp "$1/BOOTX64.EFI" "$1/mount/EFI/BOOT/BOOTX64.EFI"
    cmp "$1/BOOTX64.EFI" "$1/mount/EFI/BOOT/BOOTX64.EFI"
    umount "$1/mount"
    trap - EXIT
' sh "$work"

truncate -s "$((disk_sectors * 512))" "$work/disk"
sfdisk "$work/disk" >/dev/null <<EOF
label: gpt
sector-size: 512

start=$esp_start, size=$esp_sectors, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name="Claw EFI"
start=$root_start, size=$root_sectors, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, uuid=$root_uuid, name="Claw Buildroot"
EOF
dd if="$work/esp.fat" of="$work/disk" bs=1M seek=1 conv=notrunc,sparse status=none
dd if="$root" of="$work/disk" bs=1M seek="$((root_start / 2048))" conv=notrunc,sparse status=none
sfdisk --verify "$work/disk"
cp -- "$work/disk" "$stage"
mv -- "$stage" "$output"
finished=1
printf 'Created an NVMe disk image. Root PARTUUID %s\n' "$root_uuid"
