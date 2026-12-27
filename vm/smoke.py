#!/usr/bin/env python3
"""Boot a Claw test image and verify SSH using the guest's serial console."""

import argparse
import json
import os
import re
import shutil
import socket
import subprocess
import tempfile
import time
from pathlib import Path


def forwarded_port(monitor, vm):
    deadline = time.monotonic() + 10
    while not monitor.is_socket() and vm.poll() is None and time.monotonic() < deadline:
        time.sleep(0.05)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as control:
        control.settimeout(5)
        control.connect(str(monitor))
        with control.makefile("rwb") as stream:
            json.loads(stream.readline())
            commands = (
                {"execute": "qmp_capabilities"},
                {"execute": "human-monitor-command", "arguments": {"command-line": "info usernet"}},
            )
            for command in commands:
                stream.write((json.dumps(command) + "\n").encode())
                stream.flush()
                while True:
                    reply = json.loads(stream.readline())
                    if "event" not in reply:
                        break
                if "return" not in reply:
                    raise RuntimeError(f"QEMU monitor rejected {command['execute']}")
    match = re.search(r"TCP\[HOST_FORWARD\]\s+\d+\s+127\.0\.0\.1\s+(\d+)\s+10\.0\.2\.15\s+22\b", reply["return"])
    if not match:
        raise RuntimeError("QEMU did not report the loopback SSH forward")
    return int(match[1])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("kernel", "initramfs", "key"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--firmware", type=Path)
    parser.add_argument("--firmware-vars", type=Path)
    parser.add_argument("--esp", type=Path)
    parser.add_argument("--rootfs", type=Path, help="disposable ext4 candidate to boot via the test initramfs")
    parser.add_argument("--nvme-root", action="store_true", help="boot the ext4 candidate using built-in NVMe")
    parser.add_argument("--gpt-nvme", action="store_true", help="boot from the ESP and ext4 partition in one NVMe disk")
    parser.add_argument("--kernel-release", help="expected value of uname -r in the guest")
    parser.add_argument("--check-launcher", action="store_true", help="run the packaged launcher self-test")
    parser.add_argument("--check-module", action="append", default=[], help="verify module or driver ABI for this kernel")
    args = parser.parse_args()
    for name in ("kernel", "initramfs", "key"):
        file = getattr(args, name)
        if not file.is_file():
            parser.error(f"missing {name}: {file}")
    uefi = bool(args.firmware or args.firmware_vars or args.esp or args.gpt_nvme)
    if args.rootfs and not args.rootfs.is_file():
        parser.error("--rootfs requires a raw image")
    if args.nvme_root and not args.rootfs:
        parser.error("--nvme-root requires --rootfs")
    if args.gpt_nvme and (not args.nvme_root or args.esp):
        parser.error("--gpt-nvme requires --nvme-root and uses the disk's own ESP")
    if any(not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]*", module) for module in args.check_module):
        parser.error("--check-module requires a kernel module name")
    if uefi and not (
        args.firmware and args.firmware.is_file()
        and args.firmware_vars and args.firmware_vars.is_file()
        and (args.gpt_nvme or args.esp and (args.esp / "EFI/BOOT/BOOTX64.EFI").is_file())
    ):
        parser.error("UEFI boot requires --firmware, --firmware-vars, and --esp")

    with tempfile.TemporaryDirectory(prefix="claw-buildroot-vm-", dir=os.environ.get("TMPDIR")) as temp_dir:
        run_dir = Path(temp_dir)
        if uefi:
            firmware_vars = run_dir / "vars.fd"
            shutil.copyfile(args.firmware_vars, firmware_vars)
            boot_options = [
                "-drive", f"if=pflash,format=raw,readonly=on,file={args.firmware}",
                "-drive", f"if=pflash,format=raw,file={firmware_vars}",
            ]
            if not args.gpt_nvme:
                boot_options += [
                    "-drive", f"if=none,id=esp,readonly=on,file=fat:ro:{args.esp},format=raw",
                    "-device", "virtio-blk-pci,drive=esp,bootindex=1" if args.rootfs else "virtio-blk-pci,drive=esp",
                ]
        else:
            cmdline = "console=ttyS0 net.ifnames=0 loglevel=4"
            if args.nvme_root:
                cmdline += " root=/dev/nvme0n1 rootfstype=ext4 rootwait rw"
            elif args.rootfs:
                cmdline += " rdinit=/claw-rootfs-qa/init"
            boot_options = [
                "-kernel", str(args.kernel), "-initrd", str(args.initramfs), "-append", cmdline,
            ]
        if args.rootfs:
            drive = "file=" + str(args.rootfs).replace(",", ",,") + ",format=raw,snapshot=on"
            if args.nvme_root:
                device = "nvme,drive=clawroot,serial=claw-test"
                if args.gpt_nvme:
                    device += ",bootindex=1"
                boot_options += ["-drive", drive + ",if=none,id=clawroot", "-device", device]
            else:
                boot_options += ["-drive", drive + ",if=virtio"]
        serial = run_dir / "serial.log"
        known_hosts = run_dir / "known_hosts"
        monitor = run_dir / "qmp"
        started = time.monotonic()
        vm = subprocess.Popen(
            [
                "qemu-system-x86_64", "-machine", "q35,accel=tcg",
                "-cpu", "max", "-m", "1024", "-smp", "2",
                "-display", "none", "-monitor", "none",
                "-qmp", f"unix:{monitor},server=on,wait=off",
                "-serial", f"file:{serial}", "-no-reboot",
                *boot_options,
                "-netdev", "user,id=lan,restrict=on,hostfwd=tcp:127.0.0.1:0-10.0.2.15:22",
                "-device", "e1000e,netdev=lan",
            ],
            stdin=subprocess.DEVNULL,
        )
        try:
            port = forwarded_port(monitor, vm)
            ssh = [
                "ssh", "-F", "/dev/null", "-p", str(port),
                "-o", "StrictHostKeyChecking=yes",
                "-o", f"UserKnownHostsFile={known_hosts}",
                "-o", "GlobalKnownHostsFile=/dev/null",
                "-o", "ConnectTimeout=2",
            ]
            deadline = time.monotonic() + 90
            ssh_error = "guest host key unavailable"
            while time.monotonic() < deadline and vm.poll() is None:
                output = serial.read_text(errors="replace") if serial.exists() else ""
                host_key = re.search(r"CLAW_VM_HOSTKEY (ssh-ed25519 [A-Za-z0-9+/=]+)", output)
                if host_key:
                    known_hosts.write_text(f"[127.0.0.1]:{port} {host_key[1]}\n")
                    try:
                        authenticated = subprocess.run(
                            ssh + [
                                "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes",
                                "-i", str(args.key), "root@127.0.0.1",
                                "hostname; readlink /proc/1/exe; cat /proc/uptime; uname -r",
                            ],
                            capture_output=True, text=True, timeout=5,
                        )
                    except subprocess.TimeoutExpired:
                        ssh_error = "SSH timed out while the guest was booting"
                        time.sleep(0.25)
                        continue
                    if authenticated.returncode == 0:
                        break
                    if authenticated.returncode != 255:
                        raise RuntimeError(
                            f"guest command failed ({authenticated.returncode}): "
                            f"{authenticated.stdout} {authenticated.stderr}"
                        )
                    ssh_error = authenticated.stderr.strip()
                time.sleep(0.25)
            else:
                raise RuntimeError(f"VM did not accept the test SSH key: {ssh_error}")

            print(authenticated.stdout, end="")
            print(f"Authenticated SSH {time.monotonic() - started:.2f} s after QEMU start")
            guest = authenticated.stdout.splitlines()
            expected_hostname = "claw-buildroot" if args.rootfs else "claw-br-vm"
            if len(guest) != 4 or guest[0] != expected_hostname or "busybox" not in guest[1]:
                raise RuntimeError(f"unexpected VM identity: {authenticated.stdout!r}")
            if args.kernel_release and guest[3] != args.kernel_release:
                raise RuntimeError(f"unexpected kernel release: {guest[3]!r}")
            if args.rootfs:
                mount = subprocess.run(
                    ssh + [
                        "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes", "-i", str(args.key),
                        "root@127.0.0.1",
                        """device=$(awk '$5 == "/" {print $3}' /proc/self/mountinfo)
                        type=$(awk '$2 == "/" {print $3}' /proc/mounts)
                        [ -e "/sys/dev/block/$device" ] || exit 1
                        printf '/dev/%s %s\n' "$(basename "$(readlink -f "/sys/dev/block/$device")")" "$type" """,
                    ],
                    capture_output=True, text=True, timeout=5, check=True,
                )
                if args.gpt_nvme:
                    root_device = r"nvme[0-9]+n[0-9]+p2"
                else:
                    root_device = r"nvme[0-9]+n[0-9]+" if args.nvme_root else r"vd[a-z]+"
                if not re.fullmatch(fr"/dev/{root_device} ext4", mount.stdout.strip()):
                    raise RuntimeError(f"unexpected candidate root: {mount.stdout!r}")
            policy = subprocess.run(
                ssh + [
                    "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes",
                    "-i", str(args.key), "root@127.0.0.1", "/usr/sbin/sshd -T",
                ],
                capture_output=True, text=True, timeout=5, check=True,
            )
            expected_policy = {"passwordauthentication", "kbdinteractiveauthentication"}
            auth_policy = {
                line.split()[0].lower(): line.split()[1].lower().strip('"')
                for line in policy.stdout.splitlines()
                if len(line.split()) >= 2 and line.split()[0].lower() in expected_policy
            }
            if any(auth_policy.get(option) not in {"no", "false"} for option in expected_policy):
                raise RuntimeError(f"unexpected SSH authentication policy: {auth_policy}")
            denied = subprocess.run(
                ssh + ["-o", "BatchMode=yes", "-o", "PubkeyAuthentication=no",
                       "root@127.0.0.1", "true"],
                capture_output=True, text=True, timeout=5,
            )
            if denied.returncode != 255 or "Permission denied" not in denied.stderr:
                raise RuntimeError(f"unexpected keyless SSH result: {denied.returncode}")
            print("Verified key-only OpenSSH over the isolated virtual network")
            if args.check_launcher:
                subprocess.run(
                    ssh + [
                        "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes", "-i", str(args.key),
                        "root@127.0.0.1",
                        "/opt/claw-sdl-launcher/build/claw-launcher --self-test --root /opt/claw-sdl-launcher",
                    ],
                    check=True, timeout=55,
                )
            for module in args.check_module:
                result = subprocess.run(
                    ssh + [
                        "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes", "-i", str(args.key),
                        "root@127.0.0.1", f"PATH=/usr/sbin:/usr/bin:/sbin:/bin modinfo -F vermagic {module}",
                    ],
                    capture_output=True, text=True, timeout=5,
                )
                if result.returncode:
                    raise RuntimeError(f"modinfo failed for {module}: {result.stderr.strip()}")
                if not result.stdout.startswith(guest[3] + " "):
                    raise RuntimeError(f"module {module} does not match kernel {guest[3]}")
                print(f"Verified packaged kernel module: {module}")
        except Exception:
            if serial.exists():
                print(serial.read_text(errors="replace")[-5000:])
            raise
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait()


if __name__ == "__main__":
    main()
