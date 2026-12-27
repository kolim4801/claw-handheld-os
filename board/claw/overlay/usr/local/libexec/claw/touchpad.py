#!/usr/bin/env python3
# Manages the browser controller profile and hides the cursor on direct Firefox touch.
# With an external display, the touchscreen acts as a trackpad and routes keyboard touches via FIFO.
import errno, evdev, fcntl, math, os, select, signal, subprocess, sys, time
import ctypes, struct, socket
from contextlib import ExitStack

# ---------------------------------------------------------------- event sources (no periodic timers)
# Recovery and app/page state are driven only by kernel/compositor events:
#  - Wayland (pure-Python wire client): wl_output add/remove (eDP-1 off/on, projector), and
#    wlr-foreign-toplevel open/close/title/activated (app open/close, Browser Home vs website)
#  - pidfd: exit of the browser process, of our keyboard and antimicrox children
#  - inotify: /dev/input (touch node replaced/added) and the keyboard state file (shown/hidden)
#  - the evdev fd itself: ENODEV/read error when the touch device disappears
AGY_APP_ID = "claw-agy"
IN_IGNORED, IN_DELETE_SELF, IN_MOVE_SELF = 0x8000, 0x0400, 0x0800
IN_Q_OVERFLOW = 0x4000
BROWSER_APP_IDS = {"claw-browser", "firefox"}
APP_IDS = BROWSER_APP_IDS | {AGY_APP_ID}
HOME_TITLES = ("browser home",)   # Browser Home tile page (title "Browser" while it loads): no pointer
IN_ATTRIB, IN_CLOSE_WRITE, IN_MOVED_TO, IN_CREATE, IN_DELETE = 0x4, 0x8, 0x80, 0x100, 0x200
_libc = ctypes.CDLL(None, use_errno=True)


def has_external_output(outputs):
    return any(n != "eDP-1" and n.startswith(("DP-", "HDMI-", "DVI-", "VGA-", "eDP-", "USB-", "DisplayPort-"))
               for n in outputs)


def site_uses_pointer(app_id, title, external):
    if app_id == AGY_APP_ID:
        return external
    if app_id == "claw-browser":
        title = (title or "").strip().lower()
        return title not in ("browser", "") and not title.startswith(HOME_TITLES)
    return app_id in APP_IDS


def touch_uses_trackpad(app_id, external):
    return bool(external)


def controller_uses_pointer(app_id, title):
    return app_id == AGY_APP_ID or (app_id in BROWSER_APP_IDS and site_uses_pointer(app_id, title, False))


class Inotify:
    def __init__(self):
        self.fd = _libc.inotify_init1(os.O_NONBLOCK | os.O_CLOEXEC)
        if self.fd < 0:
            raise OSError(ctypes.get_errno(), "inotify_init1")
        self.wds = {}

    def watch(self, path, mask):
        wd = _libc.inotify_add_watch(self.fd, path.encode(), mask)
        if wd < 0:
            raise OSError(ctypes.get_errno(), f"inotify_add_watch {path}")
        self.wds[wd] = path

    def fileno(self):
        return self.fd

    def read(self):
        out = []
        try:
            data = os.read(self.fd, 65536)
        except BlockingIOError:
            return out
        off = 0
        while off + 16 <= len(data):
            wd, mask, _cookie, ln = struct.unpack_from("iIII", data, off)
            name = data[off + 16:off + 16 + ln].split(b"\0", 1)[0].decode(errors="replace")
            out.append((self.wds.get(wd), mask, name))
            off += 16 + ln
        return out


class MuteUI:
    """uinput proxy: while muted (Browser Home on the projector) no pointer motion, wheel or button press
    leaves; releases always pass so nothing can stay stuck."""
    def __init__(self, real):
        self.real = real
        self.muted = False

    def write(self, etype, code, value):
        if self.muted and (etype == e.EV_REL or (etype == e.EV_KEY and value != 0)):
            return
        self.real.write(etype, code, value)

    def syn(self):
        self.real.syn()

    def __getattr__(self, name):
        return getattr(self.real, name)


def pidfd(pid):
    try:
        return os.pidfd_open(pid)
    except (OSError, AttributeError, TypeError):
        return None

