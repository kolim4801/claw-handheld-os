#!/usr/bin/env python3
"""Read only active Firefox playback and display short, local English captions."""
import argparse
import asyncio
import base64
import collections
import contextlib
import json
import math
import os
import re
import signal
import struct
import subprocess
import sys
import time
import unicodedata
from pathlib import Path

FRAME_SAMPLES = 512
FRAME_BYTES = 1024
FRAME_SECONDS = 0.032
CHUNK_FRAMES = 105
FIRST_PREVIEW_FRAMES = 14
PREVIEW_INTERVAL_FRAMES = 18
FINAL_SILENCE = 7
DEFAULT_VAD_MODEL = "/opt/claw-sdl-launcher/integration/speech/npu/silero-vad.onnx"
CUE_LIFETIME = 1.65
FINAL_MAX_DELAY = 4.0
FINAL_MIN_VISIBLE = 1.25
MIN_HOLD_BEFORE_NEXT = 0.55
CUE_MIN_VISIBLE = 0.65
READ_SECONDS_PER_WORD = 0.22
PREVIEW_MAX_QUEUE_DELAY = 0.45
SOURCE_DRAIN_SECONDS = 1.25


def final_read_time(text):
    return min(2.4, max(FINAL_MIN_VISIBLE, READ_SECONDS_PER_WORD * len(text.split())))


def cue_expiry(ended, now, complete, text=""):
    max_delay = FINAL_MAX_DELAY if complete else CUE_LIFETIME
    if now >= ended + max_delay:
        return None
    minimum = final_read_time(text) if complete else CUE_MIN_VISIBLE
    return max(ended + CUE_LIFETIME, now + minimum)


class PendingCaptions:
    """One final and the latest preview for the utterance that follows it."""

    def __init__(self):
        self.final = None
        self.preview = None

    def put_nowait(self, item):
        if item[2]:
            self.final = item
            self.preview = None  # subsumed by this final
        else:
            self.preview = item

    def get_nowait(self):
        if self.final is not None:
            result, self.final = self.final, None
        else:
            result, self.preview = self.preview, None
        return result

    def empty(self):
        return self.final is None and self.preview is None


class SileroFrameVad:
    CONTEXT = 64

    def __init__(self, model_path):
        self.session = None
        self.voiced = False
        if not model_path or not Path(model_path).is_file():
            return
        try:
            import numpy as np
            import onnxruntime as ort
        except (ImportError, OSError):
            return

        options = ort.SessionOptions()
        options.intra_op_num_threads = 1
        options.inter_op_num_threads = 1
        self.session = ort.InferenceSession(str(model_path), options, providers=["CPUExecutionProvider"])
        self.np = np
        self.frame = np.zeros((1, self.CONTEXT + FRAME_SAMPLES), dtype=np.float32)
        self.state = np.zeros((2, 1, 128), dtype=np.float32)
        self.rate = np.array(16000, dtype=np.int64)

    def __call__(self, frame, rate):
        if self.session is None:
            energy = sum(sample * sample for (sample,) in struct.iter_unpack("<h", frame))
            return math.sqrt(energy / FRAME_SAMPLES) >= 500

        self.frame[0, :self.CONTEXT] = self.frame[0, -self.CONTEXT:]
        self.frame[0, self.CONTEXT:] = self.np.frombuffer(frame, dtype="<i2") * (1.0 / 32768)
        score, self.state = self.session.run(
            ["output", "stateN"], {"input": self.frame, "state": self.state, "sr": self.rate}
        )
        self.voiced = score.item() >= (0.25 if self.voiced else 0.38)
        return self.voiced


