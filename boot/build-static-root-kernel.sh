#!/bin/sh
set -eu

if [ "$#" -ne 3 ] && ! { [ "$#" -eq 4 ] && [ "$4" = --usb-root ]; }; then
    echo "Usage: [CLAW_MICROCODE=path] $0 kernel-source stock-config build-directory [--usb-root]" >&2
    exit 2
fi
for tool in realpath dirname mkdir make gcc ld as ar nm objcopy objdump strip \
    bash bc bison flex perl python3 awk sed grep install rm cat find xargs zstd depmod sha256sum mv; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "Missing build tool: $tool" >&2
        exit 2
    fi
done
if [ ! -d "$1" ] || [ ! -f "$1/Makefile" ] || [ ! -r "$1/Makefile" ]; then
    echo "Invalid kernel source directory: $1" >&2
    exit 2
fi
source=$(CDPATH='' cd -- "$1" && pwd)
for script in "$source/scripts/config" "$source/scripts/diffconfig"; do
    if [ ! -f "$script" ] || [ ! -x "$script" ]; then
        echo "Missing or non-executable kernel helper: $script" >&2
        exit 2
    fi
done
if [ ! -f "$2" ] || [ ! -r "$2" ] || [ ! -s "$2" ]; then
    echo "Missing, empty or unreadable stock config: $2" >&2
    exit 2
fi
stock=$(realpath -- "$2")
microcode="${CLAW_MICROCODE:-$(dirname -- "$stock")/intel-early-microcode.cpio}"
if [ -n "${CLAW_MICROCODE:-}" ] && { [ ! -f "$microcode" ] || [ ! -r "$microcode" ]; }; then
    echo "Missing Intel microcode archive: $microcode" >&2
    exit 2
fi
mkdir -p -- "$3"
output=$(CDPATH='' cd -- "$3" && pwd)
artifacts="$output/artifacts"
config_diff="$output/config.diff"
version=-claw-efi
jobs="${CLAW_KERNEL_JOBS:-3}"
case "$jobs" in
    ''|*[!0-9]*|0) echo "CLAW_KERNEL_JOBS must be a positive integer" >&2; exit 2 ;;
esac

export ARCH=x86_64
export KBUILD_BUILD_USER=claw KBUILD_BUILD_HOST=buildroot
kernel_make() {
    make -C "$source" O="$output" -j"$jobs" "$@"
}

install -m 0644 "$stock" "$output/.config"
if [ "${4:-}" = --usb-root ]; then
    artifacts="$output/artifacts-usb"
    config_diff="$artifacts/config.diff"
    version=-claw-efi-usb
    "$source/scripts/config" --file "$output/.config" \
        --enable USB --enable USB_XHCI_HCD --enable USB_XHCI_PCI \
        --enable USB_STORAGE --enable USB_UAS --enable SCSI --enable BLK_DEV_SD
fi
"$source/scripts/config" --file "$output/.config" \
    --enable BLK_DEV_NVME --enable EXT4_FS --enable EFI_STUB \
    --set-str LOCALVERSION "$version" --disable LOCALVERSION_AUTO
kernel_make olddefconfig
check_features() {
    for feature do
        grep -Fx "CONFIG_${feature}=y" "$output/.config"
    done
}
check_features BLK_DEV_NVME NVME_CORE EXT4_FS JBD2 EFI_STUB EFI_PARTITION MICROCODE
if [ "${4:-}" = --usb-root ]; then
    check_features USB USB_XHCI_HCD USB_XHCI_PCI USB_STORAGE USB_UAS SCSI BLK_DEV_SD
fi
mkdir -p "$artifacts"
rm -f -- "$artifacts/SHA256SUMS"
"$source/scripts/diffconfig" "$stock" "$output/.config" > "$config_diff"
kernel_make bzImage
install -D -m 0644 "$output/arch/x86/boot/bzImage" "$artifacts/vmlinuz"
install -m 0644 "$output/.config" "$artifacts/kernel.config"
kernel_make modules
if [ -L "$artifacts/lib" ]; then
    echo "Refusing to clean modules through a symlink: $artifacts/lib" >&2
    exit 1
fi
rm -rf -- "$artifacts/lib/modules"
kernel_make INSTALL_MOD_PATH="$artifacts" INSTALL_MOD_STRIP=1 modules_install
release=$(cat "$output/include/config/kernel.release")
modules="$artifacts/lib/modules/$release"
find "$modules" -type f -name '*.ko' -print0 | xargs -0r -n16 -P "$jobs" zstd -q -T1 -3 --rm
depmod -b "$artifacts" "$release"
printf '%s\n' "$release" > "$artifacts/kernel.release"
for link in build source; do
    path="$modules/$link"
    if [ -L "$path" ]; then rm -- "$path"; fi
done
archive="$artifacts/intel-early-microcode.cpio"
if [ -f "$microcode" ]; then
    [ "$microcode" -ef "$archive" ] || install -m 0644 "$microcode" "$archive"
else
    rm -f -- "$archive"
fi
(
    cd "$artifacts"
    sha256sum vmlinuz kernel.config kernel.release
    if [ -f config.diff ]; then sha256sum config.diff; fi
    if [ -f intel-early-microcode.cpio ]; then sha256sum intel-early-microcode.cpio; fi
    find "lib/modules/$release" -type f -exec sha256sum {} +
) > "$artifacts/SHA256SUMS.new"
mv -- "$artifacts/SHA256SUMS.new" "$artifacts/SHA256SUMS"
