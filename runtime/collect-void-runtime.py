#!/usr/bin/env python3
"""Stage the Claw's installed application packages outside the live system."""

import argparse
from collections import deque
import os
from pathlib import Path
import plistlib
import re
from shutil import copy2
from subprocess import check_output, run

APPS = (
    "firefox", "steam", "gamescope", "antimicrox", "gnome-network-displays",
    "xdg-desktop-portal", "xdg-desktop-portal-gtk", "xdg-desktop-portal-wlr",
    "gst-plugins-base1", "gst-plugins-good1", "gst-plugins-bad1",
    "pipewire", "wireplumber",
    "ca-certificates", "dbus", "coreutils", "fontconfig", "bash",
    "mesa-dri", "mesa-vulkan-intel", "mesa-dri-32bit", "mesa-vulkan-intel-32bit",
    "vulkan-loader", "vulkan-loader-32bit", "libglvnd", "libglvnd-32bit",
    "glibc-32bit", "libgcc-32bit", "libstdc++-32bit", "alsa-lib-32bit",
    "pulseaudio-utils", "libpulseaudio-32bit", "alsa-pipewire-32bit",
    "mako", "wtype", "wayvnc", "xdotool", "python3", "python3-evdev", "procps-ng",
    "dash", "foot", "tmux", "openssh", "flatpak", "retroarch",
)
GENERATED_PACKAGE_DATA = (
    "/usr/share/mime/mime.cache",
    "/usr/lib/gio/modules/giomodule.cache",
    "/usr/lib/gdk-pixbuf-2.0/2.10.0/loaders.cache",
    "/usr/share/icons/hicolor/icon-theme.cache",
    "/usr/share/terminfo/s/screen-256color",
    "/usr/share/terminfo/x/xterm-256color",
)
VIRTUAL_CHOICES = {"font:monospace": "dejavu-fonts-ttf"}
CONFIG_PREFIXES = ("/etc/fonts/", "/etc/xdg/xdg-desktop-portal/", "/etc/alsa/")
CONFIG_FILES = {"/etc/nsswitch.conf", "/etc/ssl/certs/ca-certificates.crt", "/usr/lib/os-release"}
LINKS = {"bin": "usr/bin", "sbin": "usr/bin", "lib": "usr/lib",
         "lib64": "usr/lib", "lib32": "usr/lib32"}
LOCAL_RUNTIME = (
    "/opt/claw-miracast/bin/gnome-network-displays",
    "/opt/claw-miracast/bin/xdg-desktop-portal-wlr",
    "/usr/local/bin/claw-touchpad",
    "/usr/local/bin/lanevertex",
    "/opt/claw-osk/wvkbd-claw",
)


def command(*args):
    return check_output(args, text=True).splitlines()


def installed_closure():
    database, = Path("/var/db/xbps").glob("pkgdb-*.plist")
    with database.open("rb") as stream:
        installed = plistlib.load(stream)
    providers = {}
    for name, meta in installed.items():
        for item in meta.get("provides", ()):
            virtual, = command("xbps-uhelper", "getpkgname", item)
            providers.setdefault(virtual, []).append(name)

    pending = deque(APPS)
    packages = set()
    while pending:
        name = pending.popleft()
        if name in packages:
            continue
        packages.add(name)
        for dependency in installed[name].get("run_depends", ()):
            child = re.split(r"[<>=]", dependency, maxsplit=1)[0]
            if child == dependency and child not in installed and child not in providers:
                child, = command("xbps-uhelper", "getpkgname", dependency)
            if child not in installed:
                candidates = providers.get(child, ())
                preferred = VIRTUAL_CHOICES.get(child)
                multilib = name.endswith("-32bit")
                selected = [p for p in candidates if p == preferred] if preferred else [
                    p for p in candidates if p.endswith("-32bit") == multilib
                ]
                if len(selected) != 1:
                    raise RuntimeError(f"{name}: cannot resolve installed provider for {dependency}")
                child, = selected
            if child not in packages:
                pending.append(child)
    return sorted(packages)


def files_for(packages):
    for name in packages:
        for entry in command("xbps-query", "-f", name):
            path = entry.split(" -> ", 1)[0]
            if path.startswith(("/usr/share/doc/", "/usr/share/man/", "/usr/include/")):
                continue
            if path.startswith(("/usr/", "/lib/", "/lib32/", "/lib64/")):
                yield path
            elif path in CONFIG_FILES or path.startswith(CONFIG_PREFIXES):
                yield path


def copy(source, root):
    wrapped = Path(source)
    canonical = wrapped.parent.resolve() / wrapped.name
    if canonical == root or canonical.is_relative_to(root):
        raise RuntimeError(f"Refusing recursive runtime input {canonical}")
    if not canonical.is_symlink() and not canonical.is_file():
        return
    dest = root / canonical.relative_to("/")
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.exists() or dest.is_symlink():
        return
    if canonical.is_symlink():
        dest.symlink_to(canonical.readlink())
    else:
        copy2(canonical, dest)
        dest.chmod(dest.stat().st_mode & 0o1777)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("target", type=Path)
    args = parser.parse_args()
    # The parent staging directory is private. Installed app data must be readable by the session.
    os.umask(0o022)
    root = args.target.absolute()
    packages = installed_closure()
    root.mkdir(mode=0o755)
    if root.resolve() != root:
        raise RuntimeError("Use an absolute runtime directory with no symlink parents")
    for path in sorted(set(files_for(packages)) | CONFIG_FILES | set(GENERATED_PACKAGE_DATA)):
        copy(path, root)
    (root / "usr/lib64").symlink_to("lib")
    (root / "usr/bin/sh").symlink_to("dash")
    for link, dest in LINKS.items():
        (root / link).symlink_to(dest)
    for src in LOCAL_RUNTIME:
        exact = Path(src).resolve(strict=True)
        dst = root / Path(src).relative_to("/")
        dst.parent.mkdir(parents=True, exist_ok=True)
        copy2(exact, dst)
        dst.chmod(0o755)
    for path in ("dev", "proc", "sys", "run", "tmp", "home/claw", "var", "opt/claw-sdl-launcher",
                 "etc/xdg/xdg-desktop-portal", "var/lib/flatpak"):
        (root / path).mkdir(parents=True, exist_ok=True)
    # Bind targets must exist before Bubblewrap mounts the compatibility root read-only.
    for path in ("passwd", "group", "hosts", "resolv.conf", "localtime", "machine-id"):
        (root / "etc" / path).touch(exist_ok=True)
    (root / "etc/os-release").symlink_to("../usr/lib/os-release")
    schemas = root / "usr/share/glib-2.0/schemas"
    run(["glib-compile-schemas", "--strict", str(schemas)], check=True)
    (root / "packages.txt").write_text("\n".join(packages) + "\n")
    print(f"Staged {len(packages)} application packages")


if __name__ == "__main__":
    main()