class Segmenter:
    def __init__(self, is_speech):
        self.is_speech = is_speech
        self.next_partial = FIRST_PREVIEW_FRAMES
        self.preroll = collections.deque(maxlen=8)
        self.segment = []
        self.trailing = 0
        self.voiced = 0
        self.trigger = 0

    def push(self, frame):
        self.complete = False
        loud = self.is_speech(frame, 16000)
        if not self.segment:
            self.preroll.append(frame)
            self.trigger = self.trigger + 1 if loud else 0
            if self.trigger >= 2:
                self.segment = list(self.preroll)
                self.voiced = self.trigger
                self.trailing = 0
            return None

        self.segment.append(frame)
        self.voiced += loud
        self.trailing = 0 if loud else self.trailing + 1
        if self.trailing < FINAL_SILENCE and len(self.segment) < CHUNK_FRAMES:
            # Leave one Medium decode interval free before the forced final.
            if self.voiced >= self.next_partial and len(self.segment) <= CHUNK_FRAMES - PREVIEW_INTERVAL_FRAMES:
                self.next_partial += PREVIEW_INTERVAL_FRAMES
                return b"".join(self.segment)
            return None

        self.next_partial = FIRST_PREVIEW_FRAMES
        frames = self.segment
        voiced = self.voiced
        self.segment = []
        self.preroll.clear()
        if self.trailing < FINAL_SILENCE:
            self.preroll.extend(frames[-4:])
        self.trigger = 0
        if voiced < 5:
            return None
        self.complete = True
        return b"".join(frames[: len(frames) - max(0, self.trailing - 5)])


def process_running(pid):
    if type(pid) is not int or pid < 2:
        return False
    try:
        os.kill(pid, 0)
    except OSError:
        return False
    return True


def pause_reason(runtime, running=process_running):
    with contextlib.suppress(OSError):
        if time.time() - (runtime / "claw-vod-speech.active").stat().st_mtime < 20.0:
            return "ahead"
    for marker in runtime.glob("claw-provider-captions.*.active"):
        with contextlib.suppress(OSError):
            if time.time() - marker.stat().st_mtime < 5.0:
                return "provider"
    if (runtime / "claw-firefox-captions.disabled").exists():
        return "manual"
    for name in ("claw-sdl-keyboard.json", "claw-dictation.json"):
        try:
            state = json.loads((runtime / name).read_text())
        except (OSError, ValueError):
            continue
        if not isinstance(state, dict) or not running(state.get("pid")):
            continue
        if name == "claw-dictation.json":
            if state.get("phase") in {"starting", "recording", "transcribing", "review"}:
                return "dictation"
        elif state.get("visible") is True:
            return "keyboard"
    return None


def firefox_focused(app_id):
    try:
        result = subprocess.run(
            ["wlrctl", "toplevel", "list", f"app_id:{app_id}", "state:activated"],
            text=True, capture_output=True, timeout=1, check=True,
        )
    except (OSError, subprocess.SubprocessError):
        return False
    return any(line.split(": ", 1)[0].casefold() == app_id.casefold() for line in result.stdout.splitlines())


async def terminate(process):
    if process and process.returncode is None:
        with contextlib.suppress(ProcessLookupError):
            process.terminate()
        try:
            await asyncio.wait_for(process.wait(), 1)
        except TimeoutError:
            with contextlib.suppress(ProcessLookupError):
                process.kill()
            await process.wait()


def caption_text(text, provisional=False):
    text = "".join(c for c in text if unicodedata.category(c) != "Cf")
    text = re.sub(r"\[(?:[^\]]*)\]|<\|[^|]*\|>|\((?:music|applause|silence|laughter|noise|inaudible)\)", "", text, flags=re.I)
    text = " ".join(text.split())[:300]
    fragment = re.fullmatch(r"(?:i|you|he|she|it|we|they|the|a|an)[ .…–—-]*", text, re.I)
    return text if not fragment and any(c.isalpha() for c in text) else ""


