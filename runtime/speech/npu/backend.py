#!/usr/bin/env python3
"""Local Whisper NPU worker for microphone dictation and Firefox captions."""

import argparse
import base64
import binascii
import json
import os
from pathlib import Path
import re
import sys
import time
import wave

from speech_activity import FRAME, PADDING, VOICE_KEEP_THRESHOLD


TIMED_CAPTIONS = "captions-timed"
CAPTION_TASKS = ("captions", "caption-preview", TIMED_CAPTIONS)
TASKS = ("transcribe", "translate", *CAPTION_TASKS)
SAMPLE_RATE = 16_000
MAX_PCM_BYTES = 2 * SAMPLE_RATE * 120
MAX_REQUEST_BYTES = ((MAX_PCM_BYTES + 2) // 3) * 4 + 128
MAX_TIMED_SEGMENTS = 8
NO_EPOCH = object()


def validate_pcm(pcm):
    if not pcm or len(pcm) % 2:
        raise ValueError("Expected complete signed 16-bit samples")
    if len(pcm) > MAX_PCM_BYTES:
        raise ValueError("Audio exceeds 120 seconds")
    return pcm


def read_wave(path):
    with wave.open(str(path), "rb") as audio:
        if (audio.getnchannels(), audio.getsampwidth(), audio.getframerate()) != (1, 2, SAMPLE_RATE):
            raise ValueError("Expected mono, 16-bit PCM, 16000 Hz WAV")
        if audio.getnframes() * 2 > MAX_PCM_BYTES:
            raise ValueError("Audio exceeds 120 seconds")
        pcm = audio.readframes(audio.getnframes())
        if len(pcm) != audio.getnframes() * 2:
            raise ValueError("Truncated WAV")
        return validate_pcm(pcm)


def decode_request(line):
    if len(line) > MAX_REQUEST_BYTES:
        raise ValueError("Request exceeds size limit")
    request = json.loads(line)
    if not isinstance(request, dict) or request.get("task") not in TASKS:
        raise ValueError("Invalid speech task")
    encoded = request.get("pcm")
    if not isinstance(encoded, str):
        raise ValueError("Expected base64 audio")
    try:
        pcm = base64.b64decode(encoded, validate=True)
    except (binascii.Error, ValueError):
        raise ValueError("Invalid base64 audio") from None
    args = request["task"], validate_pcm(pcm)
    return (*args, request["epoch"]) if "epoch" in request else args


def decoder_task(task, language):
    if not language:
        return None
    code = language.removeprefix("<|").removesuffix("|>").lower()
    if task in CAPTION_TASKS:
        task = "translate"
    return "transcribe" if code == "en" else task


def clean_caption_text(text):
    text = text.strip()
    untagged = re.sub(r"\[[^\[\]]*\]|\([^()]*\)|\*[^*]+\*", "", text)
    return text if re.search(r"\w", untagged) else ""


def split_span_for_window(audio, first, last, frame_scores, max_samples, padding):
    """Split at the quietest three-frame trough near each window limit."""
    import numpy as np

    capacity = max_samples - 2 * padding
    if capacity <= 0:
        raise ValueError("decoder window must exceed VAD padding")
    spans = []
    while last - first > capacity:
        limit = first + capacity
        earliest = max(first, limit - 2 * SAMPLE_RATE)
        candidates = range((earliest + FRAME - 1) // FRAME + 1, limit // FRAME - 1)

        def trough(index):
            samples = audio[(index - 1) * FRAME:(index + 2) * FRAME]
            return sum(frame_scores[index - 1:index + 2]), np.mean(np.square(samples))

        cut = min(candidates, key=trough) * FRAME if candidates else limit
        spans.append((first, cut))
        first = cut
    return [*spans, (first, last)]


def serve(source, destination, recognize):
    if os.environ.get("CLAW_SPEECH_READY_HANDSHAKE") == "1":
        print(json.dumps({"ready": True}), file=destination, flush=True)
    for line in source:
        try:
            task, pcm, *epoch = decode_request(line)
        except (ValueError, RecursionError):
            response = {"error": "Invalid audio request"}
        else:
            try:
                result = recognize(task, pcm, *epoch)
                response = {"segments": result} if task == TIMED_CAPTIONS else {"text": result.strip()}
            except Exception as exc:
                print(f"NPU inference failed: {type(exc).__name__}", file=sys.stderr, flush=True)
                response = {"error": "NPU inference failed"}
        print(json.dumps(response, ensure_ascii=False), file=destination, flush=True)


def model_window_seconds(model_path):
    try:
        config = json.loads((Path(model_path) / "preprocessor_config.json").read_text())
    except FileNotFoundError:
        return 24
    seconds = int(config.get("chunk_length", 30))
    if seconds < 1:
        raise ValueError("Invalid Whisper audio context length")
    return min(24, max(1, seconds * 4 // 5))


def speech_windows(audio, window_seconds=24):
    """Keep NPU requests within short-form mode, cutting long tracks near pauses."""
    try:
        import numpy
    except ImportError:
        numpy = None
    is_array = numpy is not None and isinstance(audio, numpy.ndarray)
    window = window_seconds * SAMPLE_RATE
    stride = 640
    short_context = window_seconds < 24
    # Short windows benefit from looking back for a phrase pause, rather than a gap between syllables.
    lookback = SAMPLE_RATE * (2 if short_context else 1)
    half_frame = 1280 if short_context else 320

    def energy(index):
        samples = audio[index - half_frame : index + half_frame]
        if is_array:
            return numpy.abs(samples).sum()
        return sum(abs(sample) for sample in samples)

    start = 0
    while len(audio) - start > window:
        end = start + window
        candidates = range(end, max(end - lookback, start + half_frame), -stride)
        cut = min(candidates, key=energy)
        yield audio[start:cut]
        start = cut
    yield audio[start:]


def load_npu_model(genai, model_path, cache_path):
    config = {}
    if cache_path:
        Path(cache_path).mkdir(mode=0o700, parents=True, exist_ok=True)
        config["CACHE_DIR"] = str(cache_path)
    return genai.WhisperPipeline(str(model_path), "NPU", **config)


class WhisperNpu:
    def __init__(self, model_path, language_model_path, cache_path):
        # Keep telemetry disabled for this worker, including future runtime upgrades.
        sys.modules["openvino_telemetry"] = None
        import numpy
        import openvino_genai

        self.numpy = numpy
        self.caption_vad = None
        self.window_seconds = model_window_seconds(model_path)
        self.pipeline = load_npu_model(openvino_genai, model_path, cache_path)
        # GenAI 2026.4.1 on Lunar Lake can return the prior clip's language on
        # NPU auto-detection. Tiny identifies the current chunk on CPU and
        # the heavier speech decoding runs on NPU with that language forced.
        self.language_pipeline = openvino_genai.WhisperPipeline(
            str(language_model_path), "CPU", INFERENCE_NUM_THREADS=2, NUM_STREAMS=1
        )
        self.language_config = self.language_pipeline.get_generation_config()
        self.language_config.language = None
        self.language_config.task = "transcribe"
        self.language_config.max_new_tokens = 1
        self.caption_epoch = NO_EPOCH
        self.reset_caption_language()
        vad_path = Path(__file__).with_name("silero-vad.onnx")
        if vad_path.is_file():
            from speech_activity import SpeechActivity

            self.caption_vad = SpeechActivity(vad_path)

    def reset_caption_language(self):
        self.caption_language = None
        self.stable_language = None
        self.provisional_language = None
        self.pending_language = None
        self.pending_language_count = 0
        self.requests_since_probe = 0

    def __call__(self, task, pcm, epoch=NO_EPOCH):
        if epoch is not NO_EPOCH and epoch != self.caption_epoch:
            self.reset_caption_language()
            self.caption_epoch = epoch
        audio = self.numpy.frombuffer(pcm, dtype="<i2").astype(self.numpy.float32)
        audio *= 1.0 / 32768
        if task == TIMED_CAPTIONS:
            return self.timed_captions(audio)
        return " ".join(
            text
            for window in speech_windows(audio, self.window_seconds)
            if (text := self.recognize_window(task, window))
        )

    def caption_detector(self):
        if self.caption_vad is None:
            raise FileNotFoundError("silero-vad.onnx is missing")
        return self.caption_vad

    def timed_captions(self, audio):
        started = time.monotonic()
        detector = self.caption_detector()
        spans, frame_scores = detector.segments_with_scores(audio)
        if not spans:
            return []
        language = self.timed_caption_language(audio, spans, frame_scores, detector)
        max_samples = int(self.window_seconds * SAMPLE_RATE)
        segments = []
        dropped_sfx = 0
        decoded_cues = 0
        for first, last in spans:
            for bounds in split_span_for_window(audio, first, last, frame_scores,
                                                max_samples, PADDING):
                clip = detector.cut(audio, bounds)
                raw = self.decode_window(TIMED_CAPTIONS, clip, language)
                text = clean_caption_text(raw)
                decoded_cues += bool(raw.strip())
                dropped_sfx += bool(raw.strip()) and not text
                if text:
                    segments.append({"text": text, "startSample": bounds[0], "endSample": bounds[1]})

        while len(segments) > MAX_TIMED_SEGMENTS:
            index = min(range(len(segments) - 1),
                        key=lambda i: segments[i + 1]["startSample"] - segments[i]["endSample"])
            left, right = segments[index:index + 2]
            left["text"] += " " + right["text"]
            left["endSample"] = right["endSample"]
            del segments[index + 1]

        print(json.dumps({
            "event": "timed_captions",
            "audio_ms": len(audio) * 1000 // SAMPLE_RATE,
            "vad_spans": len(spans),
            "decoded_cues": decoded_cues,
            "dropped_sfx": dropped_sfx,
            "lang": language,
            "elapsed_ms": round((time.monotonic() - started) * 1000),
        }), file=sys.stderr, flush=True)
        return segments

    def timed_caption_language(self, audio, spans, frame_scores, detector):
        self.requests_since_probe += 1
        if self.stable_language is None or self.requests_since_probe >= 24:
            voiced_samples = sum(
                min(FRAME, last - offset)
                for first, last in spans
                for offset in range(first, last, FRAME)
                if frame_scores[offset // FRAME] >= VOICE_KEEP_THRESHOLD
            )
            if voiced_samples >= SAMPLE_RATE:
                remaining = 8 * SAMPLE_RATE
                clips = []
                for bounds in spans:
                    clip = detector.cut(audio, bounds)[:remaining]
                    clips.append(clip)
                    remaining -= len(clip)
                    if not remaining:
                        break
                probe = self.numpy.concatenate(clips)
                language = self.language_pipeline.generate(probe, self.language_config).language
                self.requests_since_probe = 0
                if isinstance(language, str) and re.fullmatch(r"(?:<\|[a-z]{2,3}\|>|[a-z]{2,3})", language):
                    if self.stable_language is None:
                        self.provisional_language = language
                    if language != self.stable_language:
                        count = self.pending_language_count if language == self.pending_language else 0
                        self.pending_language = language
                        self.pending_language_count = count + 1
                        if self.pending_language_count == 2:
                            self.stable_language = language
                        else:
                            return self.stable_language or self.provisional_language
                self.pending_language = None
                self.pending_language_count = 0
        return self.stable_language or self.provisional_language or "<|en|>"

    def recognize_window(self, task, audio):
        if task in CAPTION_TASKS:
            audio = self.caption_detector().trim(audio)
        return self.decode_window(task, audio)

    def decode_window(self, task, audio, language=None):
        if language is not None:
            return self.generate_text(task, audio, language)
        caption = task in CAPTION_TASKS
        cached = self.caption_language if caption else None
        self.caption_language = None
        if not self.numpy.any(audio):
            return ""
        if cached and cached[2] < 16 and time.monotonic() - cached[1] < 90:
            language, probed_at, windows = cached
        else:
            # Limit the probe to a short segment with usable speech. In long-form
            # mode, a single generated token may be a timestamp.
            probe_size = 8 * SAMPLE_RATE
            probes = (audio[offset:offset + probe_size] for offset in range(0, len(audio), probe_size))
            probe = max(probes, key=lambda section: self.numpy.mean(self.numpy.square(section)))
            language = self.language_pipeline.generate(probe, self.language_config).language
            probed_at = time.monotonic() if caption else None
            windows = 0
        text = self.generate_text(task, audio, language)
        if caption and text:
            self.caption_language = language, probed_at, windows + 1
        return text

    def generate_text(self, task, audio, language):
        action = decoder_task(task, language)
        if action is None:
            return ""
        config = self.pipeline.get_generation_config()
        config.language = language
        # Preserve the wording of English speech in English captions.
        config.task = action
        result = self.pipeline.generate(audio, config)
        return result.texts[0].strip() if result.texts else ""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("task", choices=(*TASKS, "serve"))
    parser.add_argument("file", type=Path, nargs="?")
    args = parser.parse_args()
    if (args.file is None) != (args.task == "serve"):
        parser.error("Pass a WAV file for one-shot speech recognition")
    if args.file is not None:
        try:
            pcm = read_wave(args.file)
        except (OSError, EOFError, wave.Error, ValueError) as error:
            parser.exit(2, f"{error}\n")
    model_path = os.environ.get("CLAW_SPEECH_NPU_MODEL")
    if not model_path:
        parser.exit(2, "CLAW_SPEECH_NPU_MODEL is unset\n")
    language_model = os.environ.get("CLAW_SPEECH_NPU_LID")
    if not language_model:
        parser.exit(2, "CLAW_SPEECH_NPU_LID is unset\n")
    try:
        recognize = WhisperNpu(model_path, language_model, os.environ.get("CLAW_SPEECH_NPU_CACHE"))
    except Exception as error:
        # Diagnostics contain library or model errors only. Audio and transcripts are private.
        print(f"NPU model startup failed: {error}", file=sys.stderr, flush=True)
        return 1
    if args.task == "serve":
        serve(sys.stdin, sys.stdout, recognize)
        return 0
    try:
        result = recognize(args.task, pcm)
        print(json.dumps(result, ensure_ascii=False) if args.task == TIMED_CAPTIONS else result.strip())
    except Exception as exc:
        print(f"NPU inference failed: {type(exc).__name__}: {exc}", file=sys.stderr, flush=True)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
