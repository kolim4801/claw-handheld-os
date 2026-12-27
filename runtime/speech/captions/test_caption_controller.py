import asyncio
import json
import os
import struct
import tempfile
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, patch

import caption_controller as controller
from firefox_audio import FirefoxStream
from caption_controller import Segmenter, caption_text, cue_expiry, decode_segment, pause_reason


class UtteranceTests(unittest.TestCase):
    @staticmethod
    def frame(amplitude):
        return struct.pack("<512h", *([amplitude, -amplitude] * 256))

    def test_silence_is_ignored_and_a_short_utterance_keeps_context(self):
        cutter = Segmenter(lambda frame, rate: any(frame))
        silence = self.frame(0)
        speech = self.frame(4000)
        self.assertFalse(any(cutter.push(silence) for _ in range(80)))
        self.assertFalse(any(cutter.push(speech) for _ in range(13)))
        finished = [result for _ in range(40) if (result := cutter.push(silence))]
        self.assertEqual(len(finished), 1)
        self.assertTrue(finished[0].startswith(silence))
        self.assertIn(speech * 13, finished[0])
        self.assertLess(len(finished[0]), 1024 * 39)

    def test_continuous_speech_is_cut_into_bounded_chunks(self):
        cutter = Segmenter(lambda frame, rate: any(frame))
        speech = self.frame(4000)
        finished = [result for _ in range(206) if (result := cutter.push(speech)) and cutter.complete]
        self.assertEqual([len(item) for item in finished], [105 * 1024] * 2)

    def test_first_preview_stays_early_and_medium_has_room_to_finish(self):
        cutter = Segmenter(lambda frame, rate: any(frame))
        silence = self.frame(0)
        speech = self.frame(4000)
        for _ in range(8):
            cutter.push(silence)
        previews = [(i, clip) for i in range(1, 91) if (clip := cutter.push(speech))]
        self.assertEqual([i for i, _ in previews], [14, 32, 50, 68])
        self.assertTrue(all(clip.endswith(speech * i) for i, clip in previews))
        self.assertFalse(any(cutter.push(silence) for _ in range(6)))
        final = cutter.push(silence)
        self.assertTrue(cutter.complete)
        self.assertIn(speech * 90, final)

    def test_empty_and_noise_only_cues_hide_overlay(self):
        for text in (" ... ", "\u200b—", "[Music]", "(applause)", "♪♫"):
            self.assertEqual(caption_text(text), "")
        self.assertEqual(caption_text("[Music]  Hello\u200b there!"), "Hello there!")

    def test_isolated_function_words_are_hidden_without_removing_dialogue(self):
        for text in ("You", "You ..", "I…", "The—"):
            self.assertEqual(caption_text(text), "")
        for text in ("You?", "Wait!", "You were right.", "No."):
            self.assertEqual(caption_text(text), text)

    def test_preview_keeps_all_decoded_words(self):
        self.assertEqual(caption_text("The train leaves in", provisional=True), "The train leaves in")
        self.assertEqual(
            caption_text("I like to drink coffee and read every novel.", provisional=True),
            "I like to drink coffee and read every novel.",
        )
        self.assertEqual(caption_text("I drink coffee.", provisional=True), "I drink coffee.")
        self.assertEqual(caption_text("The train leaves early tomorrow."), "The train leaves early tomorrow.")

    def test_a_transient_does_not_produce_a_caption(self):
        cutter = Segmenter(lambda frame, rate: any(frame))
        self.assertIsNone(cutter.push(self.frame(5000)))
        self.assertFalse(any(cutter.push(self.frame(0)) for _ in range(80)))

    def test_slightly_late_final_stays_readable_but_stale_cues_are_dropped(self):
        self.assertAlmostEqual(cue_expiry(10, 10.3, complete=False), 11.65)
        self.assertAlmostEqual(cue_expiry(10, 11.6, complete=False), 12.25)
        self.assertIsNone(cue_expiry(10, 11.7, complete=False))
        self.assertGreaterEqual(cue_expiry(10, 12.52, complete=True), 13.77)
        self.assertIsNone(cue_expiry(10, 14.01, complete=True))


