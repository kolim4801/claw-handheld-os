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
work=$(mktemp -d "$(dirname -- "$output")/.claw-nvme.XXXXXXXX")
stage="$work/disk"
esp="$work/esp.fat"
cleanup() {
    status=$?
    trap "" HUP INT TERM
    # The private mount namespace has exited. Recover loops if --show was interrupted.
    if [ -n "${esp:-}" ] && [ -e "$esp" ]; then
        devices=$(losetup -n -O NAME -j "$esp") || status=1
        for device in $devices; do
            losetup -d "$device" || status=1
        done
    fi
    rm -rf -- "$work" || status=1
    exit "$status"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

rootfs_bytes=$(stat -Lc %s -- "$root")
if [ "$rootfs_bytes" -lt 1048576 ] || [ "$((rootfs_bytes % 512))" -ne 0 ]; then
    echo "Rootfs must be at least 1 MiB and a multiple of 512 bytes" >&2
    exit 1
fi
dd if="$root" of="$work/superblock" bs=1024 skip=1 count=1 status=none
if [ "$(stat -c %s "$work/superblock")" -ne 1024 ]; then
    echo "Incomplete ext superblock: $root" >&2
    exit 1
fi
superblock_u32() {
    value=$(od -An --endian=little -tu4 -j "$1" -N4 "$work/superblock") || return 1
    printf '%s\n' "${value##* }"
}
magic=$(od -An -tx1 -j56 -N2 "$work/superblock" | tr -d '[:space:]')
if [ "$magic" != 53ef ]; then
    echo "Missing ext2/ext4 superblock magic: $root" >&2
    exit 1
fi
blocks_lo=$(superblock_u32 4)
log_block_size=$(superblock_u32 24)
incompat=$(superblock_u32 96)
blocks_hi=0
if [ "$((incompat & 0x80))" -ne 0 ]; then
    blocks_hi=$(superblock_u32 336)
fi
if [ "$log_block_size" -gt 6 ]; then
    echo "Invalid ext log block size: $log_block_size" >&2
    exit 1
fi
block_size=$((1024 << log_block_size))
# Bound the high word before shifting, then the full count before multiplying.
max_blocks=$((rootfs_bytes / block_size))
if [ "$blocks_hi" -gt "$((max_blocks >> 32))" ]; then
    echo "Ext block count exceeds rootfs image capacity: $root" >&2
    exit 1
fi
blocks=$((blocks_lo | (blocks_hi << 32)))
if [ "$blocks" -eq 0 ] || [ "$blocks" -gt "$max_blocks" ]; then
    echo "Invalid ext block count: $blocks (image holds $max_blocks blocks)" >&2
    exit 1
fi
fs_bytes=$((blocks * block_size))
root_mib=$(((rootfs_bytes - 1) / 1048576 + 1))
root_sectors=$((root_mib * 2048))
root_uuid=$(cat /proc/sys/kernel/random/uuid)
esp_start=2048
esp_sectors=131072
root_start=$((esp_start + esp_sectors))
disk_sectors=$((root_start + root_sectors + 2048))

"$here/make-uki.sh" "$2" "$3" "$4" \
    "root=PARTUUID=$root_uuid rootfstype=ext4 rootwait rw ${6:-quiet}" "$work/BOOTX64.EFI"

truncate -s "$((esp_sectors * 512))" "$esp"
mkfs.fat -F 32 -n CLAWEFI "$esp" >/dev/null
mkdir "$work/mount"
unshare --mount --propagation private sh -eu -c '
    mnt=$1/mount
    loop=
    cleanup_esp() {
        trap "" HUP INT TERM
        status=0
        if mountpoint -q "$mnt"; then umount "$mnt" || status=1; fi
        if [ -n "$loop" ]; then losetup -d "$loop" || status=1; fi
        return "$status"
    }
    trap cleanup_esp EXIT
    trap "exit 1" HUP INT TERM
    loop=$(losetup --find --show "$1/esp.fat")
    mount -t vfat -o umask=077,nodev,nosuid,noexec "$loop" "$mnt"
    mkdir -p "$1/mount/EFI/BOOT"
    cp "$1/BOOTX64.EFI" "$1/mount/EFI/BOOT/BOOTX64.EFI"
    cmp "$1/BOOTX64.EFI" "$1/mount/EFI/BOOT/BOOTX64.EFI"
    trap "" HUP INT TERM
    trap - EXIT
    cleanup_esp
' sh "$work"

truncate -s "$((disk_sectors * 512))" "$stage"
sfdisk "$stage" >/dev/null <<EOF
label: gpt
sector-size: 512

start=$esp_start, size=$esp_sectors, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name="Claw EFI"
start=$root_start, size=$root_sectors, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, uuid=$root_uuid, name="Claw Buildroot"
EOF
LC_ALL=C sfdisk --list --output Start,Sectors "$stage" > "$work/partitions"
awk 'NF == 2 && $1 ~ /^[0-9]+$/ && $2 ~ /^[0-9]+$/ && ++row == 2 { print $1, $2 }' \
    "$work/partitions" > "$work/root-partition"
read -r actual_start actual_sectors < "$work/root-partition"
if [ "$actual_start" -ne "$root_start" ] || [ "$((actual_start * 512 % 1048576))" -ne 0 ]; then
    echo "Unexpected root partition start or missing 1 MiB alignment" >&2
    exit 1
fi
root_part_bytes=$((actual_sectors * 512))
if [ "$fs_bytes" -gt "$rootfs_bytes" ] || [ "$fs_bytes" -gt "$root_part_bytes" ]; then
    echo "Ext filesystem ($fs_bytes bytes) exceeds image or partition capacity" >&2
    exit 1
fi
current_bytes=$(stat -Lc %s -- "$root")
if [ "$current_bytes" -ne "$rootfs_bytes" ] || [ "$root_part_bytes" -lt "$rootfs_bytes" ]; then
    echo "Invalid rootfs size ($rootfs_bytes bytes) for partition ($root_part_bytes bytes)" >&2
    exit 1
fi
dd if="$esp" of="$stage" bs=1M seek=1 conv=notrunc,sparse status=none
# GNU dd can succeed at early EOF. Check its byte count against the original size.
if ! LC_ALL=C dd if="$root" of="$stage" bs=1M seek="$((actual_start / 2048))" \
    iflag=fullblock count="${rootfs_bytes}B" conv=notrunc,sparse 2>"$work/dd.log"; then
    cat "$work/dd.log" >&2
    exit 1
fi
copied=$(awk '$2 == "bytes" { print $1 }' "$work/dd.log")
if [ "$copied" != "$rootfs_bytes" ]; then
    echo "Rootfs copy incomplete: expected $rootfs_bytes bytes, copied ${copied:-unknown}" >&2
    exit 1
fi
sfdisk --verify "$stage"
mv -nT -- "$stage" "$output"
if [ -e "$stage" ]; then
    echo "Output already exists: $output" >&2
    exit 1
fi
printf 'Created an NVMe disk image. Root PARTUUID %s\n' "$root_uuid"
