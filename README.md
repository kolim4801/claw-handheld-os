# Claw Handheld OS

A Buildroot Linux system for the **MSI Claw 8 AI+ A2VM / MS-1T52**. A native C/C++ Wayland launcher puts games, browsing, local speech and system controls within reach of the built-in controller.

[Project page and release information](https://goodoldgames.dev/en/page/msi-claw-os) · [Hardware](docs/HARDWARE-COMPATIBILITY.md) · [Speech](docs/SUBTITLES-AND-SPEECH.md) · [Power](docs/POWER-OPTIMIZATION.md)

## Hardware compatibility

The target has an Intel Core Ultra 7 258V (Lunar Lake), Arc 140V Xe2 GPU, Intel NPU 4 (`vpu_40xx`), 32 GB LPDDR5x, BE200 Wi-Fi 7 and Bluetooth 5.4, and Lunar Lake SOF audio. The 8″ 1920×1200 VRR touchscreen supports 120 Hz and 60 Hz. Input includes an MSI Xbox 360–compatible gamepad and a separate left-face Home key.

The **MSI Claw 7 AI+ A2VM** is a sibling porting candidate. Its display and controls need separate validation. **Not compatible with Claw A1M (Meteor Lake) or Claw A8 (AMD).**

## Launcher

| Panel | Controls |
| --- | --- |
| Games | Launch native Linux ports from a local catalog with AVIF cards. [Catalog example](#game-catalog-example) |
| Browser | Firefox with address/search, Prime Video, YouTube, GoodOldGames.dev, GitHub, Internet Archive and Wikipedia |
| AI | AGY, Codex and Claude Code in local foot/tmux panes. Install and sign in to each CLI separately. Providers may require network access. |
| Wi-Fi | Scan and connect. LaneVertex selects networks per adapter and offers a two-link speed test with additional hardware. |
| Bluetooth | Discover, pair and manage devices |
| Screencast | Connect to compatible Miracast receivers |
| Power | Open Terminal, restart or shut down |

Use touch, touchpad or controller input. The dual-panel `wvkbd-claw` on-screen keyboard handles text entry. Use the left-face Home key to return to the launcher.

### Game catalog example

Add entries to `/home/claw/.config/claw-launcher/games/pc.games.txt` and restart the launcher. Artwork paths are relative to the catalog directory.

```text
collection: PC
shortname: pc

game: Example Port
launch: /home/claw/Games/example/start.sh
workdir: /home/claw/Games/example
assets.boxfront: cards/example.avif
```

## Real-time local Intel NPU live subtitles and voice dictation

OpenVINO Whisper recognizes speech locally. Silero VAD detects speech, the pure C11 `claw-caption-overlay` draws live text, and `claw-vod-speech` handles buffered audio from supported Firefox players. RealFilm FSRCNNX upscaling runs separately on the Arc GPU through WebGL2.

## 20-round handheld power and efficiency tuning

Reported idle draw fell from **0.863 W to 0.657 W** at the SoC and **2.099 W to 1.861 W** at BAT1. The C11 `claw-power-mode` governor tracks game lifetime with a pidfd. Idle/game RAPL caps are 8/12 W and 12/16 W respectively.

The tuning profile combines 60 Hz VRR, Intel Xe `power_saving`, orphan cleanup with `bwrap --unshare-pid --die-with-parent`, `noatime,commit=60`, `nmi_watchdog=0` and a fix for a 1 Hz getty wakeup. See [measurements and tradeoffs](docs/POWER-OPTIMIZATION.md).

## Clean public build guarantee

Public images must start with the generic `claw` account at `/home/claw` and **no personal information, SSH keys, reverse tunnels, cloudflared, saved Wi-Fi networks, Bluetooth pairings or copyrighted game files**. Public builds strip the SSH server (`sshd`), `crond` startup and all tunnels; the outbound `ssh` client remains available.

This is a release requirement. The post-build hook removes server and tunnel binaries and startup hooks. Run the audit on a clean, offline rootfs with all shipped partitions and app trees accessible.

```sh
scripts/audit-public-image.sh /mnt/claw-root
```

A nonzero exit blocks release. The audit checks known indicators. Review unknown identifiers, archives, browser profiles, game content and service defaults manually. Never publish a copy of a used home directory.

## Flashing and first run

1. Confirm the model, back up the target drive and obtain a complete disk image. Check its published checksum before writing.
2. On another Linux system, identify the target with `lsblk -o NAME,SIZE,MODEL,MOUNTPOINTS`. Unmount its partitions. **Writing a whole disk erases its contents.** Replace the placeholder below with the verified whole device.
3. Run `sudo dd if=claw.img of=/dev/DEVICE bs=4M conv=fsync status=progress`. Boot the written drive using UEFI.
4. Connect Wi-Fi, then open Power → Terminal and run `claw-setup-subtitles` on an image with the speech tools installed. Follow the [setup guide](docs/SUBTITLES-AND-SPEECH.md) if assets land in your home directory. Add your own games and pair devices locally.

## Building from source

**On a reference MSI Claw 8 AI+ A2VM running kernel `7.3.6_1`**, run these commands from the project root to capture the kernel, modules, UCM2 profiles, and Intel firmware.

```sh
mkdir -p .work
./stage-claw-platform.sh .work/platform-source
```

Copy the resulting `.work/platform-source` directory to the same relative path in the project on the **x86-64 Linux Buildroot host**. Install the [Buildroot prerequisites](https://buildroot.org/downloads/manual/manual.html#requirement) and unpack Buildroot 2026.08.2 at `vendor/buildroot-2026.08.2`. Then run the build from the project root on that host.

```sh
./build-hardware.sh
```

The default profile is `configs/claw_hardware_packages_defconfig`. Its ext4 filesystem under `out-hardware/images/` is **not a flashable disk**. The package build alone does not provision the full application runtime, launcher binaries, firmware or speech dependencies.

Stage the matching platform files, application runtime and services into the final ext4 filesystem. Review [platform requirements](docs/HARDWARE-COMPATIBILITY.md) and audit the mounted result. Unmount it before assembling the disk with matching x86-64 EFI stub, kernel and early microcode archive. Assembly requires loop devices, mount privileges, Python 3, dosfstools and util-linux.

```sh
sh boot/make-nvme-disk.sh rootfs.ext4 stub.efi bzImage microcode.cpio claw.img
```

## License

Original components are [GPL-3.0-or-later](LICENSE). Upstream software, fonts, firmware and model assets retain their respective terms.