class DecodeTests(unittest.IsolatedAsyncioTestCase):
    async def test_close_releases_worker_after_sandbox_wrapper_exits(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            marker = root / "eof"
            wrapper = root / "speech"
            wrapper.write_text(
                "#!/usr/bin/env python3\n"
                "import os, sys\n"
                "from pathlib import Path\n"
                "if os.fork():\n"
                "    os._exit(0)\n"
                "if os.environ.get('CLAW_SPEECH_READY_HANDSHAKE') == '1':\n"
                "    print('{\042ready\042:true}', flush=True)\n"
                "sys.stdin.read()\n"
                f"Path({str(marker)!r}).touch()\n"
            )
            wrapper.chmod(0o755)
            speech = controller.EnglishSpeech(str(wrapper))
            self.assertTrue(await speech.start())
            worker = speech.worker

            async def wrapped_process_exited():
                while worker.returncode is None:
                    await asyncio.sleep(0.01)

            try:
                await asyncio.wait_for(wrapped_process_exited(), 2)
                await speech.close()
                self.assertTrue(worker.stdin.is_closing())
                self.assertEqual(await asyncio.wait_for(worker.stdout.read(), 2), b"")
                self.assertTrue(marker.exists())
            finally:
                worker.stdin.close()
                await asyncio.wait_for(worker.stdout.read(), 2)

    async def test_old_preview_does_not_delay_final(self):
        queued = asyncio.Queue()
        queued.put_nowait((10, b"old preview", False))
        queued.put_nowait((10, b"final", True))
        translate = AsyncMock(return_value="The complete sentence.")
        with patch("caption_controller.time.monotonic", return_value=10.6):
            self.assertIsNone(await decode_segment(queued, translate))
            self.assertEqual(await decode_segment(queued, translate), (10, "The complete sentence.", True))
        translate.assert_awaited_once_with(b"final", True)

    async def test_fresh_preview_is_sent_as_an_interim_request(self):
        queued = asyncio.Queue()
        queued.put_nowait((10, b"recent preview", False))
        translate = AsyncMock(return_value="Preliminary text.")
        with patch("caption_controller.time.monotonic", return_value=10.2):
            self.assertEqual(await decode_segment(queued, translate), (10, "Preliminary text.", False))
        translate.assert_awaited_once_with(b"recent preview", False)


class SchedulingTests(unittest.TestCase):
    def test_newest_final_survives_following_previews_and_obsolete_work_is_replaced(self):
        queue = controller.PendingCaptions()
        for item in ((1, b"a", False), (2, b"b", True), (3, b"c", False),
                     (4, b"d", True), (5, b"e", False), (6, b"f", False)):
            queue.put_nowait(item)
        self.assertEqual(queue.get_nowait(), (4, b"d", True))
        self.assertEqual(queue.get_nowait(), (6, b"f", False))
        self.assertTrue(queue.empty())


class OverlayIntegrationTests(unittest.IsolatedAsyncioTestCase):
    async def test_speech_starts_only_when_needed(self):
        args = SimpleNamespace(overlay="unused", speech="unused", app_id="test", browser_pid=os.getpid())
        stream = FirefoxStream(17, "fixture.monitor", os.getpid())
        for ahead in (False, True):
            with self.subTest(ahead=ahead), \
                 tempfile.TemporaryDirectory(dir="/srv/storage/tmp") as runtime, \
                 patch.dict(os.environ, XDG_RUNTIME_DIR=runtime), \
                 patch.object(controller, "EnglishSpeech") as speech_factory, \
                 patch.object(controller, "select_source", AsyncMock(return_value=stream if ahead else None)), \
                 patch.object(controller, "stream_audio", AsyncMock()) as capture, \
                 patch.object(controller, "process_running", side_effect=[True, False]), \
                 patch.object(asyncio.get_running_loop(), "add_signal_handler"):
                if ahead:
                    (Path(runtime) / "claw-vod-speech.active").touch()
                    self.assertEqual(pause_reason(Path(runtime)), "ahead")
                speech = speech_factory.return_value = AsyncMock()
                await controller.run(args)
                speech.start.assert_not_awaited()
                capture.assert_not_awaited()

    async def test_ahead_pause_closes_idle_speech_once(self):
        args = SimpleNamespace(overlay="unused", speech="unused", app_id="test", browser_pid=os.getpid())
        stream = FirefoxStream(17, "fixture.monitor", os.getpid())
        closed = asyncio.Event()
        speech = AsyncMock()
        speech.translate.return_value = "Decoded segment."
        speech.close.side_effect = closed.set

        async def capture(command, queue, vad_model):
            queue.put_nowait((time.monotonic(), b"segment", True))
            await asyncio.Event().wait()

        async def show(text, force=False):
            if text == "Decoded segment.":
                # The controller clears the decode task before displaying its result.
                marker.touch()

        with tempfile.TemporaryDirectory(dir="/srv/storage/tmp") as runtime, \
             patch.dict(os.environ, XDG_RUNTIME_DIR=runtime), \
             patch.object(controller, "select_source", AsyncMock(return_value=stream)), \
             patch.object(controller, "stream_audio", capture), \
             patch.object(controller.CaptionOverlay, "show", side_effect=show), \
             patch.object(controller, "EnglishSpeech", return_value=speech), \
             patch.object(asyncio.get_running_loop(), "add_signal_handler") as signal_handler:
            marker = Path(runtime) / "claw-vod-speech.active"
            service = asyncio.create_task(controller.run(args))
            try:
                await asyncio.wait_for(closed.wait(), 2)
                self.assertEqual(pause_reason(Path(runtime)), "ahead")
                speech.translate.assert_awaited_once_with(b"segment", True)
                speech.close.assert_awaited_once()
            finally:
                signal_handler.call_args.args[1]()
                await asyncio.wait_for(service, 2)
            speech.close.assert_awaited_once()

    async def test_source_change_discards_old_reply_and_reuses_warm_worker(self):
        await self.check_source_change("reply")

    async def test_stalled_old_request_releases_new_source(self):
        await self.check_source_change("timeout")

    async def test_manual_pause_cancels_draining_request(self):
        await self.check_source_change("pause")

    async def check_source_change(self, outcome):
        old = FirefoxStream(17, "fixture.monitor", os.getpid())
        new = FirefoxStream(18, "fixture.monitor", os.getpid())
        active = old
        release = asyncio.Event()
        delivered = asyncio.Event()
        closed = asyncio.Event()
        visible = []
        speech = AsyncMock()
        speech.close.side_effect = closed.set

        async def translate(pcm, complete):
            nonlocal active
            if pcm == b"old":
                active = new
                await release.wait()
                return "Old source."
            return "New source."

        async def capture(command, queue, vad_model):
            self.assertEqual(vad_model, controller.DEFAULT_VAD_MODEL)
            if active == new and outcome == "reply":
                release.set()
            if active == new and outcome == "pause":
                (Path(runtime) / "claw-firefox-captions.disabled").touch()
            queue.put_nowait((time.monotonic(), b"new" if active == new else b"old", True))
            await asyncio.Event().wait()

        async def show(text, force=False):
            visible.append(text)
            if text == "New source.":
                delivered.set()

        speech.translate.side_effect = translate
        args = SimpleNamespace(overlay="unused", speech="unused", app_id="test", browser_pid=os.getpid())
        with tempfile.TemporaryDirectory() as runtime, patch.dict(os.environ, XDG_RUNTIME_DIR=runtime), \
             patch.object(controller, "SOURCE_DRAIN_SECONDS", 0.1 if outcome == "timeout" else 10), \
             patch.object(controller, "select_source", AsyncMock(side_effect=lambda *_: active)), \
             patch.object(controller, "stream_audio", capture), \
             patch.object(controller.CaptionOverlay, "show", side_effect=show), \
             patch.object(controller, "EnglishSpeech", return_value=speech), \
             patch.object(asyncio.get_running_loop(), "add_signal_handler") as signal_handler:
            service = asyncio.create_task(controller.run(args))
            try:
                await asyncio.wait_for((closed if outcome == "pause" else delivered).wait(), 2)
                if outcome == "reply":
                    speech.close.assert_not_awaited()
                else:
                    speech.close.assert_awaited_once()
                if outcome == "pause":
                    self.assertNotIn("New source.", visible)
                self.assertNotIn("Old source.", visible)
            finally:
                signal_handler.call_args.args[1]()
                await asyncio.wait_for(service, 2)

    async def test_next_spoken_cue_can_replace_a_held_line(self):
        preceding = "I like to drink coffee and read the newspaper every morning."
        for complete in (True, False):
            with self.subTest(complete=complete):
                overlay = controller.CaptionOverlay("unused")
                pending = controller.PendingCaptions()

                async def show(text, force=False):
                    overlay.last = text
                    return True

                with patch.object(overlay, "show", side_effect=show), \
                     patch.object(controller.time, "monotonic") as clock:
                    clock.return_value = 10.0
                    pending.put_nowait((10.0, preceding, True))
                    await overlay.refresh(pending)
                    clock.return_value = 10.54
                    if not complete:
                        pending.put_nowait((10.3, "[Music]", True))
                    pending.put_nowait((10.4, "Come with me.", complete))
                    await overlay.refresh(pending)
                    self.assertEqual(overlay.last, preceding)
                    clock.return_value = 10.55
                    await overlay.refresh(pending)
                    self.assertEqual(overlay.last, "Come with me.")

    async def test_noise_and_expired_final_do_not_preempt_reading(self):
        preceding = "I like to drink coffee and read the newspaper every morning."
        for item in ((11.4, "[Music]", False), (11.4, "[Music]", True), (7.0, "Expired words.", True)):
            with self.subTest(item=item):
                overlay = controller.CaptionOverlay("unused")
                pending = controller.PendingCaptions()

                async def show(text, force=False):
                    overlay.last = text
                    return True

                with patch.object(overlay, "show", side_effect=show), \
                     patch.object(controller.time, "monotonic") as clock:
                    clock.return_value = 10.0
                    pending.put_nowait((10.0, preceding, True))
                    await overlay.refresh(pending)
                    clock.return_value = 11.5
                    pending.put_nowait(item)
                    await overlay.refresh(pending)
                    self.assertEqual(overlay.last, preceding)

    async def test_slow_final_reaches_overlay_before_the_next_preview(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            log = root / "display.jsonl"
            worker = root / "recognize"
            worker.write_text(
                "#!/usr/bin/env python3\n"
                "import base64, json, os, sys, time\n"
                "if os.environ.get('CLAW_SPEECH_READY_HANDSHAKE') == '1':\n"
                "    print('{\042ready\042:true}', flush=True)\n"
                "for line in sys.stdin:\n"
                "    request = json.loads(line)\n"
                "    final = request['task'] == 'captions'\n"
                "    time.sleep(2.22 if final else 0.01)\n"
                "    text = 'Medium final.' if final else base64.b64decode(request['pcm']).decode()\n"
                "    print(json.dumps({'text': text}), flush=True)\n"
            )
            overlay = root / "overlay"
            overlay.write_text(
                "#!/usr/bin/env python3\n"
                "import json, sys, time\n"
                f"with open({str(log)!r}, 'w') as stream:\n"
                "    for line in sys.stdin:\n"
                "        print(json.dumps([time.monotonic(), line.strip()]), file=stream, flush=True)\n"
            )
            for executable in (worker, overlay):
                executable.chmod(0o755)

            def events():
                return [json.loads(line) for line in log.read_text().splitlines()] if log.exists() else []

            async def seen(text):
                async def wait():
                    while not any(line == text for stamp, line in events()):
                        await asyncio.sleep(0.01)
                await asyncio.wait_for(wait(), 5)

            ended = []

            async def fixture(command, queue, vad_model):
                queue.put_nowait((time.monotonic(), b"Small preview.", False))
                await seen("Small preview.")
                ended.append(time.monotonic() - 0.30)
                queue.put_nowait((ended[0], b"final audio", True))
                await seen("Medium final.")
                queue.put_nowait((time.monotonic(), b"Another preview.", False))
                await asyncio.Event().wait()

            args = SimpleNamespace(overlay=str(overlay), speech=str(worker), app_id="test", browser_pid=os.getpid())
            source = FirefoxStream(17, "fixture.monitor", os.getpid())
            with patch.dict(os.environ, XDG_RUNTIME_DIR=directory), \
                 patch.object(controller, "select_source", AsyncMock(return_value=source)), \
                 patch.object(controller, "stream_audio", fixture), \
                 patch.object(asyncio.get_running_loop(), "add_signal_handler") as register:
                service = asyncio.create_task(controller.run(args))
                try:
                    await seen("Medium final.")
                    await seen("Another preview.")
                finally:
                    register.call_args.args[1]()
                    await asyncio.wait_for(service, 2)
            displayed = {line: stamp for stamp, line in events() if line}
            self.assertGreaterEqual(displayed["Medium final."] - ended[0], 2.52)
            self.assertGreaterEqual(displayed["Another preview."] - displayed["Medium final."], 0.54)
            covered = [line for stamp, line in events() if displayed["Medium final."] < stamp < displayed["Another preview."]]
            self.assertEqual(covered, [])


    async def test_no_speech_during_final_hold_cannot_clear_it(self):
        overlay = controller.CaptionOverlay("unused")
        overlay.last = "This was heard."
        overlay.hold_until = time.monotonic() + 1
        overlay.expires = overlay.hold_until
        queue = controller.PendingCaptions()
        queue.put_nowait((time.monotonic(), "[Music]", True))
        with patch.object(overlay, "show", AsyncMock()) as show:
            await overlay.refresh(queue)
            show.assert_not_awaited()
            overlay.hold_until = overlay.expires = time.monotonic()
            await overlay.refresh(queue)
            show.assert_awaited_once_with("")

    async def test_manual_pause_clears_held_final_before_capture_teardown(self):
        with tempfile.TemporaryDirectory() as directory:
            flag = Path(directory) / "claw-firefox-captions.disabled"
            overlay = controller.CaptionOverlay("unused")
            during_teardown = []
            stopped = asyncio.Event()

            async def show(text, force=False):
                overlay.last = text
                if text:
                    flag.touch()
                return True

            async def fixture(command, queue, vad_model):
                queue.put_nowait((time.monotonic(), b"speech", True))
                try:
                    await asyncio.Event().wait()
                finally:
                    during_teardown.append(overlay.last)
                    stopped.set()

            args = SimpleNamespace(overlay="unused", speech="unused", app_id="test", browser_pid=os.getpid())
            source = FirefoxStream(17, "fixture.monitor", os.getpid())
            speech = AsyncMock()
            speech.translate.return_value = "Recognized speech."
            with patch.dict(os.environ, XDG_RUNTIME_DIR=directory), \
                 patch.object(controller, "CaptionOverlay", return_value=overlay), \
                 patch.object(overlay, "show", side_effect=show), \
                 patch.object(controller, "EnglishSpeech", return_value=speech), \
                 patch.object(controller, "select_source", AsyncMock(return_value=source)), \
                 patch.object(controller, "stream_audio", fixture), \
                 patch.object(asyncio.get_running_loop(), "add_signal_handler") as register:
                service = asyncio.create_task(controller.run(args))
                try:
                    await asyncio.wait_for(stopped.wait(), 2)
                    self.assertTrue(flag.exists())
                    self.assertEqual(during_teardown, [""])
                finally:
                    register.call_args.args[1]()
                    await asyncio.wait_for(service, 2)


class PauseTests(unittest.TestCase):
    def test_lb_sentinel_disables_captions_until_removed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            flag = root / "claw-firefox-captions.disabled"
            self.assertIsNone(pause_reason(root))
            flag.touch()
            self.assertEqual(pause_reason(root), "manual")
            flag.unlink()
            self.assertIsNone(pause_reason(root))

    def test_visible_sdl_keyboard_and_pending_dictation_pause(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            running = lambda pid: pid == 123
            self.assertIsNone(pause_reason(root, running))
            state = root / "claw-osk-edp.json"
            state.write_text(json.dumps({"pid": 123, "visible": True}))
            self.assertIsNone(pause_reason(root, running))
            state = root / "claw-sdl-keyboard.json"
            state.write_text(json.dumps({"pid": 123, "visible": True}))
            self.assertEqual(pause_reason(root, running), "keyboard")
            state.write_text(json.dumps({"pid": 456, "visible": True}))
            self.assertIsNone(pause_reason(root, running))
            (root / "claw-dictation.json").write_text(json.dumps({"pid": 123, "phase": "transcribing"}))
            self.assertEqual(pause_reason(root, running), "dictation")

    def test_fresh_vod_speech_activity_pauses_captions(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            flag = root / "claw-vod-speech.active"
            flag.touch()
            self.assertEqual(pause_reason(root), "ahead")
            stale = time.time() - 21
            os.utime(flag, (stale, stale))
            self.assertIsNone(pause_reason(root))


if __name__ == "__main__":
    unittest.main()
