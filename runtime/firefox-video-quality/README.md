# Firefox video enhancement for the Claw

The patch applies to Sharpview v1.4.1 at `e5e7b56755d123c076ce1c6eb0605721f0027c48`. It adds two independent options. Source-resolution noise reduction uses an edge-aware WebGL2 shader. Internal supersampling caps the backing buffer at 3840 × 2160 and keeps the playback rectangle at its original size. The existing performance governor returns to the native buffer before lowering filter quality further.

Build from a clean Sharpview checkout. Apply the patch, run `npm ci`, `npm run typecheck`, `npm run test:unit` and `node scripts/build.mjs --release`. Copy the upstream MIT license from `LICENSE.md` into `dist/extension`, then package that directory.

The original 1.4.2 live-action preset used FSR1, Deband, Source Denoise, internal 4K, native sharpening and 45% sharpness. Anime4K is available for animation. Both modes use the Intel Arc GPU. The native NPU tests used a separate fixture.

After applying the Claw 1.4.2 patch, apply `realfilm-1.4.3.patch` with `git apply`. The add-on then offers Realfilm (FSRCNNX), a 2× luma model with 70% of the reconstructed detail blended into the original color. It uses the same source filters and falls back to FSR1 when the GPU lacks support or cannot keep up. Set the stored quality to `realfilm` to select it in a test profile.

Apply `realfilm-1.4.4.patch` on top of 1.4.3 to make Realfilm the default and migrate the old FSR1 preference to Realfilm. This release removes the FSR1 renderer. It can fall back to bicubic, bilinear, or native playback as GPU support and workload require.

Apply `captions-1.4.5.patch` on top of 1.4.4 for English subtitle tracks on prerecorded video. Use Alt+Shift+Y or the extension popup to select a track. The popup also accepts a local SRT or WebVTT file. Use LB to turn off the separate Whisper overlay while using a timed track to avoid displaying two sets of subtitles. The Realfilm overlay follows the video clock and uses inline WebVTT word timestamps when present. Firefox renders complete phrases in direct video fullscreen. YouTube can use its English or Auto-translate menu, and Prime opens its subtitle menu for manual selection.

Apply `iframe-ahead-1.4.7.patch` on top of 1.4.5 for locally generated subtitles from a clear audio buffer. Install `runtime/speech/captions/claw-vod-speech` in the Claw launcher integration. Place `claw_vod_speech.json` in Firefox’s `/usr/lib/mozilla/native-messaging-hosts` inside the application runtime. Create both the `mozilla` and `native-messaging-hosts` directories with mode `0755` and install the manifest with mode `0644` so Firefox can read it as the app user. The host accepts bounded audio from the add-on and uses the prepared Whisper Large v3 NPU cache.

Apply `iframe-ahead-1.4.8.patch` on top of 1.4.7 to account for the player's audio timestamp offset and routine removal of already-played buffer data. The add-on keeps a bounded set of audio fragments around the current playback position and removes generated cues when the player evicts or replaces their upcoming audio. Generated captions use white text with a black outline and a transparent background.

Apply `iframe-ahead-1.4.9.patch` on top of 1.4.8 for pale gold generated captions. It divides long translations into successive captions of up to two lines and keeps the black outline and transparent background. When the scaler canvas is visible, the generated track is hidden from the native renderer and drawn by the scaler overlay. Firefox draws it directly when the scaler is inactive. The scaler samples synchronous GPU cost during diagnostics or when its render rate falls below its existing threshold.

Apply `iframe-ahead-1.4.10.patch` on top of 1.4.9 to keep the generated track exclusive if the video player later enables its own subtitle track. Stopping generation restores the track modes changed by the add-on.

Apply `iframe-ahead-1.4.11.patch` on top of 1.4.10 to keep the video playing while subtitles are prepared. The add-on schedules cues that are ready in time, retries after a seek when the player buffers more audio, and reuses decoded audio from one overlapping window. Successful shortcut commands are silent.

Apply `iframe-ahead-1.4.12.patch` on top of 1.4.11 to copy decoded audio channels in bulk before mixing them. This avoids blocking Firefox's video rendering while processing individual samples and preserves the mixed PCM.

Apply `iframe-ahead-1.4.13.patch` on top of 1.4.12 to start generated captions automatically for a compatible prerecorded video in the active tab. The verified embedded player, short direct HTTPS video files and clear static HLS with a separate supported audio track can start automatically. LB or Alt+Shift+Z toggles generation and the setting persists across navigation.

Apply `iframe-ahead-1.4.14.patch` on top of 1.4.13 for speech boundaries measured by the local Silero detector. Install the matching `claw-vod-speech`, `backend.py` and `speech_activity.py`. The add-on schedules each returned segment against the original audio sample clock.

Apply `iframe-ahead-1.4.15.patch` on top of 1.4.14 for cancellable caption startup and safe restart after a rapid LB toggle. Append `browser-cursor-hidden.css` to the Claw Firefox profile's `chrome/userContent.css`. The tactical crosshair appears on pointer movement and hides on touch or after three seconds of inactivity.

For other compatible embedded players, press Alt+Shift+J to select the player and reload the page. Press Alt+Shift+K to confirm the prerecorded timeline, then use LB or Alt+Shift+Z to start the generated track. Alt+Shift+J also disarms manual capture in that tab. Embedded playback requires clear AAC in its own MediaSource buffer.

The Claw trial uses a disposable Firefox profile. Regular Firefox installation requires Mozilla signing. Use one video-enhancement extension at a time.