class WaylandWatch:
    def __init__(self, on_output=None, on_toplevel=None):
        path = os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/run/user/1000"), os.environ.get("WAYLAND_DISPLAY", "wayland-0"))
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM | socket.SOCK_CLOEXEC)
        self.sock.connect(path)
        self.sock.setblocking(False)
        self.buf = b""
        self.next_id = 3
        self.objs = {1: ("display", None), 2: ("registry", None)}
        self.outputs = {}      # registry name -> {"id": obj, "name": str|None}
        self.toplevels = {}    # obj id -> {"app_id": str, "pending": str}
        self.on_output = on_output or (lambda name, present: None)
        self.on_toplevel = on_toplevel or (lambda kind, app_id, title, active: None)
        self._send(1, 1, struct.pack("<I", 2))  # wl_display.get_registry(new_id=2)

    def fileno(self):
        return self.sock.fileno()

    def _send(self, obj, op, payload):
        self.sock.setblocking(True)
        try:
            self.sock.sendall(struct.pack("<II", obj, ((8 + len(payload)) << 16) | op) + payload)
        finally:
            self.sock.setblocking(False)

    @staticmethod
    def _str(s):
        b = s.encode() + b"\0"
        return struct.pack("<I", len(b)) + b + b"\0" * ((4 - len(b) % 4) % 4)

    @staticmethod
    def _getstr(p, off=0):
        n = struct.unpack_from("<I", p, off)[0]
        return (p[off + 4:off + 4 + n - 1].decode(errors="replace") if n else ""), off + 4 + ((n + 3) & ~3)

    def _bind(self, name, iface, ver, kind):
        oid = self.next_id
        self.next_id += 1
        self.objs[oid] = (kind, name)
        self._send(2, 0, struct.pack("<I", name) + self._str(iface) + struct.pack("<II", ver, oid))
        return oid

    def dispatch(self):
        """Read and handle whatever is available. Returns False when the compositor is gone."""
        try:
            data = self.sock.recv(65536)
        except BlockingIOError:
            return True
        if not data:
            return False
        self.buf += data
        while len(self.buf) >= 8:
            obj, so = struct.unpack_from("<II", self.buf)
            size, op = so >> 16, so & 0xFFFF
            if size < 8 or len(self.buf) < size:
                break
            p, self.buf = self.buf[8:size], self.buf[size:]
            self._event(obj, op, p)
        return True

    def _event(self, obj, op, p):
        kind, extra = self.objs.get(obj, (None, None))
        if kind == "registry":
            if op == 0:
                name = struct.unpack_from("<I", p)[0]
                iface, off = self._getstr(p, 4)
                ver = struct.unpack_from("<I", p, off)[0]
                if iface == "wl_output" and ver >= 4:
                    self.outputs[name] = {"id": self._bind(name, "wl_output", 4, "output"), "name": None}
                elif iface == "zwlr_foreign_toplevel_manager_v1":
                    self._bind(name, iface, min(ver, 3), "tlmgr")
            elif op == 1:
                name = struct.unpack_from("<I", p)[0]
                o = self.outputs.get(name)
                if o is not None:
                    self._send(o["id"], 0, b"")  # wl_output.release (bound at v4)
                    self.objs.pop(o["id"], None)
                    self.outputs.pop(name)
                    if o["name"]:
                        self.on_output(o["name"], False)
        elif kind == "output" and op == 4:  # wl_output.name
            n, _ = self._getstr(p)
            o = self.outputs.get(extra)
            if o is not None and o["name"] is None:
                o["name"] = n
                self.on_output(n, True)
        elif kind == "tlmgr" and op == 0:  # toplevel(new handle)
            hid = struct.unpack_from("<I", p)[0]
            self.objs[hid] = ("toplevel", None)
            self.toplevels[hid] = {"app_id": None, "pending": None, "title": "", "ptitle": None,
                                   "active": False, "pactive": None, "new": True}
        elif kind == "toplevel":
            t = self.toplevels.get(obj)
            if t is None:
                return
            if op == 0:  # title
                t["ptitle"], _ = self._getstr(p)
            elif op == 1:  # app_id
                t["pending"], _ = self._getstr(p)
            elif op == 4:  # state array; 2 = activated
                n = struct.unpack_from("<I", p)[0]
                t["pactive"] = 2 in struct.unpack_from("<%dI" % (n // 4), p, 4)
            elif op == 5:  # done
                changed = False
                old_app_id = t["app_id"]
                if t["pending"] is not None and t["pending"] != t["app_id"]:
                    t["app_id"] = t["pending"]; changed = True
                if t["ptitle"] is not None and t["ptitle"] != t["title"]:
                    t["title"] = t["ptitle"]; changed = True
                focus_changed = t["pactive"] is not None and t["pactive"] != t["active"]
                if focus_changed:
                    t["active"] = t["pactive"]; changed = True
                if t["new"] or changed:
                    kind = "open" if t["new"] else "change"
                    if focus_changed:
                        kind = "focus"
                    elif old_app_id == AGY_APP_ID and t["app_id"] != old_app_id:
                        kind = "agy_removed"
                    t["new"] = False
                    self.on_toplevel(kind, t["app_id"], t["title"], t["active"])
            elif op == 6:  # closed
                self.toplevels.pop(obj, None)
                self._send(obj, 7, b"")  # handle.destroy
                self.on_toplevel("closed", t["app_id"], t["title"], False)
        elif kind == "display" and op == 1:  # delete_id
            self.objs.pop(struct.unpack_from("<I", p)[0], None)

    def output_names(self):
        return {o["name"] for o in self.outputs.values() if o["name"]}

    def active(self):
        """(app_id, title) of the activated toplevel, or (None, None)."""
        for t in self.toplevels.values():
            if t["active"]:
                return t["app_id"], t["title"]
        return None, None

    def app_ids(self):
        return [t["app_id"] for t in self.toplevels.values() if t["app_id"]]
from evdev import ecodes as e, UInput

PANEL_IDLE_S = 3.0
CURSOR_IDLE_S = 3.0


class PanelBacklightIdle:
    def __init__(self, timeout=PANEL_IDLE_S):
        self.timeout = timeout
        self.wake_retry_at = 0.0
        self.active = False
        self.dimmed = False
        self.deadline = None

    def set_active(self, active, now):
        if self.active == active:
            return
        self.active = active
        self.activity(now)

    def activity(self, now, held=False):
        if self.dimmed:
            if now >= self.wake_retry_at:
                if panel_backlight("wake"):
                    self.dimmed = False
                else:
                    self.wake_retry_at = time.monotonic() + 0.5
            if self.dimmed:
                self.deadline = self.wake_retry_at
                return
        self.deadline = now + self.timeout if self.active and not held else None

    def release(self, now):
        if self.active and not self.dimmed:
            self.deadline = now + self.timeout

    def expired(self, now, held=False):
        if self.dimmed and self.deadline is not None and now >= self.deadline:
            self.activity(now, held)
        if not self.active or self.dimmed or self.deadline is None:
            return False
        if held:
            self.deadline = now + self.timeout
            return False
        if now < self.deadline:
            return False
        if not panel_backlight("dim"):
            self.deadline = now + 5.0
            return False
        self.deadline = None
        self.dimmed = True
        return True


class BrowserCursorIdle:
    def __init__(self, timeout=CURSOR_IDLE_S):
        self.timeout = timeout
        self.active = False
        self.deadline = None

    def set_active(self, active, now):
        if self.active != active:
            self.active = active
            self.deadline = now + self.timeout if active else None

    def motion(self, now):
        if self.active:
            self.deadline = now + self.timeout

    def touch(self):
        self.deadline = None

    def expired(self, now, held=False):
        if not self.active or self.deadline is None:
            return False
        if held:
            self.deadline = now + self.timeout
            return False
        if now < self.deadline:
            return False
        self.deadline = None
        return True


def pointer_moved(ev):
    if ev.type == e.EV_ABS:
        return ev.code in (e.ABS_X, e.ABS_Y)
    return bool(ev.value and (
        (ev.type == e.EV_REL and ev.code in (
            e.REL_X, e.REL_Y, e.REL_WHEEL, e.REL_HWHEEL, e.REL_WHEEL_HI_RES, e.REL_HWHEEL_HI_RES))
        or (ev.type == e.EV_KEY and ev.code in (e.BTN_LEFT, e.BTN_RIGHT, e.BTN_MIDDLE))
    ))


def refresh_pointer_devices(devices, active, exclude_paths=()):
    paths = set(evdev.list_devices()).difference(exclude_paths) if active else set()
    for path in devices.keys() - paths:
        devices.pop(path).close()
    for path in paths - devices.keys():
        try:
            device = evdev.InputDevice(path)
        except OSError:
            continue
        try:
            caps = device.capabilities(absinfo=False)
            rel = caps.get(e.EV_REL, ())
            abs_axes = caps.get(e.EV_ABS, ())
            if (e.REL_X in rel or e.REL_Y in rel
                    or (e.ABS_X in abs_axes and e.ABS_Y in abs_axes
                        and e.BTN_LEFT in caps.get(e.EV_KEY, ()))):
                devices[path] = device
                continue
        except OSError:
            pass
        device.close()

GAIN = 1.1          # px per touch unit when moving slowly (11 units = 1 mm)
ACCEL_K = 0.06      # gain growth per touch unit per frame above ACCEL_FLOOR
ACCEL_FLOOR = 4.0
ACCEL_MAX = 2.6
SWIPE_UNITS = 260
# On-screen keyboard on the internal panel (eDP-1, 1920x1200, same coordinates as the touch panel).
OSK_H = 460                     # keyboard strip height in px at the bottom of eDP-1
OSK_ZONE_Y = 1200 - OSK_H       # touches starting below this go to the keyboard, not the trackpad
OSK_BIN = "/opt/claw-osk/wvkbd-claw"
OSK_ARGS = ["--hidden", "--output", "eDP-1", "--control-fifo", "/run/user/1000/claw-osk-edp.fifo",
            "--state-file", "/run/user/1000/claw-osk-edp.json", "--no-popup", "-L", str(OSK_H), "-H", str(OSK_H), "-R", "0",
            "--glyph-atlas", "/opt/claw-sdl-launcher/assets/font.png", "--glyph-size", "37.333333",
            "-l", "german,coding,shortcuts", "--landscape-layers", "german,coding,shortcuts",
            "--bg", "060606", "--fg", "0d0b09", "--fg-sp", "0d0b09", "--text", "f2ebde", "--text-sp", "d8b477",
            "--press", "271f15", "--press-sp", "271f15", "--text-press", "d8b477", "--text-press-sp", "d8b477"]   # ~24 mm three-finger swipe
TAP_MS = 300
TAP_PX = 22
HOLD_MS = 500
SCROLL_DIV = 25.0
TAPDRAG_MS = 220        # after a 1-finger tap: a new touch within this window starts tap-and-drag (single tap clicks after it)
MOM_MIN = 1500.0        # momentum starts if lift-off scroll speed >= this (v120 units/s, 120 = one wheel notch)
MOM_MAX = 14000.0
MOM_STOP = 250.0
MOM_DECAY = 0.93        # speed factor per 16 ms frame
MOM_MAX_S = 2.5
PINCH_START = 70        # finger-distance change (touch units) needed to enter pinch mode
PINCH_STEP = 110        # finger-distance change per zoom step (Firefox: 1 step = 10%)

RUNTIME_DIR = os.environ.get("XDG_RUNTIME_DIR") or os.path.expanduser("~/.cache")
LOG_DIR = os.path.join(RUNTIME_DIR, "claw-log")
LOG_PATH = os.path.join(LOG_DIR, "claw-touchpad.log")
LOCK_PATH = os.path.join(RUNTIME_DIR, "claw-touchpad.lock")
AMX_PROFILE = "/home/claw/.config/antimicrox/browser-claw.gamecontroller.amgp"
# Trackpad/keyboard mode runs while Firefox is open.
BROWSER_COMMS = {"firefox", "firefox-bin", "GeckoMain"}

os.environ.setdefault("XDG_RUNTIME_DIR", "/run/user/1000")
os.environ.setdefault("WAYLAND_DISPLAY", "wayland-0")
os.environ.setdefault("DISPLAY", ":0")


def log(*args):
    msg = f"{time.strftime('%Y-%m-%d %H:%M:%S')} [claw-touchpad] " + " ".join(str(a) for a in args)
    try:
        os.makedirs(LOG_DIR, mode=0o700, exist_ok=True)
        os.chmod(LOG_DIR, 0o700)
        limit = 256 * 1024
        data = (msg + "\n").encode()[:limit]
        with os.fdopen(os.open(LOG_PATH, os.O_CREAT | os.O_APPEND | os.O_WRONLY, 0o600), "ab") as f:
            os.fchmod(f.fileno(), 0o600)
            if os.fstat(f.fileno()).st_size + len(data) > limit:
                f.truncate(0)
            f.write(data)
    except OSError:
        pass


def drain_touch(fd):
    drained = False
    try:
        while os.read(fd, 4096):
            drained = True
    except BlockingIOError:
        return drained
    raise OSError(errno.ENODEV, "touchscreen closed")


def read_mt_slots(device, codes=(e.ABS_MT_TRACKING_ID, e.ABS_MT_POSITION_X, e.ABS_MT_POSITION_Y)):
    info = device.absinfo(e.ABS_MT_SLOT)
    nslots = info.max + 1
    # EVIOCGMTSLOTS: _IOC(_IOC_READ, 'E', 0x0a, sizeof(code + slot values))
    request = (2 << 30) | (4 * (1 + nslots) << 16) | (ord("E") << 8) | 0x0a
    axes = []
    for code in codes:
        buf = (ctypes.c_int32 * (1 + nslots))(code)
        fcntl.ioctl(device.fd, request, buf, True)
        axes.append(buf[1:])
    return info.value, zip(*axes)


def find_touchscreen(retries=10, delay=0.25):
    for attempt in range(retries):
        for p in sorted(evdev.list_devices()):
            try:
                with open(f"/sys/class/input/{os.path.basename(p)}/device/name") as name:
                    if name.read().strip() in ("claw-osk-touch", "claw-touchpad"):
                        continue
                d = evdev.InputDevice(p)
                if d.name.startswith("NVTK0603"):
                    return d
                d.close()
            except OSError:
                continue
        if attempt + 1 < retries:
            time.sleep(delay)
    return None


def run_user_cmd(cmd_list, env_extra=None):
    env = os.environ.copy()
    env["XDG_RUNTIME_DIR"] = "/run/user/1000"
    env.setdefault("WAYLAND_DISPLAY", "wayland-0")
    env["DISPLAY"] = ":0"
    if env_extra:
        env.update(env_extra)
    try:
        if os.getuid() == 0:
            sh_cmd = "export XDG_RUNTIME_DIR=/run/user/1000 DISPLAY=:0; "
            if env_extra:
                for k, v in env_extra.items():
                    sh_cmd += f"export {k}={v}; "
            sh_cmd += " ".join(cmd_list)
            return subprocess.run(["su", "claw", "-c", sh_cmd], env=env, capture_output=True, text=True, timeout=3)
        return subprocess.run(cmd_list, env=env, capture_output=True, text=True, timeout=3)
    except Exception as ex:
        log("cmd err:", cmd_list, ex)
        return None


def show_cursor():
    # Warp onto DP-1 (layout 0,0; wlroots clamps to the nearest output) and centre it; motion also unhides the labwc cursor.
    run_user_cmd(["wlrctl", "pointer", "move", "-20000", "-20000"])
    run_user_cmd(["wlrctl", "pointer", "move", "960", "540"])


def hide_cursor():
    run_user_cmd(["wtype", "-M", "alt", "-M", "logo", "-k", "h", "-m", "alt", "-m", "logo"])


PANEL_HELPER = "/usr/local/sbin/claw-touch-panel"
PANEL_STATE = "/run/claw-touch-panel.state"


def panel(arg, timeout=20):
    """Light/unlight the internal panel; touch (TDDI) only works while it is lit."""
    try:
        r = subprocess.run([PANEL_HELPER, arg], capture_output=True, text=True, timeout=timeout)
        log(f"panel {arg}: rc={r.returncode} {r.stdout.strip()} {r.stderr.strip()}")
        return r.returncode
    except Exception as ex:
        log(f"panel {arg} failed: {ex}")
        return 1


def panel_backlight(arg):
    try:
        result = subprocess.run([PANEL_HELPER, arg], capture_output=True, text=True, timeout=3)
    except (OSError, subprocess.TimeoutExpired) as ex:
        log(f"panel {arg} failed: {ex}")
        return False
    if result.returncode:
        log(f"panel {arg} failed: rc={result.returncode} {result.stderr.strip()}")
    else:
        log("eDP-1 backlight dimmed (idle)" if arg == "dim" else "eDP-1 backlight woken")
    return result.returncode == 0


_app_pid = None


EDP_ENABLED = "/sys/class/drm/card0-eDP-1/enabled"


def edp_enabled():
    try:
        with open(EDP_ENABLED) as f:
            return f.read().strip() == "enabled"
    except OSError:
        return False


stopping = False
defer_exit = False


def panel_on_fast(wl, dispatch_wayland):
    """Run the panel helper, but start the eDP-1 keyboard as soon as the panel output is up,
    not after the slower touch-driver rebind finishes. Event-based: waits on the helper's stdout (EOF = exit)
    and on the Wayland eDP-1 output appearing; the 20 s deadline is only a hang guard."""
    global defer_exit
    proc = None
    try:
        defer_exit = True
        try:
            proc = subprocess.Popen([PANEL_HELPER, "on"], stdout=subprocess.PIPE,
                                    stderr=subprocess.DEVNULL, text=True)
        except Exception as ex:
            log(f"panel on failed: {ex}")
            return 1
        defer_exit = False
        if stopping:
            return 1
        return wait_for_panel(proc, wl, dispatch_wayland)
    finally:
        defer_exit = True
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=0.5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        defer_exit = False
        if stopping:
            sys.exit(0)


def wait_for_panel(proc, wl, dispatch_wayland):
    t0 = time.monotonic()
    osk_done = False

    def try_osk():
        nonlocal osk_done
        if not osk_done and edp_enabled():
            global osk_last
            osk_last = 0.0
            ensure_osk()
            osk_done = True
            log(f"eDP-1 keyboard started {(time.monotonic() - t0) * 1000:.0f} ms after panel on")

    try_osk()
    out_fd = proc.stdout.fileno()
    out_chunks = []
    while time.monotonic() - t0 < 20:
        if stopping:
            return 1
        fds = [out_fd] + ([wl] if wl is not None else [])
        r, _, _ = select.select(fds, [], [], max(0.0, 20 - (time.monotonic() - t0)) if wl is not None else 0.02)
        if wl is not None and wl in r:
            if not dispatch_wayland():
                wl = None
            elif "eDP-1" in wl.output_names():
                try_osk()
        elif wl is None:
            try_osk()
        if out_fd in r:
            chunk = os.read(out_fd, 4096)
            if not chunk:
                break
            out_chunks.append(chunk.decode(errors="replace"))
    try_osk()
    try:
        _o, err = proc.communicate(timeout=5)
    except subprocess.TimeoutExpired:
        return 1
    out = "".join(out_chunks)
    log(f"panel on: rc={proc.returncode} {out.strip()} {(err or '').strip()} ({(time.monotonic() - t0) * 1000:.0f} ms)")
    return proc.returncode


def process_alive(pid):
    with open(f"/proc/{pid}/status", encoding="utf-8", errors="ignore") as f:
        for line in f:
            if line.startswith("State:"):
                return line.split()[1] not in ("Z", "X", "x")
    return False


def firefox_running():
    """True while a browser-mode app (Firefox) runs."""
    global _app_pid
    if _app_pid is not None:
        try:
            with open(f"/proc/{_app_pid}/comm", "r", encoding="utf-8", errors="ignore") as f:
                if f.read().strip() in BROWSER_COMMS and process_alive(_app_pid):
                    return True
        except OSError:
            pass
        _app_pid = None
    try:
        for pid in os.listdir("/proc"):
            if not pid.isdigit():
                continue
            try:
                with open(f"/proc/{pid}/comm", "r", encoding="utf-8", errors="ignore") as f:
                    if f.read().strip() in BROWSER_COMMS and process_alive(pid):
                        _app_pid = int(pid)
                        return True
            except OSError:
                continue
    except OSError:
        pass
    return False


def uses_browser_profile(pid):
    with open(f"/proc/{pid}/cmdline", "rb") as f:
        args = f.read().split(b"\0")
    profile = os.fsencode(AMX_PROFILE)
    return profile in args or b"--profile=" + profile in args


def antimicrox_running():
    try:
        for pid in os.listdir("/proc"):
            if not pid.isdigit():
                continue
            try:
                with open(f"/proc/{pid}/comm", "r", encoding="utf-8", errors="ignore") as f:
                    if f.read().strip() != "antimicrox" or not process_alive(pid):
                        continue
                if uses_browser_profile(pid):
                    return True
            except OSError:
                continue
    except OSError:
        pass
    return False


amx_proc = None


def ensure_antimicrox():
    global amx_proc
    if amx_proc is not None and amx_proc.poll() is None:
        return
    if antimicrox_running():
        return
    if not os.path.exists(AMX_PROFILE):
        return
    try:
        env = os.environ.copy()
        env["XDG_RUNTIME_DIR"] = "/run/user/1000"
        env.setdefault("WAYLAND_DISPLAY", "wayland-0")
        env["DISPLAY"] = env.get("DISPLAY") or ":0"
        env["QT_QPA_PLATFORM"] = "xcb"
        cmd = [
            "antimicrox",
            "--hidden",
            "--eventgen",
            "uinput",
            "--profile",
            AMX_PROFILE,
            "--log-level",
            "info",
            "--log-file",
            "/tmp/antimicrox-browser.log",
        ]
        if os.getuid() == 0:
            amx_proc = subprocess.Popen(
                ["su", "claw", "-c", " ".join(cmd)],
                env=env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        else:
            amx_proc = subprocess.Popen(
                cmd,
                env=env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        log("started antimicrox pid=", amx_proc.pid)
    except Exception as ex:
        log("failed to start antimicrox:", ex)


osk_proc = None
osk_last = 0.0


def ensure_osk():
    global osk_proc
    if not edp_enabled():
        return
    if osk_proc is not None and osk_proc.poll() is None:
        return
    if not os.path.exists(OSK_BIN):
        return
    global osk_last
    if time.monotonic() - osk_last < 5.0:
        return
    osk_last = time.monotonic()
    try:
        osk_proc = subprocess.Popen([OSK_BIN] + OSK_ARGS, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        log("started on-screen keyboard on eDP-1 pid=", osk_proc.pid)
    except Exception as ex:
        log("osk start failed:", ex)
        osk_proc = None


OSK_STATE = "/run/user/1000/claw-osk-edp.json"
OSK_FIFO = "/run/user/1000/claw-osk-edp.fifo"


def osk_visible():
    try:
        with open(OSK_STATE) as f:
            return '"visible":true' in f.read()
    except OSError:
        return True


def osk_in_zone(y):
    try:
        with open(OSK_STATE) as f:
            top = '"top":true' in f.read()
    except OSError:
        top = False
    return y < OSK_H if top else y >= OSK_ZONE_Y


def nudge_pointer(ui):
    # Any relative motion unhides the labwc cursor on the projector without moving it.
    try:
        ui.write(e.EV_REL, e.REL_X, 1); ui.syn()
        ui.write(e.EV_REL, e.REL_X, -1); ui.syn()
    except Exception:
        pass


def osk_command(cmd):
    try:
        fd = os.open(OSK_FIFO, os.O_WRONLY | os.O_NONBLOCK)
        try:
            data = (cmd + "\n").encode()
            return os.write(fd, data) == len(data)
        finally:
            os.close(fd)
    except OSError as ex:
        log("osk command failed:", ex)
        return False


MAIN_KBD_FLAG = "/run/user/1000/claw-sdl-keyboard.suppress"
MAIN_KBD_FIFO = "/run/user/1000/claw-sdl-keyboard.fifo"


def suppress_main_keyboard(on):
    """Keep the launcher's own keyboard off the main screen while the browser trackpad runs."""
    try:
        if on:
            with open(MAIN_KBD_FLAG + ".tmp", "w") as f:
                f.write(str(os.getpid()))
            os.replace(MAIN_KBD_FLAG + ".tmp", MAIN_KBD_FLAG)
            fd = os.open(MAIN_KBD_FIFO, os.O_WRONLY | os.O_NONBLOCK)
            try:
                os.write(fd, b"hide\n")
            finally:
                os.close(fd)
            log("main-screen keyboard suppressed")
        elif os.path.exists(MAIN_KBD_FLAG):
            os.unlink(MAIN_KBD_FLAG)
            log("main-screen keyboard allowed again")
    except OSError as ex:
        log("main keyboard suppress", on, "failed:", ex)


def stop_osk():
    global osk_proc
    if osk_proc is not None:
        if osk_proc.poll() is None:
            osk_proc.terminate()
            try:
                osk_proc.wait(timeout=2)
            except Exception:
                osk_proc.kill()
        log("stopped on-screen keyboard")
    osk_proc = None


def stop_antimicrox():
    global amx_proc
    if amx_proc is not None:
        if amx_proc.poll() is None:
            try:
                amx_proc.terminate()
                amx_proc.wait(timeout=2)
            except Exception:
                try:
                    amx_proc.kill()
                except Exception:
                    pass
        log("stopped child antimicrox")
        amx_proc = None
    # Stray browser-profile antimicrox: signal it by exact pid, never by a pkill -f pattern.
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open(f"/proc/{pid}/comm") as f:
                if f.read().strip() != "antimicrox" or not process_alive(pid):
                    continue
            if not uses_browser_profile(pid):
                continue
            os.kill(int(pid), signal.SIGTERM)
            log("stopped stray antimicrox pid=", pid)
        except (OSError, ValueError):
            continue


lock_file = None


def acquire_lock():
    global lock_file
    try:
        os.makedirs(os.path.dirname(LOCK_PATH), mode=0o700, exist_ok=True)
        fd = os.open(LOCK_PATH, os.O_CREAT | os.O_RDWR, 0o600)
        lock_file = os.fdopen(fd, "r+")
        os.fchmod(fd, 0o600)
    except OSError as ex:
        log("lock open failed:", ex)
        time.sleep(2.0)
        sys.exit(1)
    # Block until any other instance exits, so restart loops never spin.
    fcntl.flock(lock_file.fileno(), fcntl.LOCK_EX)


def main():
    acquire_lock()
    stack = ExitStack()
    try:
        run_touchpad(stack)
    finally:
        stack.close()


def run_touchpad(stack):
    d = touch_ui = None
    trackpad_mode = False

    def shutdown_panel():
        if trackpad_mode or os.path.exists(PANEL_STATE):
            panel("off", timeout=2)

    ui = MuteUI(UInput(
        {
            e.EV_REL: [e.REL_X, e.REL_Y, e.REL_WHEEL, e.REL_HWHEEL, e.REL_WHEEL_HI_RES, e.REL_HWHEEL_HI_RES],
            e.EV_KEY: [e.BTN_LEFT, e.BTN_RIGHT, e.BTN_MIDDLE, e.KEY_LEFTALT, e.KEY_LEFTCTRL, e.KEY_LEFT, e.KEY_RIGHT],
        },
        name="claw-touchpad",
    ))
    stack.callback(shutdown_panel)  # ExitStack runs this last, after uinput closes.
    stack.callback(ui.real.close)
    # Keyboard-strip touches go to the eDP-1 keyboard as FIFO commands (tdown/tmove/tup), never through
    # the compositor: a compositor touch on eDP-1 warped the shared pointer off the projector (bug 2026-11-02).
    kslots = {}      # Active fingers on the keyboard strip
    osk_dirty = False
    osk_primary = [None]
    pending_osk_releases = set()
    pending_osk_taps = []
    osk_tap_proc = None
    pending_osk_show = False
    osk_show_proc = None
    osk_retry_at = None
    osk_release_proc = None
    osk_release_touch = None

    def send_osk_motion(k):
        coords = (k["x"], k["y"])
        if k.get("sent") != coords:
            if not osk_command(f"tmove {k['x']} {k['y']}"):
                return False
            k["sent"] = coords
        return True

    def flush_osk_releases():
        nonlocal osk_retry_at, osk_release_proc, osk_release_touch
        while pending_osk_releases:
            if osk_release_proc is osk_proc and osk_proc is not None and osk_proc.poll() is None:
                if not send_osk_motion(osk_release_touch) or not osk_command("tup"):
                    osk_retry_at = time.monotonic() + 0.05
                    return False
            pending_osk_releases.pop()
        osk_release_proc = osk_release_touch = None
        return True

    def release_osk_primary():
        nonlocal osk_release_proc, osk_release_touch
        if osk_primary[0] is not None:
            osk_release_touch = kslots.pop(osk_primary[0])
            pending_osk_releases.add(osk_primary[0])
            osk_release_proc = osk_proc
            osk_primary[0] = None
        flush_osk_releases()

    def osk_flush():
        nonlocal osk_dirty, osk_retry_at, pending_osk_show
        osk_retry_at = None
        if pending_osk_show:
            if osk_proc is not osk_show_proc or osk_proc.poll() is not None or osk_command("show"):
                pending_osk_show = False
            else:
                osk_retry_at = time.monotonic() + 0.05
        # tup has no slot ID, so it must precede the next tdown.
        if pending_osk_releases and not flush_osk_releases():
            return
        if pending_osk_taps and (osk_tap_proc is not osk_proc or osk_tap_proc.poll() is not None):
            pending_osk_taps.clear()
        while pending_osk_taps and osk_primary[0] is None:
            _, x, y = pending_osk_taps[0]
            # One atomic FIFO write prevents a retry from repeating tdown.
            if not osk_command(f"tdown {x} {y}\ntup"):
                osk_retry_at = time.monotonic() + 0.05
                return
            pending_osk_taps.pop(0)
        if not osk_dirty:
            return
        osk_dirty = False
        for sl, k in kslots.items():
            if k.get("mute"):
                continue
            prim = osk_primary[0] == sl
            if k["new"]:
                if osk_primary[0] is None:
                    if not osk_command(f"tdown {k['x']} {k['y']}"):
                        osk_dirty = True
                        osk_retry_at = time.monotonic() + 0.05
                        continue
                    osk_primary[0] = sl
                    k["sent"] = (k["x"], k["y"])
                k["new"] = False
                continue
            if prim and not send_osk_motion(k):
                osk_dirty = True
                osk_retry_at = time.monotonic() + 0.05

    def osk_release_all():
        nonlocal osk_dirty
        release_osk_primary()
        kslots.clear()
        osk_dirty = False

    def stop_and_reset_osk():
        nonlocal osk_dirty, pending_osk_show, osk_retry_at, osk_was_visible
        nonlocal osk_release_proc, osk_release_touch, osk_tap_proc, osk_show_proc
        stop_osk()
        ignored_slots.update((sl, k["id"]) for sl, k in kslots.items() if sl in active_slots)
        osk_primary[0] = None
        kslots.clear()
        pending_osk_releases.clear()
        pending_osk_taps.clear()
        osk_dirty = pending_osk_show = osk_was_visible = False
        osk_retry_at = osk_release_proc = osk_release_touch = osk_tap_proc = osk_show_proc = None

    cur = 0

    panel_idle = PanelBacklightIdle()
    browser_cursor = BrowserCursorIdle()
    pointer_devices = {}
    controller_pointer = False
    slots = {}
    t0 = 0.0
    max_dist = 0.0
    maxf = 0
    moving = False
    dragging = False
    scrolled = False
    scroll_acc = 0.0
    rem_x = 0.0
    rem_y = 0.0
    total_dx = 0
    total_dy = 0
    move_events = 0
    last_check = 0.0
    raw_x = raw_y = 0.0
    hs_acc = [0, 0]
    swipe_dx = 0
    swiped = False
    mt_last = {}         # Last physical coordinates, including while routing to the OSK.
    mt_slot = cur
    active_slots = set()
    forwarded = {}       # Virtual slot -> tracking ID, independent of physical resync.
    in_frame = False
    ignored_slots = {}    # Recovered non-trackpad contacts, keyed by slot until lift or replacement.
    dropped = False
    monotonic_events = False
    snap_before = snap_after = None
    pending_tap = 0.0    # time of a deferred 1-finger tap click (0 = none)
    gesture_now = time.monotonic()
    tapdrag = False      # current touch is the second touch of tap-and-drag (left button held)
    tapdrag_canceled = False
    scroll_hist = []     # (t, idx, v120) of recent two-finger scroll output, for momentum
    mom = None           # {"v": [vx, vy], "t": last, "t0": start} while momentum scrolling
    two_mode = None      # None / "scroll" / "pinch" for the current 2-finger gesture
    pd0 = None           # finger distance at start of 2-finger gesture
    pinch_ref = 0.0
    c0 = None            # centroid at start of 2-finger gesture
    prev_centroid = None

    def emit_scroll(idx, v120):
        if not ui.muted:
            browser_cursor.motion(time.monotonic())
        hs_acc[idx] += v120
        ui.write(e.EV_REL, e.REL_WHEEL_HI_RES if idx == 1 else e.REL_HWHEEL_HI_RES, v120)
        notches = int(hs_acc[idx] / 120)
        if notches:
            ui.write(e.EV_REL, e.REL_WHEEL if idx == 1 else e.REL_HWHEEL, notches)
            hs_acc[idx] -= notches * 120
        ui.syn()

    def zoom_step(direction):
        if not ui.muted:
            browser_cursor.motion(time.monotonic())
        ui.write(e.EV_KEY, e.KEY_LEFTCTRL, 1)
        ui.syn()
        ui.write(e.EV_REL, e.REL_WHEEL_HI_RES, 120 * direction)
        ui.write(e.EV_REL, e.REL_WHEEL, direction)
        ui.syn()
        ui.write(e.EV_KEY, e.KEY_LEFTCTRL, 0)
        ui.syn()
        log(f"gesture: pinch zoom {'in' if direction > 0 else 'out'}")

    def init_slot(cur):
        # Called once both start coordinates of a new contact are known.
        nonlocal pending_tap, tapdrag, tapdrag_canceled, dragging, osk_dirty, maxf
        nonlocal pending_osk_show, osk_show_proc, osk_retry_at
        nonlocal two_mode, pd0, prev_centroid
        s = slots[cur]
        if osk_proc is not None and osk_in_zone(s["y0"]) and osk_proc.poll() is None:
            # Finger started on the keyboard strip: hand it to the on-screen keyboard.
            slots.pop(cur, None)
            if not slots:
                finish_gesture(allow_tap=False)
            kslots[cur] = {"x": s["x0"], "y": s["y0"], "id": s["id"], "new": True}
            if not osk_visible():
                # Keyboard hidden (B): this touch only brings it back.
                kslots[cur]["mute"] = True
                pending_osk_show = not osk_command("show")
                if pending_osk_show:
                    osk_show_proc = osk_proc
                    osk_retry_at = time.monotonic() + 0.05
                log("touch on keyboard strip: showing eDP-1 keyboard")
            osk_dirty = True
        else:
            s["trackpad"] = True
            two_mode = pd0 = prev_centroid = None
            scroll_hist.clear()
            maxf = max(maxf, sum(slot.get("trackpad", False) for slot in slots.values()))
            if maxf >= 2 and dragging:
                ui.write(e.EV_KEY, e.BTN_LEFT, 0)
                ui.syn()
                dragging = False
                tapdrag_canceled = tapdrag
            if (pending_tap and len(slots) == 1 and maxf == 1 and not dragging
                    and t0 < pending_tap + TAPDRAG_MS / 1000.0):
                pending_tap = 0.0
                tapdrag = True
                ui.write(e.EV_REL, e.REL_X, 1); ui.syn()
                ui.write(e.EV_REL, e.REL_X, -1); ui.syn()
                ui.write(e.EV_KEY, e.BTN_LEFT, 1)
                ui.syn()
                dragging = True
                if not ui.muted:
                    browser_cursor.motion(time.monotonic())
                log("gesture: tap_drag_start (button held)")
            if move_events == 0:
                log(f"touch pos init: slot={cur} x0={s['x0']} y0={s['y0']}")

    def click(btn, label):
        # A 1px nudge first makes sure the compositor gives pointer focus to the surface under the cursor.
        ui.write(e.EV_REL, e.REL_X, 1)
        ui.syn()
        ui.write(e.EV_REL, e.REL_X, -1)
        ui.syn()
        time.sleep(0.02)
        ui.write(e.EV_KEY, btn, 1)
        ui.syn()
        time.sleep(0.06)  # some web players (Prime Video) ignore very short presses
        ui.write(e.EV_KEY, btn, 0)
        ui.syn()
        if not ui.muted:
            browser_cursor.motion(time.monotonic())
        log(f"gesture: {label}")

    def expire_tap(ts):
        nonlocal pending_tap
        if pending_tap and ts >= pending_tap + TAPDRAG_MS / 1000.0:
            pending_tap = 0.0
            if trackpad_mode:
                click(e.BTN_LEFT, "left_click (1-finger tap)")

    def finish_gesture(allow_tap):
        nonlocal dragging, moving, scrolled, rem_x, rem_y, raw_x, raw_y, pending_tap, tapdrag, tapdrag_canceled, mom
        now_f = gesture_now
        dt_ms = (now_f - t0) * 1000.0
        action = "none"
        if allow_tap and dragging and tapdrag and not moving and dt_ms < TAP_MS and max_dist < TAP_PX:
            # Second quick tap without movement: finish the first click, then click again = double click.
            ui.write(e.EV_KEY, e.BTN_LEFT, 0)
            ui.syn()
            dragging = False
            time.sleep(0.03)
            click(e.BTN_LEFT, "double_click (double tap)")
            action = "double_click"
        elif dragging:
            ui.write(e.EV_KEY, e.BTN_LEFT, 0)
            ui.syn()
            dragging = False
            action = "tap_drag_end" if tapdrag else "drag_end"
        elif two_mode == "pinch":
            action = "pinch"
        elif swiped:
            action = "swipe"
        elif allow_tap and not tapdrag and not tapdrag_canceled and not moving and not scrolled and dt_ms < TAP_MS and max_dist < TAP_PX:
            if maxf == 2:
                click(e.BTN_RIGHT, "right_click (2-finger tap)")
                action = "right_click"
            elif maxf == 1:
                # Deferred: a new touch within TAPDRAG_MS turns this into tap-and-drag / double tap.
                pending_tap = now_f
                action = "tap_pending"
        elif moving:
            action = "pointer_move"
        elif scrolled:
            action = "scroll"
            recent = [h for h in scroll_hist if now_f - h[0] <= 0.10]
            if recent and now_f - recent[-1][0] <= 0.06:
                span = max(0.03, recent[-1][0] - recent[0][0] + 0.012)
                v = [0.0, 0.0]
                for _t, i, val in recent:
                    v[i] += val
                v = [max(-MOM_MAX, min(MOM_MAX, x / span)) for x in v]
                if max(abs(v[0]), abs(v[1])) >= MOM_MIN:
                    mom = {"v": v, "t": now_f, "t0": now_f, "a": [0.0, 0.0]}
                    action = f"scroll+momentum v=({v[0]:.0f},{v[1]:.0f})"
        scroll_hist.clear()
        tapdrag = False
        tapdrag_canceled = False
        log(
            f"touch up (all lifted): dur_ms={dt_ms:.0f} maxf={maxf} max_dist={max_dist:.1f} "
            f"moves={move_events} total_dx={total_dx} total_dy={total_dy} action={action}"
        )
        moving = False
        scrolled = False
        rem_x = 0.0
        rem_y = 0.0

    def cleanup():
        refresh_pointer_devices(pointer_devices, False)
        try:
            ui.real.write(e.EV_KEY, e.BTN_LEFT, 0)
            ui.real.write(e.EV_KEY, e.KEY_LEFTCTRL, 0)
            ui.real.syn()
        except Exception:
            pass
        suppress_main_keyboard(False)
        if not firefox_running():
            hide_cursor()
        log("stopped")

    def lift_missing(contacts):
        for sl, tid in forwarded.items():
            if contacts.get(sl) != tid:
                touch_ui.write(e.EV_ABS, e.ABS_MT_SLOT, sl)
                touch_ui.write(e.EV_ABS, e.ABS_MT_TRACKING_ID, -1)
        touch_ui.write(e.EV_KEY, e.BTN_TOUCH, int(bool(contacts)))

    def sync_touch(contacts):
        # Restore omitted axes and the selected slot after a gap in passthrough.
        lift_missing(contacts)
        for sl, (x, y) in mt_last.items():
            touch_ui.write(e.EV_ABS, e.ABS_MT_SLOT, sl)
            if sl in contacts and forwarded.get(sl) != contacts[sl]:
                touch_ui.write(e.EV_ABS, e.ABS_MT_TRACKING_ID, contacts[sl])
            touch_ui.write(e.EV_ABS, e.ABS_MT_POSITION_X, x)
            touch_ui.write(e.EV_ABS, e.ABS_MT_POSITION_Y, y)
        touch_ui.write(e.EV_ABS, e.ABS_MT_SLOT, mt_slot)
        touch_ui.syn()
        forwarded.clear()
        forwarded.update(contacts)

    def close_touchscreen():
        nonlocal d, touch_ui
        try:
            if touch_ui is not None:
                try:
                    if forwarded or (in_frame and not trackpad_mode):
                        lift_missing({})
                        touch_ui.syn()
                finally:
                    touch_ui.close()
                    touch_ui = None
        finally:
            forwarded.clear()
            if d is not None:
                d.close()  # Closing the physical fd releases its lifetime grab.
                d = None

    def release_touchscreen():
        close_touchscreen()
        if panel_idle.dimmed and not os.path.exists(PANEL_STATE):
            panel_backlight("wake")

    stack.callback(cleanup)
    stack.callback(release_touchscreen)
    stack.callback(stop_and_reset_osk)
    stack.callback(stop_antimicrox)

    def request_exit(*_args):
        global stopping
        stopping = True
        if not defer_exit:
            sys.exit(0)

    signal.signal(signal.SIGTERM, request_exit)
    signal.signal(signal.SIGINT, request_exit)
    if not firefox_running():
        hide_cursor()

    # ---------------- event sources ----------------
    wl_flags = {"dirty": True, "edp_removed": False, "edp_added": False}

    def on_output(name, present):
        wl_flags["dirty"] = True
        if name == "eDP-1":
            wl_flags["edp_added" if present else "edp_removed"] = True
        log(f"wayland: output {name} {'added' if present else 'removed'}")

    def on_toplevel(kind, app_id, title, active):
        if app_id in APP_IDS or active or kind in ("closed", "agy_removed", "focus"):
            wl_flags["dirty"] = True

    wl = None
    wl_retry_at = None

    def connect_wayland():
        nonlocal wl, wl_retry_at
        try:
            wl = WaylandWatch(on_output, on_toplevel)
            wl_retry_at = None
            wl_flags["dirty"] = True
        except OSError as ex:
            wl_retry_at = time.monotonic() + 2.0
            log("Wayland unavailable, retrying in 2 s:", ex)

    def dispatch_wayland():
        nonlocal wl, wl_retry_at
        try:
            if wl.dispatch():
                return True
        except OSError as ex:
            log("Wayland disconnected:", ex)
        wl.sock.close()
        wl = None
        wl_retry_at = time.monotonic() + 2.0
        wl_flags.update(dirty=True, edp_removed=False, edp_added=False)
        return False

    connect_wayland()
    ino = None
    ino_retry_at = None

    def close_input_watch():
        nonlocal ino
        if ino is not None:
            os.close(ino.fd)
            ino = None

    stack.callback(close_input_watch)

    def read_input_watch():
        nonlocal ino_retry_at
        events = ino.read()
        if any(mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF) for _, mask, _ in events):
            close_input_watch()
            ino_retry_at = time.monotonic() + 2.0
        return events

    def watch_input():
        nonlocal ino, ino_retry_at
        try:
            ino = Inotify()
            ino.watch("/dev/input", IN_CREATE | IN_MOVED_TO | IN_ATTRIB | IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF)
        except OSError as ex:
            close_input_watch()
            ino_retry_at = time.monotonic() + 2.0
            log("WARNING inotify unavailable:", ex)
            return
        ino_retry_at = None
        try:
            ino.watch(os.path.dirname(OSK_STATE), IN_MOVED_TO | IN_CLOSE_WRITE)
        except OSError as ex:
            log("WARNING keyboard state watch unavailable:", ex)

    watch_input()
    app_pidfd = [None, None]     # [fd, pid]
    kid_pidfd = {"osk": [None, None], "amx": [None, None]}
    respawn_at = {"osk": 0.0, "amx": 0.0}
    amx_last = [0.0]
    app_on = False
    panel_retry_at = None
    open_retry_at = None
    pending_mode = False
    pointer_mode = None
    native_browser_touch = False
    osk_was_visible = False

    def track(slot, pid):
        if slot[1] == pid and (pid is None or slot[0] is not None):
            return
        if slot[0] is not None:
            try:
                os.close(slot[0])
            except OSError:
                pass
        slot[0], slot[1] = (pidfd(pid) if pid else None), pid

    def reset_gesture():
        nonlocal pending_tap, mom, tapdrag, tapdrag_canceled, dragging
        pending_tap = 0.0
        mom = None
        tapdrag = tapdrag_canceled = False
        if dragging:
            ui.real.write(e.EV_KEY, e.BTN_LEFT, 0)
            ui.real.syn()
            dragging = False

    def set_mode(want_trackpad):
        nonlocal trackpad_mode, pending_mode, cur
        pending_mode = want_trackpad != trackpad_mode
        if not pending_mode or active_slots or dropped or in_frame:
            return
        reset_gesture()
        slots.clear()
        osk_release_all()
        cur = mt_slot
        trackpad_mode = want_trackpad
        pending_mode = False
        ui.muted = not trackpad_mode
        if not trackpad_mode and touch_ui is not None:
            sync_touch({})
        log(f"trackpad mode={trackpad_mode}")

    def reopen_device(why):
        nonlocal d, touch_ui, cur, mt_slot, dropped, monotonic_events, snap_before, snap_after
        nonlocal open_retry_at, in_frame
        log(f"reopening touchscreen: {why}")
        close_touchscreen()
        reset_gesture()
        slots.clear()
        osk_release_all()
        ignored_slots.clear()
        if active_slots:
            active_slots.clear()
            panel_idle.release(time.monotonic())
        dropped = in_frame = False
        snap_before = snap_after = None
        mt_last.clear()
        d = find_touchscreen(retries=1)
        open_retry_at = time.monotonic() + 1.0
        if d is None:
            return False
        try:
            try:
                fcntl.ioctl(d.fd, 0x400445a0, struct.pack("i", time.CLOCK_MONOTONIC))  # EVIOCSCLOCKID
                monotonic_events = True
            except OSError:
                monotonic_events = False
            _, ids = read_mt_slots(d, (e.ABS_MT_TRACKING_ID,))
            if any(tid >= 0 for (tid,) in ids):
                close_touchscreen()
                open_retry_at = time.monotonic() + 0.1
                return False
            d.grab()
            drain_touch(d.fd)
            cur, contacts = read_mt_slots(d)
            mt_slot = cur
            for sl, (tid, x, y) in enumerate(contacts):
                if tid >= 0:  # A contact crossed the open boundary. Retry from idle.
                    close_touchscreen()
                    open_retry_at = time.monotonic() + 0.1
                    return False
                mt_last[sl] = [x, y]
            touch_ui = UInput.from_device(d, name="claw-osk-touch")
            if not trackpad_mode:
                sync_touch({})
        except (OSError, evdev.uinput.UInputError) as ex:
            log("touchscreen setup failed:", ex)
            close_touchscreen()
            return False
        open_retry_at = None
        log(f"touchscreen ready: {d.path}")
        return True

    def node_replaced():
        if d is None:
            return True
        try:
            return not os.path.samestat(os.stat(d.path), os.fstat(d.fd))
        except OSError:
            return True

    def check_kids(now):
        # Keyboard and antimicrox: respawn on exit (pidfd event), with a one-shot 5 s backoff deadline.
        if osk_proc is not None and osk_proc.poll() is not None:
            stop_and_reset_osk()
        if not app_on:
            return
        if now >= osk_last + 5.0 and osk_proc is None:
            ensure_osk()
        osk_alive = osk_proc is not None and osk_proc.poll() is None
        track(kid_pidfd["osk"], osk_proc.pid if osk_alive else None)
        external_active = wl is not None and has_external_output(wl.output_names())
        suppress = osk_alive and external_active and edp_enabled()
        if os.path.exists(MAIN_KBD_FLAG) != suppress:
            suppress_main_keyboard(suppress)
        if controller_pointer and now >= amx_last[0] + 5.0 and (amx_proc is None or amx_proc.poll() is not None):
            amx_last[0] = now
            ensure_antimicrox()
        track(kid_pidfd["amx"], amx_proc.pid if amx_proc is not None and amx_proc.poll() is None else None)
        for key, needed, last in (("osk", edp_enabled(), osk_last), ("amx", controller_pointer, amx_last[0])):
            if not needed or kid_pidfd[key][0] is not None:
                respawn_at[key] = 0.0
            elif respawn_at[key] <= now:
                respawn_at[key] = last + 5.0 if last + 5.0 > now else now + 5.0

    def refresh_pointers(active):
        refresh_pointer_devices(pointer_devices, active, exclude_paths=(
            d.path if d is not None else None,
            touch_ui.device.path if touch_ui is not None and touch_ui.device is not None else None,
            ui.device.path if ui.device is not None else None,
        ))

    def sync_osk_visibility():
        nonlocal osk_was_visible, pending_osk_show
        vis = osk_proc is not None and osk_visible()
        if vis == osk_was_visible:
            return
        osk_was_visible = vis
        pending_osk_show = False
        if vis:
            panel_idle.activity(time.monotonic(), held=bool(active_slots))
        if pointer_mode and not native_browser_touch and browser_cursor.deadline is not None:
            nudge_pointer(ui)
            browser_cursor.motion(time.monotonic())
        log(f"eDP-1 keyboard {'shown' if vis else 'hidden'}; trackpad mode={trackpad_mode}")

    def sync_state(reason):
        """Bring touch routing, panel, keyboard and pointer in line with app state."""
        nonlocal app_on, panel_retry_at, pointer_mode, native_browser_touch, controller_pointer
        ff = firefox_running()
        track(app_pidfd, _app_pid if ff else None)
        outs = wl.output_names() if wl is not None else set()
        external = has_external_output(outs)
        aid, title = wl.active() if wl is not None else (None, None)
        agy_open = wl is not None and AGY_APP_ID in wl.app_ids()
        app_running = ff or agy_open
        if app_running and app_on and external and (wl_flags["edp_removed"] or not edp_enabled()):
            # The display guard turns eDP-1 off when the projector re-handshakes (e.g. DRM video start);
            # the touch controller then goes silent. Re-light the panel.
            log("eDP-1 went off while the app is open; re-lighting it for touch")
            app_on = False
        wl_flags["edp_removed"] = False
        if app_running and not app_on:
            if panel_retry_at is not None and time.monotonic() < panel_retry_at:
                return
            t_open = time.monotonic()
            suppress_main_keyboard(False)
            panel_status = panel_on_fast(wl, dispatch_wayland)
            if panel_status not in (0, 3):  # 3 indicates a successful touch-driver rebind.
                panel_retry_at = time.monotonic() + 5.0
                return
            panel_retry_at = None
            if panel_status == 3 or node_replaced():
                log("touch driver rebound; reopening the device in-process")
                if not reopen_device("driver rebound") and ino is None:
                    panel_retry_at = time.monotonic() + 5.0
                    return
            if external and not edp_enabled():
                panel_retry_at = time.monotonic() + 5.0
                return
            app_on = True
            pointer_mode = None
            check_kids(time.monotonic())
            log(f"app open ({reason}) in {(time.monotonic() - t_open) * 1000:.0f} ms")
            # Panel startup dispatched Wayland events. Re-evaluate focus and outputs once.
            return sync_state("panel ready")
        elif not app_running and (app_on or panel_retry_at is not None or os.path.exists(PANEL_STATE)):
            panel_retry_at = None
            stop_and_reset_osk()
            set_mode(False)
            app_on = False
            pointer_mode = None
            native_browser_touch = False
            wl_flags["edp_added"] = False
            suppress_main_keyboard(False)
            stop_antimicrox()
            track(kid_pidfd["osk"], None)
            track(kid_pidfd["amx"], None)
            respawn_at["osk"] = respawn_at["amx"] = 0.0
            panel_idle.set_active(False, time.monotonic())
            browser_cursor.set_active(False, time.monotonic())
            refresh_pointers(False)
            panel("off")
            hide_cursor()
            log(f"app closed ({reason})")
            controller_pointer = False
            return
        edp_added = wl_flags["edp_added"]
        wl_flags["edp_added"] = False
        native_browser_touch = ff and not external and (wl is None or aid in BROWSER_APP_IDS)
        if not app_on:
            set_mode(False)
            return
        internal_keyboard = edp_enabled()
        check_kids(time.monotonic())
        if not internal_keyboard and osk_proc is not None:
            stop_and_reset_osk()
            track(kid_pidfd["osk"], None)
            respawn_at["osk"] = 0.0
        panel_idle.set_active(external and internal_keyboard, time.monotonic())
        on_site = wl is None or site_uses_pointer(aid, title, external)
        need_controller_pointer = controller_uses_pointer(aid, title)
        if need_controller_pointer != controller_pointer:
            controller_pointer = need_controller_pointer
            if need_controller_pointer:
                amx_last[0] = 0.0
                check_kids(time.monotonic())
            else:
                stop_antimicrox()
                track(kid_pidfd["amx"], None)
                respawn_at["amx"] = 0.0
        want_trackpad = on_site and touch_uses_trackpad(aid, external)
        was_trackpad = trackpad_mode
        set_mode(want_trackpad)
        watch_pointer = app_on and on_site
        browser_cursor.set_active(watch_pointer, time.monotonic())
        refresh_pointers(watch_pointer)
        if want_trackpad and (on_site != pointer_mode or not was_trackpad or edp_added):
            show_cursor()
            browser_cursor.motion(time.monotonic())
            log(f"pointer shown (website) [{reason}]")
        elif not on_site and on_site != pointer_mode:
            hide_cursor()
            log(f"pointer hidden (Browser Home / launcher) [{reason}]")
        pointer_mode = on_site
        sync_osk_visibility()

    reopen_device("startup")
    sync_state("start")
    if not app_on:
        hide_cursor()

    while True:
        now = time.monotonic()
        if osk_retry_at is not None and now >= osk_retry_at:
            osk_flush()
        if wl_retry_at is not None and now >= wl_retry_at:
            connect_wayland()
        if ino_retry_at is not None and now >= ino_retry_at:
            watch_input()
            if ino is not None and node_replaced() and reopen_device("input watch restored"):
                sync_state("input watch restored")
        if panel_retry_at is not None and now >= panel_retry_at:
            sync_state("panel retry")
        elif open_retry_at is not None and now >= open_retry_at:
            if reopen_device("open retry"):
                sync_state("touchscreen ready")
        elif wl is None:
            sync_state("fallback check")
        for k in ("osk", "amx"):
            if respawn_at[k] and now >= respawn_at[k]:
                respawn_at[k] = 0.0
                check_kids(now)

        # Schedule the hold deadline; fire it only after this tick's touch events.
        hold_due = 0.0
        if (trackpad_mode and len(slots) == 1 and maxf == 1 and not moving and not dragging
                and not scrolled and max_dist < TAP_PX):
            hold_due = t0 + HOLD_MS / 1000.0

        # Scroll momentum after a fast two-finger flick.
        if mom is not None:
            if not trackpad_mode or slots:
                mom = None
            else:
                dtm = now - mom["t"]
                if dtm >= 0.016:
                    mom["t"] = now
                    for i in (0, 1):
                        mom["a"][i] += mom["v"][i] * dtm
                        out = int(mom["a"][i])
                        if out:
                            mom["a"][i] -= out
                            emit_scroll(i, out)
                    f = MOM_DECAY ** (dtm / 0.016)
                    mom["v"] = [x * f for x in mom["v"]]
                    if max(abs(mom["v"][0]), abs(mom["v"][1])) < MOM_STOP or now - mom["t0"] > MOM_MAX_S:
                        log(f"momentum end after {(now - mom['t0']) * 1000:.0f} ms")
                        mom = None
        now_mono = time.monotonic()
        panel_idle.expired(now_mono, held=bool(active_slots))
        if browser_cursor.expired(now_mono, held=dragging):
            hide_cursor()
            log("pointer hidden (idle)")
        now = time.monotonic()
        delays = [due - now for due in (hold_due, osk_retry_at, respawn_at["osk"], respawn_at["amx"]) if due]
        delays.extend(due - now for due in (wl_retry_at, ino_retry_at, panel_retry_at, open_retry_at, panel_idle.deadline, browser_cursor.deadline) if due is not None)
        if pending_tap and not slots:
            delays.append(pending_tap + TAPDRAG_MS / 1000.0 - now)
        if mom is not None:
            delays.append(0.008)
        if wl is None:
            delays.append(0.5)
        timeout = max(0.0, min(delays)) if delays else None
        watched = list(pointer_devices.items())
        fds = [x for x in (d.fd if d is not None else None, wl, ino, app_pidfd[0],
                           kid_pidfd["osk"][0], kid_pidfd["amx"][0]) if x is not None]
        fds.extend(device.fd for _, device in watched)
        try:
            r, _, _ = select.select(fds, [], [], timeout)
        except (OSError, ValueError) as ex:
            reopen_device(f"select error: {ex}")
            sync_state("device back after select error")
            continue

        try:
            events = list(d.read()) if d is not None and d.fd in r else ()
        except BlockingIOError:
            events = ()
        except OSError as ex:
            if ex.errno in (errno.EAGAIN, errno.EWOULDBLOCK):
                continue
            reopen_device(f"read error: {ex}")
            sync_state("device back after read error")
            continue

        for ev in events:
            ev_ts = ev.sec + ev.usec * 1e-6 if monotonic_events else time.monotonic()
            gesture_now = ev_ts
            suppress_motion = False
            if snap_before is not None:
                if ev_ts < snap_before:
                    continue
                if snap_after is not None and ev_ts <= snap_after:
                    suppress_motion = True
                else:
                    snap_before = snap_after = None
            if dropped or (ev.type == e.EV_SYN and ev.code == e.SYN_DROPPED):
                if not dropped:
                    pad_ids = {sl: s["id"] for sl, s in slots.items() if s.get("trackpad")}
                dropped = True
                active_slots.clear()
                ignored_slots.clear()
                slots.clear()
                osk_release_all()
                mt_last.clear()
                pending_tap = 0.0
                tapdrag_canceled = tapdrag = moving = dragging = scrolled = False
                raw_x = raw_y = 0.0
                maxf = 0
                scroll_hist.clear()
                mom = None
                if trackpad_mode:
                    for btn in (e.BTN_LEFT, e.BTN_RIGHT, e.BTN_MIDDLE):
                        ui.real.write(e.EV_KEY, btn, 0)
                    ui.real.syn()
                # Discard queued events before taking the snapshot, then skip the rest of this batch.
                try:
                    drain_touch(d.fd)
                    snap_before = time.monotonic() if monotonic_events else None
                    mt_slot, contacts = read_mt_slots(d)
                    snap_after = time.monotonic() if monotonic_events else None
                    if not monotonic_events and drain_touch(d.fd):
                        # Events arrived during the snapshot. Refresh after discarding them.
                        mt_slot, contacts = read_mt_slots(d)
                except OSError as ex:
                    reopen_device(f"resync failed: {ex}")
                    break
                cur = mt_slot
                dropped = in_frame = False
                direct_ids = {}
                t0 = time.monotonic()
                max_dist = rem_x = rem_y = 0.0
                total_dx = total_dy = move_events = swipe_dx = 0
                swiped = False
                hs_acc = [0, 0]
                two_mode = pd0 = prev_centroid = None
                for sl, (tid, x, y) in enumerate(contacts):
                    mt_last[sl] = [x, y]
                    if tid >= 0:
                        active_slots.add(sl)
                    if not trackpad_mode and tid >= 0:
                        direct_ids[sl] = tid
                    if trackpad_mode and tid >= 0:
                        if pad_ids.get(sl) != tid:
                            ignored_slots[sl] = tid
                            continue
                        slots[sl] = {"x": x, "y": y, "x0": x, "y0": y, "id": tid,
                                     "trackpad": True}
                maxf = len(slots)
                moving = bool(slots)  # Resume motion without synthesizing a tap or hold.
                if not trackpad_mode:
                    sync_touch(direct_ids)
                panel_idle.activity(time.monotonic(), held=bool(active_slots))
                break
            in_frame = not (ev.type == e.EV_SYN and ev.code == e.SYN_REPORT)
            if ev.type == e.EV_ABS:
                if ev.code == e.ABS_MT_SLOT:
                    mt_slot = ev.value
                elif ev.code == e.ABS_MT_TRACKING_ID:
                    if ignored_slots.get(mt_slot) == ev.value:
                        continue
                    ignored_slots.pop(mt_slot, None)
                    if ev.value >= 0:
                        active_slots.add(mt_slot)
                    else:
                        active_slots.discard(mt_slot)
                elif ev.code in (e.ABS_MT_POSITION_X, e.ABS_MT_POSITION_Y):
                    mt_last.setdefault(mt_slot, [None, None])[0 if ev.code == e.ABS_MT_POSITION_X else 1] = ev.value
            panel_idle.activity(time.monotonic(), held=bool(active_slots))
            if not trackpad_mode:
                if ev.type in (e.EV_ABS, e.EV_KEY, e.EV_SYN):
                    touch_ui.write(ev.type, ev.code, ev.value)
                if ev.type == e.EV_ABS and ev.code == e.ABS_MT_TRACKING_ID:
                    if ev.value < 0:
                        forwarded.pop(mt_slot, None)
                    else:
                        forwarded[mt_slot] = ev.value
                        if native_browser_touch:
                            browser_cursor.touch()
                            hide_cursor()
                if pending_mode and not in_frame:
                    set_mode(True)
                continue

            if ev.type == e.EV_ABS:
                c = ev.code
                if c == e.ABS_MT_SLOT:
                    cur = ev.value
                elif c == e.ABS_MT_TRACKING_ID:
                    # The snapshot may already include this contact's down event.
                    contact = slots.get(cur) or kslots.get(cur)
                    if contact is None and ev.value < 0:
                        continue
                    if contact is not None and contact["id"] == ev.value:
                        continue
                    if cur in kslots:
                        if kslots[cur]["new"]:
                            osk_flush()
                        if osk_primary[0] == cur:
                            release_osk_primary()
                        else:
                            k = kslots.pop(cur)
                            if (k["new"] and not k.get("mute") and osk_proc is not None
                                    and len(pending_osk_taps) < 32):
                                osk_tap_proc = osk_proc
                                pending_osk_taps.append((cur, k["x"], k["y"]))
                                osk_retry_at = time.monotonic() + 0.05
                        if ev.value < 0:
                            continue
                    if ev.value < 0 or cur in slots:
                        removed = slots.pop(cur, None)
                        log(f"finger up: slot={cur} remaining={len(slots)} last={removed}")
                        if removed is not None and not slots:
                            finish_gesture(allow_tap=ev.value < 0 and removed.get("trackpad", False))
                    if ev.value >= 0:
                        if mom is not None:
                            log("momentum stopped by touch")
                            mom = None
                        if not slots:
                            expire_tap(ev_ts)
                            two_mode = None
                            pd0 = None
                            c0 = None
                            t0 = ev_ts
                            max_dist = 0.0
                            maxf = 0
                            moving = False
                            scrolled = False
                            scroll_acc = 0.0
                            rem_x = 0.0
                            rem_y = 0.0
                            total_dx = 0
                            total_dy = 0
                            move_events = 0
                            raw_x = raw_y = 0.0
                            hs_acc = [0, 0]
                            swipe_dx = 0
                            swiped = False
                        lp = mt_last.get(cur, [None, None])
                        # The kernel drops a coordinate equal to the slot's previous one, so start from the last known value.
                        slots[cur] = {"x": lp[0], "y": lp[1], "x0": None, "y0": None, "id": ev.value}
                        log(f"touch down: slot={cur} id={ev.value} fingers={len(slots)}")
                elif c in (e.ABS_MT_POSITION_X, e.ABS_MT_POSITION_Y) and cur in kslots:
                    kslots[cur]["x" if c == e.ABS_MT_POSITION_X else "y"] = ev.value
                    osk_dirty = True
                elif c in (e.ABS_MT_POSITION_X, e.ABS_MT_POSITION_Y) and cur in slots:
                    s = slots[cur]
                    k = "x" if c == e.ABS_MT_POSITION_X else "y"
                    k0 = "x0" if k == "x" else "y0"
                    old = s[k]
                    s[k] = ev.value
                    if s[k0] is None:
                        s[k0] = ev.value
                        if s["x0"] is not None and s["y0"] is not None:
                            init_slot(cur)
                        continue
                    dv = ev.value - old
                    if s["x"] is not None and s["x0"] is not None and s["y"] is not None and s["y0"] is not None:
                        dist = math.hypot(s["x"] - s["x0"], s["y"] - s["y0"])
                        if dist > max_dist:
                            max_dist = dist
                    else:
                        dist = abs(ev.value - s[k0])
                        if dist > max_dist:
                            max_dist = dist

                    n = len(slots)
                    if n == 1 and maxf == 1 and s.get("trackpad"):
                        dt_ms = (ev_ts - t0) * 1000.0
                        if tapdrag and dragging and not moving:
                            if max_dist >= TAP_PX:
                                moving = True
                            else:
                                continue
                        if not dragging and not moving:
                            if dt_ms >= HOLD_MS and max_dist <= abs(dv) + TAP_PX:
                                ui.write(e.EV_KEY, e.BTN_LEFT, 1)
                                ui.syn()
                                dragging = True
                                if not ui.muted:
                                    browser_cursor.motion(time.monotonic())
                                log(f"gesture: drag_start (hold {dt_ms:.0f}ms)")
                            elif max_dist >= TAP_PX:
                                moving = True
                        if not suppress_motion and (dragging or moving):
                            if k == "x":
                                raw_x += dv
                            else:
                                raw_y += dv
                    elif not suppress_motion and n >= 3 and cur == min(slots) and all(pt.get("trackpad") for pt in slots.values()):
                        # 3-finger horizontal swipe = browser back / forward (once per gesture)
                        if k == "x" and not swiped:
                            swipe_dx += dv
                            if abs(swipe_dx) >= SWIPE_UNITS:
                                key = e.KEY_LEFT if swipe_dx < 0 else e.KEY_RIGHT
                                ui.write(e.EV_KEY, e.KEY_LEFTALT, 1); ui.syn()
                                ui.write(e.EV_KEY, key, 1); ui.syn()
                                ui.write(e.EV_KEY, key, 0); ui.syn()
                                ui.write(e.EV_KEY, e.KEY_LEFTALT, 0); ui.syn()
                                swiped = True
                                log(f"gesture: 3-finger swipe {'back' if swipe_dx < 0 else 'forward'}")

            elif ev.type == e.EV_SYN and ev.code == e.SYN_REPORT:
                for sl in list(slots):
                    s0 = slots.get(sl)
                    if s0 is not None and (s0["x0"] is None or s0["y0"] is None):
                        if s0["x0"] is None and s0["x"] is not None:
                            s0["x0"] = s0["x"]
                        if s0["y0"] is None and s0["y"] is not None:
                            s0["y0"] = s0["y"]
                        if s0["x0"] is not None and s0["y0"] is not None:
                            init_slot(sl)
                osk_flush()
                if len(slots) == 2 and maxf == 2 and all(pt.get("trackpad") for pt in slots.values()):
                    pts = [(s["x"], s["y"]) for s in slots.values()]
                    if all(px is not None and py is not None for px, py in pts):
                        pd = math.hypot(pts[0][0] - pts[1][0], pts[0][1] - pts[1][1])
                        cx = (pts[0][0] + pts[1][0]) / 2.0
                        cy = (pts[0][1] + pts[1][1]) / 2.0
                        if pd0 is None:
                            pd0, c0, pinch_ref = pd, (cx, cy), pd
                        elif two_mode is None:
                            spread = abs(pd - pd0)
                            cmove = math.hypot(cx - c0[0], cy - c0[1])
                            if spread >= PINCH_START and spread > 1.5 * cmove:
                                two_mode = "pinch"
                                pinch_ref = pd0
                                scrolled = True
                                log(f"gesture: pinch start (spread={spread:.0f} centroid_move={cmove:.0f})")
                            elif cmove >= TAP_PX:
                                two_mode = "scroll"
                                moving = False
                        if not suppress_motion and two_mode == "scroll" and prev_centroid is not None:
                            for idx, dv in enumerate((prev_centroid[0] - cx, cy - prev_centroid[1])):
                                v120 = round(dv * 120.0 / SCROLL_DIV)
                                if v120:
                                    emit_scroll(idx, v120)
                                    scroll_hist.append((time.monotonic(), idx, v120))
                                    if len(scroll_hist) > 64:
                                        del scroll_hist[:32]
                                    scrolled = True
                        prev_centroid = (cx, cy)
                        if not suppress_motion and two_mode == "pinch":
                            while pd - pinch_ref >= PINCH_STEP:
                                pinch_ref += PINCH_STEP
                                zoom_step(1)
                            while pinch_ref - pd >= PINCH_STEP:
                                pinch_ref -= PINCH_STEP
                                zoom_step(-1)
                if not suppress_motion and (raw_x or raw_y):
                    # macOS-like acceleration: precise when slow, up to ACCEL_MAX x when fast.
                    sp = math.hypot(raw_x, raw_y)
                    g = GAIN * min(ACCEL_MAX, 1.0 + ACCEL_K * max(0.0, sp - ACCEL_FLOOR))
                    rem_x += raw_x * g
                    rem_y += raw_y * g
                    raw_x = raw_y = 0.0
                ix = int(round(rem_x))
                iy = int(round(rem_y))
                if not suppress_motion and (ix != 0 or iy != 0):
                    if not ui.muted:
                        browser_cursor.motion(time.monotonic())
                    if ix != 0:
                        ui.write(e.EV_REL, e.REL_X, ix)
                        rem_x -= ix
                        total_dx += ix
                    if iy != 0:
                        ui.write(e.EV_REL, e.REL_Y, iy)
                        rem_y -= iy
                        total_dy += iy
                    ui.syn()
                    move_events += 1
                    if move_events == 1 or move_events % 25 == 0:
                        log(f"motion: step=({ix},{iy}) total=({total_dx},{total_dy}) events={move_events} dragging={dragging}")

            if pending_mode and not in_frame:
                set_mode(False)

        # A second down may precede its coordinates or remain in the next read.
        if pending_tap and not slots and not (d is not None and select.select([d.fd], [], [], 0)[0]):
            expire_tap(time.monotonic())

        # Process readable touch events first, so a queued release wins over hold-to-drag.
        hold_now = time.monotonic()
        if (hold_due and hold_now >= t0 + HOLD_MS / 1000.0 and trackpad_mode and len(slots) == 1 and maxf == 1
                and not moving and not dragging and not scrolled and max_dist < TAP_PX):
            ui.write(e.EV_KEY, e.BTN_LEFT, 1)
            ui.syn()
            dragging = True
            if not ui.muted:
                browser_cursor.motion(hold_now)
            log(f"gesture: drag_start (hold {(hold_now - t0)*1000.0:.0f}ms, max_dist={max_dist:.1f})")

        if wl is not None and wl in r:
            dispatch_wayland()
            if wl_flags["dirty"]:
                wl_flags["dirty"] = False
                sync_state("wayland event")
        if app_pidfd[0] is not None and app_pidfd[0] in r:
            track(app_pidfd, None)
            sync_state("app process exited")
        for k in ("osk", "amx"):
            if kid_pidfd[k][0] is not None and kid_pidfd[k][0] in r:
                track(kid_pidfd[k], None)
                kp = osk_proc if k == "osk" else amx_proc
                rc = kp.poll() if kp is not None else None
                log(f"{k} child exited rc={rc}")
                check_kids(time.monotonic())
        if ino is not None and ino in r:
            touch_evt = osk_evt = False
            for path, mask, name in read_input_watch():
                if mask & IN_Q_OVERFLOW or (path == "/dev/input" and name.startswith("event")):
                    touch_evt = True
                elif name == os.path.basename(OSK_STATE):
                    osk_evt = True
            if touch_evt and (d is None or node_replaced()):
                if reopen_device("input node event") or d is not None:
                    sync_state("touch device replaced")
            if touch_evt and browser_cursor.active:
                refresh_pointers(True)
            if osk_evt and app_on:
                sync_osk_visibility()

        for path, device in watched:
            if pointer_devices.get(path) is not device or device.fd not in r:
                continue
            try:
                moved = False
                for ev in device.read():
                    moved |= pointer_moved(ev)
                if moved:
                    browser_cursor.motion(time.monotonic())
            except BlockingIOError:
                pass
            except OSError:
                pointer_devices.pop(path).close()
                refresh_pointers(browser_cursor.active)

        if pending_mode and not active_slots and not dropped and not in_frame:
            set_mode(not trackpad_mode)
        if events and not active_slots and panel_idle.deadline is None and not panel_idle.dimmed:
            panel_idle.release(time.monotonic())


if __name__ == "__main__":
    main()
