#!/bin/sh
set -eu

project=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
source_tree=$project/vendor/buildroot-2026.08.2
host_tools=$project/.work/build-tools/usr/bin
if [ -d "$host_tools" ]; then
    PATH=$host_tools:$PATH
    export PATH
fi
make_info=no
read_only=no
make_option_takes_operand() {
    case "$1" in
        --di*|--ev*|--f*|--mak*|--in*|--ol*|--assume-o*|--wh*|--ne*|--assume-n*)
            for option in --directory --eval --file --makefile --include-dir --old-file --assume-old --what-if --new-file --assume-new; do
                case "$option" in "$1"*) return 0 ;; esac
            done ;;
    esac
    return 1
}
scan_short_options() {
    skip_next=0
    cluster=${1#-}
    while [ -n "$cluster" ]; do
        flag=${cluster%"${cluster#?}"}
        cluster=${cluster#?}
        case "$flag" in
            h|v) make_info=yes ;;
            n|q) read_only=yes ;;
            C|E|f|I|o|W|j|l|O)
                # An attached operand consumes the rest of the cluster.
                [ -z "$cluster" ] || break
                case "$flag" in
                    j) case "$2" in ''|*[!0-9]*) ;; *) skip_next=1 ;; esac ;;
                    l) case "$2" in ''|*[!0-9.]*) ;; *) skip_next=1 ;; esac ;;
                    O) ;; # Optional output-sync mode must be attached.
                    *) skip_next=1 ;;
                esac
                break ;;
        esac
    done
}
scan_make_flags() {
    while [ "$#" -gt 0 ]; do
        arg=$1
        shift
        skip_next=0
        case "$arg" in
            --) break ;;
            --h|--he|--hel|--help|--v|--ve|--ver|--vers|--versi|--versio|--version) make_info=yes ;;
            --dr|--dry|--dry-|--dry-r|--dry-ru|--dry-run|\
            --ju|--jus|--just|--just-|--just-p|--just-pr|--just-pri|--just-prin|--just-print|\
            --r|--re|--rec|--reco|--recon|\
            --q|--qu|--que|--ques|--quest|--questi|--questio|--question) read_only=yes ;;
            --*) if make_option_takes_operand "$arg"; then skip_next=1; fi ;;
            -*) scan_short_options "$arg" "${1:-}" ;;
        esac
        if [ "$skip_next" = 1 ] && [ "$#" -gt 0 ]; then shift; fi
    done
}
scan_inherited_flags() {
    # GNU Make omits the dash on its leading group of short flags.
    case "${1:-}" in
        ''|-*|*=*) ;;
        *) set -- "-$@" ;;
    esac
    scan_make_flags "$@"
}
for arg do
    if printf '%s\n' "$arg" | grep -Eq '^[[:space:]]*(O|BR2_EXTERNAL)[[:space:]]*(:{1,3}|[+?!])?='; then
        echo "O and BR2_EXTERNAL are managed by this script. Set CLAW_BUILDROOT_OUTPUT to select the output directory." >&2
        exit 2
    fi
done
set -f
scan_inherited_flags ${GNUMAKEFLAGS:-}
scan_inherited_flags ${MAKEFLAGS:-}
set +f
scan_make_flags "$@"
profile=${CLAW_BUILDROOT_PROFILE:-claw_hardware_packages_defconfig}
explicit_defconfig=no
only_clean_goals() {
    found_clean=no
    other_goal=no
    options=yes
    while [ "$#" -gt 0 ]; do
        arg=$1
        shift
        if [ "$options" = yes ]; then
            if make_option_takes_operand "$arg"; then
                [ "$#" -gt 0 ] || return 1
                shift
                continue
            fi
            case "$arg" in
                --) options=no; continue ;;
                --jobs) arg=-j ;;
                --load-average|--max-load) arg=-l ;;
                --*) continue ;;
            esac
            case "$arg" in
                -*)
                    scan_short_options "$arg" "${1:-}"
                    if [ "$skip_next" = 1 ]; then
                        [ "$#" -gt 0 ] || return 1
                        shift
                    fi
                    continue ;;
            esac
        fi
        case "$arg" in
            clean|distclean) found_clean=yes ;;
            *=*) ;;
            defconfig|*_defconfig)
                if [ "$arg" != "$profile" ]; then
                    echo "Conflicting goal $arg. Select the profile via CLAW_BUILDROOT_PROFILE." >&2
                    exit 2
                fi
                explicit_defconfig=yes
                other_goal=yes ;;
            *) other_goal=yes ;;
        esac
    done
    [ "$found_clean" = yes ] && [ "$other_goal" = no ]
}
clean_only=no
if only_clean_goals "$@"; then clean_only=yes; fi
if [ "$make_info" = yes ]; then
    exec make -C "$source_tree" "$@"
