# Local speech on the Claw NPU

`claw-npu-speech serve` reads one JSON request per line on stdin. The fields are `task` (`captions`, `caption-preview`, `translate`, or `transcribe`) and `pcm` (base64, 16 kHz, mono, signed 16-bit little-endian). stdout returns one JSON object with `text` or `error` per request. A persistent process keeps the models loaded. There is also a one-shot `claw-npu-speech transcribe /path/to/recording.wav` command.

The worker uses multilingual Whisper Small INT8 for recognition and translation on the Intel NPU. English captions are a transcription. Other recognized languages use the model's translation task. Whisper Tiny on CPU supplies language identification to avoid stale language detection on this Lunar Lake/OpenVINO GenAI combination. The worker itself works from audio passed by its caller and does not access any audio source or store audio or text. Longer recordings are split into windows of up to 24 seconds near quiet sections to keep OpenVINO out of long-form timestamp decoding.

The Firefox launcher uses Whisper Medium INT4 for previews and finished phrases when the verified Large bundle is unavailable. Download Medium with `fetch_assets.py /path/to/assets --model medium-int4` and place `whisper-medium-int4/` beside `whisper-small/`. Firefox preloads Medium and stores its compiled graphs in `claw-speech-medium-int4` under the user's cache directory.

Firefox and microphone dictation prefer the same verified ten-second Whisper Large v3 INT4 bundle. Download the pinned source with `fetch_assets.py /path/to/assets --model large-v3-int4`, then run `derive_large_caption_model.py /path/to/assets/whisper-large-v3-int4 /path/to/assets/whisper-large-v3-int4-10s`. Place the derived directory beside Medium. Precompile and check inference on the target Claw and runtime before creating `.ready` in the user's `claw-speech-large-v3-int4-10s` cache directory. The microphone uses Small when the prepared Large bundle is unavailable. Dictation preserves the spoken language and splits longer recordings near pauses to fit the model's shorter context.

The `captions` and `caption-preview` tasks use Silero VAD on CPU to require sustained speech before language detection and decoding. It trims leading and trailing non-speech from the caption window. The other tasks keep their existing audio path.

## Runtime bundle

Use the verified Claw OpenVINO 2026.4.1 and NumPy 2.4.0 wheels for Linux x86_64 CPython 3.14 and the Intel NPU 1.39.1 and Level Zero loader 1.34.0 libraries. Extract the Python wheels into `py/` and place the NPU libraries and relative soname symlinks in `lib/`. Download and verify the GenAI/tokenizers 2026.4.1 wheels and the Small and Tiny models with:

```sh
python3 fetch_assets.py /path/to/assets --model small
python3 fetch_assets.py /path/to/assets --model tiny
```

Extract the three wheels into the same `py/` directory. Put `whisper-small/`, `whisper-tiny/`, `claw-npu-speech`, `backend.py`, `speech_activity.py`, and `silero-vad.onnx` at the bundle root. On the Claw, install under a path visible inside `claw-app-runtime`, such as `/opt/claw-sdl-launcher/integration/speech/npu`. It must run as the normal Claw user with access to `/dev/accel/accel0`.

Compiled models are cached under `${XDG_CACHE_HOME:-$HOME/.cache}/claw-speech-npu`. Use `CLAW_SPEECH_NPU_CACHE` to configure the cache and `CLAW_SPEECH_NPU_MODEL` to choose an alternate transcription model. Whisper Large v3 Turbo is a transcription model. Keep Whisper Small for translation.

Run `python3 -m unittest -v test_backend` for the CPU-independent request and WAV tests.
