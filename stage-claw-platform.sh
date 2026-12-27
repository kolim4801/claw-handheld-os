#!/bin/sh
set -eu

[ "$#" -eq 1 ] || { echo "Usage: $0 staging-directory" >&2; exit 2; }
destination=$1
project=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
release=7.3.6_1
[ "$(uname -r)" = "$release" ] || { echo "Unexpected Claw kernel" >&2; exit 1; }
[ "$(cat /sys/class/dmi/id/product_name)" = "Claw 8 AI+ A2VM" ] || {
    echo "Expected the MSI Claw 8 AI+ A2VM" >&2
    exit 1
}
[ ! -e "$destination" ] || { echo "Staging directory already exists" >&2; exit 1; }
destination_parent=$(dirname -- "$destination")
mkdir -p -- "$destination_parent"
stage=$(mktemp -d "$destination_parent/.platform.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
trap 'exit 1' HUP INT TERM

install -Dm0644 "/boot/vmlinuz-$release" "$stage/boot/vmlinuz-$release"
install -Dm0644 "/boot/config-$release" "$stage/boot/config-$release"
install -d "$stage/lib/modules/$release" "$stage/usr/share/alsa"
cp -a "/usr/lib/modules/$release/kernel" "/usr/lib/modules/$release"/modules.* "$stage/lib/modules/$release/"
cp -a /usr/share/alsa/ucm2 "$stage/usr/share/alsa/"

firmware=/usr/lib/firmware
target=$stage/lib/firmware
while IFS= read -r file; do
    install -Dm0644 "$firmware/$file" "$target/$file"
done <<'FIRMWARE'
i915/xe2lpd_dmc.bin.zst
xe/lnl_gsc_1.bin.zst
xe/lnl_huc.bin.zst
updates/xe/lnl_guc_70.bin
iwlwifi-bz-b0-fm-c0-c106.ucode.zst
iwlwifi-bz-b0-fm-c0.pnvm.zst
intel/ibt-0190-0291-usb.ddc.zst
updates/intel/ibt-0190-0291-iml.sfi
updates/intel/ibt-0190-0291-usb.sfi
intel/sof-ipc4/lnl/sof-lnl.ri
intel/sof-ipc4-tplg/sof-hda-generic-2ch.tplg
intel-ucode/06-bd-01
FIRMWARE

npu=intel/vpu/vpu_40xx_v1.bin
if [ -f "$firmware/$npu" ]; then
    install -Dm0644 "$firmware/$npu" "$target/$npu"
else
    install -Dm0644 "$firmware/$npu.zst" "$target/$npu.zst"
fi

install -d "$target/intel/sof-ipc4-lib"
cp -a "$firmware/intel/sof-ipc4-lib/lnl" "$target/intel/sof-ipc4-lib/"
(
    cd "$stage"
    bash "$project/package/claw-platform/symlinks.sh" > SYMLINKS
    find boot lib usr \( -type f -o -type d \) -printf '%y\t%m\t%p\n' | LC_ALL=C sort > MODES
    find boot lib usr -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum > SHA256SUMS
    sha256sum SYMLINKS MODES >> SHA256SUMS
)
chmod 0755 "$stage"
mv -nT -- "$stage" "$destination"
if [ -e "$stage" ]; then
    echo "Staging directory already exists" >&2
    exit 1
fi