fi

case "$profile" in
    claw_hardware_packages_defconfig)
        default_output=$project/out-hardware
        expected_arch=BR2_x86_64=y ;;
    claw_i686_defconfig) default_output=$project/out-i686; expected_arch=BR2_i386=y ;;
    *) echo "Unknown Claw Buildroot profile: $profile" >&2; exit 2 ;;
esac
output=${CLAW_BUILDROOT_OUTPUT:-$default_output}
case "$output" in
    /*) ;;
    *) output=$PWD/$output ;;
esac
if [ "$clean_only" = yes ]; then
    exec make -C "$source_tree" O="$output" BR2_EXTERNAL="$project" "$@"
fi
if [ "$read_only" = yes ] && [ ! -f "$output/.config" ]; then
    echo "Output directory $output is not configured yet; configure without -n/-q first" >&2
    exit 1
fi
if [ "$profile" = claw_hardware_packages_defconfig ] && [ ! -f "$project/.work/platform-source/SHA256SUMS" ]; then
    echo "Missing platform manifest. Run ./stage-claw-platform.sh .work/platform-source first." >&2
    exit 1
fi

mesa_patches=$source_tree/package/mesa3d
selected_patches=$project/.work/mesa-26.3.1-buildroot-patches
intel_patches=$project/.work/intel-media-26.4.3-buildroot-patches
if [ "$read_only" = no ]; then
    mkdir -p "$selected_patches" "$intel_patches"
    # The last two patches in Buildroot 2026.08.2 are already upstream in
    # Mesa 26.3.1. Keep the original Buildroot source tree intact.
    for patch in \
        0001-vc4-add-meson-option-to-disable-optional-neon-suppor.patch \
        0002-src-util-rand_xor-Include-stddef.h-to-fix-build-erro.patch \
        0003-Fix-uClibc-build.patch
    do
        if ! cmp -s "$mesa_patches/$patch" "$selected_patches/$patch"; then
            install -m 0644 "$mesa_patches/$patch" "$selected_patches/$patch"
        fi
    done
    if [ ! -f "$output/.config" ]; then
        make -C "$source_tree" O="$output" BR2_EXTERNAL="$project" "$profile"
    fi
fi
matches_profile() {
    grep -Fxq "$expected_arch" "$output/.config" || return 1
    case "$profile" in
        claw_hardware_packages_defconfig)
            grep -Fxq 'BR2_PACKAGE_CLAW_LAUNCHER=y' "$output/.config" &&
                grep -Fxq 'BR2_PACKAGE_CLAW_LABWC=y' "$output/.config" &&
                grep -Fxq 'BR2_PACKAGE_CLAW_SERVICES=y' "$output/.config" &&
                grep -Fxq 'BR2_PACKAGE_CLAW_PLATFORM=y' "$output/.config" &&
                grep -Fxq 'BR2_TARGET_ROOTFS_EXT2=y' "$output/.config" &&
                grep -Fxq 'BR2_TARGET_ROOTFS_EXT2_4=y' "$output/.config" &&
                grep -Eq '^BR2_ROOTFS_POST_BUILD_SCRIPT="([^"]*[ /])?post-build-public\.sh( |")' "$output/.config" ;;
        claw_i686_defconfig)
            grep -Fxq 'BR2_x86_i686=y' "$output/.config" &&
                ! grep -Fxq 'BR2_PACKAGE_CLAW_LAUNCHER=y' "$output/.config" ;;
    esac
}
if { [ "$explicit_defconfig" = no ] || [ "$read_only" = yes ]; } && ! matches_profile; then
    echo "Buildroot configuration $output/.config does not match $profile" >&2
    exit 1
fi

# Keep the compositor and graphics stack aligned with the working Claw.
# The Intel media patch is rebased in the external version-specific patch directory.
exec make -C "$source_tree" O="$output" BR2_EXTERNAL="$project" \
    MESA3D_VERSION=26.3.1 MESA3D_PKGDIR="$selected_patches" HOST_MESA3D_PKGDIR="$selected_patches" \
    VULKAN_HEADERS_VERSION=1.4.369 WAYLAND_VERSION=1.26.0 WAYLAND_PROTOCOLS_VERSION=1.49 \
    WLROOTS_VERSION=0.20.2 INTEL_MEDIADRIVER_VERSION=26.4.3 INTEL_MEDIADRIVER_PKGDIR="$intel_patches" "$@"
