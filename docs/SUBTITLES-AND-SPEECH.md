# Local subtitles and voice dictation

## First run

Connect to the internet and open Power → Terminal. Run one of these commands. Each includes Whisper Small and Tiny.

```sh
claw-setup-subtitles
claw-setup-subtitles --medium
claw-setup-subtitles --medium --large-v3
```

The flags can be used independently. The helper calls [fetch_assets.py](../runtime/speech/npu/fetch_assets.py) for pinned OpenVINO models, Silero VAD and supporting wheels. It checks sizes and hashes and reuses matching files. Rerun after an interrupted download. Downloads require access to Hugging Face, GitHub and PyPI. Inference runs locally.

The preferred directory is `/opt/claw-sdl-launcher/integration/speech/npu`. If unavailable or unwritable, downloads go to `$HOME/.local/share/claw-speech/models`. This is a staging directory. Copy the verified assets into the runtime bundle or mount the model directories and VAD file at their expected paths. Keep the existing worker and libraries visible.

## What runs where

- Whisper Small INT8 uses the Intel NPU for recognition and translation. Tiny INT8 runs language identification on the CPU. Dictation preserves the spoken language. English captions transcribe English or translate other supported languages.
- Silero VAD identifies speech intervals. The C11 Wayland overlay `claw-caption-overlay` draws live captions.
- Firefox prefers a prepared Large v3 model, then Medium INT4, then Small. The native messaging host `claw-vod-speech` can process upcoming audio when the player exposes a clear buffer. Protected or inaccessible audio may prevent this path.
- RealFilm FSRCNNX uses WebGL2 on the Arc GPU for video upscaling. See [Firefox integration](../runtime/firefox-video-quality/README.md) for extension and native host setup.

## Runtime prerequisites

Install Python 3 and the two download/derivation scripts from [runtime/speech/npu](../runtime/speech/npu/) in the bundle. The helper can also run from its original location in the source tree. It downloads files only. The image must provide the worker, Python dependencies, Intel NPU and Level Zero libraries, and user access to `/dev/accel/accel0`. Extract the verified wheels into the matching runtime's `py/` directory as described in the [bundle instructions](../runtime/speech/npu/README.md).

`--large-v3` downloads Large v3 INT4 and derives `whisper-large-v3-int4-10s` with a ten-second encoder. Existing derived directories are preserved. Precompile and check inference on the target before creating `${XDG_CACHE_HOME:-$HOME/.cache}/claw-speech-large-v3-int4-10s/.ready`. The helper never creates this marker.

If captions are missing, check runtime visibility of the model files, NPU permissions and audio routing. The worker accepts a local sample via `claw-npu-speech transcribe recording.wav` for diagnosis.