class CaptionOverlay:
    def __init__(self, path):
        self.path = path
        self.next_final_at = self.hold_until = self.expires = 0
        self.trace_timing = os.environ.get("CLAW_CAPTION_TRACE_TIMING") == "1"
        self.process = None
        self.last = ""

    async def show(self, text, force=False):
        if self.process is not None and self.process.returncode is not None:
            self.process = None
            self.last = ""
        if self.last == text and not force:
            return False
        if not self.process:
            self.process = await asyncio.create_subprocess_exec(
                self.path, stdin=asyncio.subprocess.PIPE, stdout=subprocess.DEVNULL,
            )
        try:
            self.process.stdin.write((text + "\n").encode())
            await self.process.stdin.drain()
            self.last = text
            return True
        except (BrokenPipeError, ConnectionResetError):
            await self.close()

    async def clear(self):
        self.next_final_at = self.hold_until = self.expires = 0
        await self.show("")

    async def refresh(self, pending):
        now = time.monotonic()
        if now < self.next_final_at:
            return
        while not pending.empty():
            ended, raw, complete = pending.get_nowait()
            text = caption_text(raw, provisional=not complete)
            deadline = cue_expiry(ended, now, complete, text)
            if now < self.hold_until and (deadline is None or not text):
                continue
            if deadline is not None:
                if not text:
                    await self.clear()
                    return
                flushed = await self.show(text, force=complete)
                if self.last == text:
                    shown = time.monotonic()
                    self.expires = deadline + (shown - now)
                    self.hold_until = shown + final_read_time(text) if complete else 0
                    self.next_final_at = shown + MIN_HOLD_BEFORE_NEXT if complete else 0
                    if self.trace_timing and flushed:
                        task = "captions" if complete else "caption-preview"
                        print(f"overlay_flushed task={task} ended={ended:.6f} shown={shown:.6f} "
                              f"hold_until={self.hold_until:.6f}", file=sys.stderr, flush=True)
            break
        if self.expires and time.monotonic() >= self.expires:
            await self.clear()

    async def close(self):
        await terminate(self.process)
        self.process = None
        self.last = ""


class EnglishSpeech:
    def __init__(self, binary):
        self.binary = binary
        self.worker = None

    async def start(self):
        if self.worker and self.worker.returncode is None:
            return True
        await self.close()
        environment = os.environ.copy()
        python_home = environment.pop("PYTHONHOME", None)
        if (python_home == "/opt/claw-app-runtime/usr"
                and environment.get("CLAW_KEEP_WORKER_ENV") != "1"):
            environment.pop("LD_LIBRARY_PATH", None)
            environment.pop("PYTHONPATH", None)
        environment["CLAW_SPEECH_READY_HANDSHAKE"] = "1"
        try:
            self.worker = await asyncio.create_subprocess_exec(
                self.binary, "serve", stdin=asyncio.subprocess.PIPE,
                stdout=asyncio.subprocess.PIPE, env=environment,
            )
            raw = await asyncio.wait_for(self.worker.stdout.readline(), timeout=60)
            ready = json.loads(raw)
            if isinstance(ready, dict) and ready.get("ready") is True:
                return True
        except (OSError, ValueError, TimeoutError):
            pass
        except asyncio.CancelledError:
            await self.close()
            raise
        await self.close()
        return False

    async def translate(self, pcm, complete):
        if not await self.start():
            return ""
        task = "captions" if complete else "caption-preview"
        data = {"task": task, "pcm": base64.b64encode(pcm).decode("ascii")}
        try:
            self.worker.stdin.write((json.dumps(data, separators=(",", ":")) + "\n").encode())
            await self.worker.stdin.drain()
            raw = await asyncio.wait_for(self.worker.stdout.readline(), timeout=45)
            reply = json.loads(raw)
            if "error" in reply:
                raise RuntimeError("NPU speech request failed")
            return str(reply.get("text", ""))
        except (OSError, ValueError, TimeoutError, RuntimeError):
            await self.close()
            return ""

    async def close(self):
        worker = self.worker
        self.worker = None
        if worker:
            # The sandbox can exit before its worker releases the request pipe.
            worker.stdin.close()
            await terminate(worker)


async def stream_audio(command, segments, vad_model):
    segmenter = Segmenter(SileroFrameVad(vad_model))
    process = await asyncio.create_subprocess_exec(
        *command, stdout=asyncio.subprocess.PIPE, stderr=subprocess.DEVNULL,
    )
    try:
        while True:
            try:
                frame = await process.stdout.readexactly(FRAME_BYTES)
            except asyncio.IncompleteReadError:
                return
            clip = segmenter.push(frame)
            if clip:
                segments.put_nowait((time.monotonic() - segmenter.trailing * FRAME_SECONDS, clip, segmenter.complete))
    finally:
        await terminate(process)


