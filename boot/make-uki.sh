#!/bin/sh
set -eu

if [ "$#" -ne 5 ]; then
    echo "Usage: $0 stub.efi kernel initrd cmdline output.efi" >&2
    exit 2
fi
stub=$1
kernel=$2
initrd=$3
cmdline=$4
output=$5
scratch=$(mktemp -d "$(dirname "$output")/.claw-uki.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
trap 'exit 1' HUP INT TERM

"${OBJDUMP:-objdump}" -p "$stub" > "$scratch/pe"
base=$(awk '$1=="ImageBase" {print $2}' "$scratch/pe")
image_size=$(awk '$1=="SizeOfImage" {print $2}' "$scratch/pe")
alignment=$(awk '$1=="SectionAlignment" {print $2}' "$scratch/pe")
case "$base:$image_size:$alignment" in
    :*|*::*|*:|*[!0-9A-Fa-f:]*) echo "Invalid EFI stub image" >&2; exit 1 ;;
esac
section_align=$((0x$alignment))
[ "$section_align" -gt 0 ] && [ "$((section_align & (section_align - 1)))" -eq 0 ] || {
    echo "Invalid EFI section alignment" >&2
    exit 1
}
if [ "$section_align" -lt 65536 ]; then section_align=65536; fi
align() { printf '%s\n' "$((($1 + section_align - 1) / section_align * section_align))"; }
stub_end=$((0x$base + 0x$image_size))
osrel_addr=$(align "$stub_end")
cmdline_addr=$((osrel_addr + section_align))
linux_addr=$((cmdline_addr + section_align))
kernel_size=$(wc -c < "$kernel")
initrd_addr=$(align "$((linux_addr + kernel_size))")
printf 'ID=claw-buildroot\nPRETTY_NAME="Claw Buildroot"\n' > "$scratch/os-release"
printf '%s\0' "$cmdline" > "$scratch/cmdline"
if [ "$(wc -c < "$scratch/cmdline")" -gt "$section_align" ]; then
    echo "The encoded kernel command line exceeds its EFI section" >&2
    exit 1
fi

"${OBJCOPY:-objcopy}" \
    --add-section ".osrel=$scratch/os-release" --change-section-vma ".osrel=$(printf '0x%x' "$osrel_addr")" \
    --add-section ".cmdline=$scratch/cmdline" --change-section-vma ".cmdline=$(printf '0x%x' "$cmdline_addr")" \
    --add-section ".linux=$kernel" --change-section-vma ".linux=$(printf '0x%x' "$linux_addr")" \
    --add-section ".initrd=$initrd" --change-section-vma ".initrd=$(printf '0x%x' "$initrd_addr")" \
    "$stub" "$scratch/claw.efi"
chmod 0644 "$scratch/claw.efi"
mv -fT -- "$scratch/claw.efi" "$output"
