#!/bin/sh
set -eu

if [ "$#" -ne 2 ]; then
    echo "Usage: $0 disposable-buildroot-root kernel-artifacts" >&2
    exit 2
fi
root=$(realpath "$1")
artifacts=$(realpath "$2")
case "$root" in
    */build/buildroot-fs/ext2/target) ;;
    *) echo "Expected the disposable Buildroot ext4 staging tree" >&2; exit 2 ;;
esac

(
    cd "$artifacts"
    if [ -L lib ]; then
        echo "Unexpected symlink in kernel artifacts: lib" >&2
        exit 1
    fi
    link=$(find lib/modules -type l -print -quit)
    if [ -n "$link" ]; then
        echo "Unexpected module symlink: $link" >&2
        exit 1
    fi
    sha256sum --strict --quiet -c SHA256SUMS
    # Compare exact relative paths, including spaces, in batches.
    find . -type f ! -path ./SHA256SUMS -exec awk '
        BEGIN {
            for (i = 2; i < ARGC; i++) {
                missing[ARGV[i]] = 1
                delete ARGV[i]
            }
        }
        /^[[:xdigit:]]+ [ *]/ {
            path = substr($0, 67)
            sub(/^\.\//, "", path)
            delete missing["./" path]
        }
        END {
            for (path in missing) {
                print "Unlisted kernel artifact: " path > "/dev/stderr"
                failed = 1
            }
            exit failed
        }
    ' SHA256SUMS {} +
)
microcode=intel-early-microcode.cpio
release=$(cat "$artifacts/kernel.release")
case "$release" in
    7.3.6-claw-efi) ;;
    7.3.6-claw-efi-usb)
        for feature in USB USB_XHCI_HCD USB_XHCI_PCI USB_STORAGE USB_UAS SCSI BLK_DEV_SD; do
            grep -Fxq "CONFIG_$feature=y" "$artifacts/kernel.config" || {
                echo "The Claw USB kernel is missing built-in $feature" >&2
                exit 2
            }
        done
        ;;
    *) echo "Unexpected Claw kernel release: $release" >&2; exit 2 ;;
esac
test -f "$artifacts/lib/modules/$release/modules.dep"
boot=$(realpath "$root/boot")
modules=$(realpath "$root/lib/modules")
for directory in "$boot" "$modules"; do
    case "$directory" in
        "$root/"*) ;;
        *) echo "Kernel destination escapes the disposable root" >&2; exit 2 ;;
    esac
done
test -f "$boot/vmlinuz-7.3.6_1"
test -f "$boot/config-7.3.6_1"
test -d "$modules/7.3.6_1"

install -m 0644 "$artifacts/vmlinuz" "$boot/vmlinuz-$release"
install -m 0644 "$artifacts/kernel.config" "$boot/config-$release"
if [ -f "$artifacts/$microcode" ]; then
    install -o 0 -g 0 -m 0644 "$artifacts/$microcode" "$boot/$microcode"
fi
rsync -a "$artifacts/lib/modules/$release/" "$modules/$release/"
chown -hR 0:0 "$modules/$release"
chown 0:0 "$boot/vmlinuz-$release" "$boot/config-$release"
rm -- "$boot/vmlinuz-7.3.6_1" "$boot/config-7.3.6_1"
rm -r -- "$modules/7.3.6_1"
printf 'Installed the Claw %s kernel and matching modules in the candidate image\n' "$release"
