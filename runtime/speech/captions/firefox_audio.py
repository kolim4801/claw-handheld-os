"""Find the Claw browser's active Pulse playback and pin a recording to it.

Call find_firefox_streams() as the desktop user. The returned list is ordered
from the newest playback stream to the oldest. Pass a selected stream to
record_command() and run it with stdout piped for 16 kHz mono S16LE PCM.
Recheck the selection while recording and stop the process if it disappears
or its output changes.
"""

from collections.abc import Callable, Iterable
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import subprocess

_MONITOR = re.compile(r"[a-zA-Z0-9_.-]+\.monitor")
_PROFILE = Path.home() / ".local/share/claw-sdl/browser-profile"


@dataclass(frozen=True)
class FirefoxStream:
    index: int
    monitor: str
    pid: int


def is_claw_firefox(pid: int, profile: Path = _PROFILE, proc: Path = Path("/proc")) -> bool:
    """Check that Pulse's PID belongs to this user's dedicated Firefox profile."""
    if type(pid) is not int or pid <= 0:
        return False
    process = proc / str(pid)
    try:
        if process.stat().st_uid != os.geteuid() or (process / "comm").read_text().strip() != "firefox":
            return False
        args = (process / "cmdline").read_bytes().split(b"\0")
    except OSError:
        return False

    profile_arg = os.fsencode(profile)
    return os.path.basename(args[0]) == b"firefox" and any(
        flag in (b"--profile", b"-profile") and value == profile_arg
        for flag, value in zip(args[1:], args[2:])
    )


def select_firefox_streams(
    inputs: Iterable[dict], sinks: Iterable[dict], verify_pid: Callable[[int], bool] = is_claw_firefox,
) -> list[FirefoxStream]:
    monitors = {
        sink["index"]: sink["monitor_source"]
        for sink in sinks
        if type(sink.get("index")) is int
        and isinstance(sink.get("monitor_source"), str)
        and _MONITOR.fullmatch(sink["monitor_source"])
    }
    selected = []
    for entry in inputs:
        if entry.get("corked") is not False:
            continue
        props = entry.get("properties") or {}
        if (
            props.get("application.name") != "Firefox"
            or props.get("application.process.binary") != "firefox"
            or props.get("media.class") != "Stream/Output/Audio"
        ):
            continue
        index = entry.get("index")
        sink = entry.get("sink")
        pid = props.get("application.process.id")
        if type(index) is not int or index < 0 or type(sink) is not int:
            continue
        if not isinstance(pid, str) or re.fullmatch(r"[1-9][0-9]*", pid) is None:
            continue
        monitor = monitors.get(sink)
        if monitor is not None and verify_pid(int(pid)):
            selected.append(FirefoxStream(index, monitor, int(pid)))
    return sorted(selected, key=lambda stream: stream.index, reverse=True)


def find_firefox_streams() -> list[FirefoxStream]:
    """Return only active browser playback. If Pulse is unavailable, return no stream."""
    try:
        inputs, sinks = (
            json.loads(subprocess.check_output(
                ["pactl", "-f", "json", "list", kind], stderr=subprocess.DEVNULL, timeout=1,
            ))
            for kind in ("sink-inputs", "sinks")
        )
    except (OSError, ValueError, subprocess.SubprocessError):
        return []
    return select_firefox_streams(inputs, sinks)


def record_command(stream: FirefoxStream) -> list[str]:
    """Open the exact output monitor and filter it to a single playback stream."""
    if type(stream.index) is not int or stream.index < 0 or not _MONITOR.fullmatch(stream.monitor):
        raise ValueError("A valid sink input and specific output monitor are required")
    return [
        "parec",
        "--client-name=Claw Firefox Captions",
        "--raw",
        "--format=s16le",
        "--rate=16000",
        "--channels=1",
        "--latency-msec=80",
        f"--device={stream.monitor}",
        f"--monitor-stream={stream.index}",
        "--property=node.dont-reconnect=true",
        "--property=node.dont-fallback=true",
        "--property=node.dont-move=true",
    ]