async def select_source(app_id, runtime):
    from firefox_audio import find_firefox_streams

    if pause_reason(runtime) or not await asyncio.to_thread(firefox_focused, app_id):
        return None
    streams = await asyncio.to_thread(find_firefox_streams)
    return streams[0] if streams else None


async def decode_segment(queue, translate):
    ended, pcm, complete = queue.get_nowait()
    max_age = FINAL_MAX_DELAY if complete else PREVIEW_MAX_QUEUE_DELAY
    if time.monotonic() - ended >= max_age:
        return None
    return ended, await translate(pcm, complete), complete


async def run(args):
    from firefox_audio import record_command

    vad_model = getattr(args, "vad_model", DEFAULT_VAD_MODEL)
    runtime = Path(os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"))
    overlay = CaptionOverlay(args.overlay)
    speech = EnglishSpeech(args.speech)
    speech_active = False
    capture = decode = None
    discard_deadline = None
    segments = PendingCaptions()
    pending_display = PendingCaptions()
    source = None
    next_poll = 0
    quit_requested = asyncio.Event()
    on_signal = asyncio.get_running_loop().add_signal_handler
    for sig in (signal.SIGTERM, signal.SIGINT):
        on_signal(sig, quit_requested.set)

    try:
        while process_running(args.browser_pid) and not quit_requested.is_set():
            new_source = source
            if time.monotonic() >= next_poll:
                new_source = await select_source(args.app_id, runtime)
                next_poll = time.monotonic() + 0.3
            paused = pause_reason(runtime)
            if paused:
                new_source = None
                if decode and not decode.done():
                    decode.cancel()
                    with contextlib.suppress(asyncio.CancelledError):
                        await decode
                    decode = None
                    discard_deadline = None
                if speech_active:
                    await speech.close()
                    speech_active = False
            if capture and capture.done():
                with contextlib.suppress(OSError):
                    capture.result()
                capture = None
                new_source = None
            if new_source != source:
                await overlay.clear()
                pending_display = PendingCaptions()
                if capture:
                    capture.cancel()
                    with contextlib.suppress(asyncio.CancelledError, OSError):
                        await capture
                source = new_source
                segments = PendingCaptions()
                capture = asyncio.create_task(
                    stream_audio(record_command(source), segments, vad_model)
                ) if source else None
                # The worker protocol has one reply per request. Drain the old source's
                # reply before sending new audio so an ordinary stream change stays warm.
                if decode and discard_deadline is None:
                    discard_deadline = time.monotonic() + SOURCE_DRAIN_SECONDS
            if decode and discard_deadline is not None:
                if not decode.done() and time.monotonic() >= discard_deadline:
                    decode.cancel()
                    with contextlib.suppress(asyncio.CancelledError):
                        await decode
                    decode = None
                    await speech.close()
                    speech_active = False
            if decode and decode.done():
                result = decode.result()
                decode = None
                if result and source and discard_deadline is None:
                    pending_display.put_nowait(result)
            if source:
                await overlay.refresh(pending_display)
                if not decode and not segments.empty():
                    discard_deadline = None
                    decode = asyncio.create_task(decode_segment(segments, speech.translate))
                    speech_active = True
            try:
                await asyncio.wait_for(quit_requested.wait(), 0.06)
            except TimeoutError:
                pass
    finally:
        for task in (capture, decode):
            if task:
                task.cancel()
                with contextlib.suppress(asyncio.CancelledError, OSError):
                    await task
        if speech_active:
            await speech.close()
        await overlay.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--browser-pid", type=int, required=True)
    parser.add_argument("--app-id", default="claw-browser")
    parser.add_argument("--speech", required=True)
    parser.add_argument("--overlay", required=True)
    parser.add_argument("--vad-model", default=DEFAULT_VAD_MODEL)
    asyncio.run(run(parser.parse_args()))
