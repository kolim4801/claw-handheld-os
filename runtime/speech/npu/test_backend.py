import base64
import io
import json
from pathlib import Path
import tempfile
import unittest
import wave

import backend
from backend import decode_request, decoder_task, read_wave, serve, speech_windows


class SpeechBackendTests(unittest.TestCase):
    def test_caption_policy_preserves_english_and_translates_supported_speech(self):
        self.assertEqual(decoder_task("captions", "<|en|>"), "transcribe")
        self.assertEqual(decoder_task("captions", "de"), "translate")
        self.assertEqual(decoder_task("captions", "ko"), "translate")
        self.assertEqual(decoder_task("caption-preview", "en"), "transcribe")
        self.assertEqual(decoder_task("caption-preview", "<|de|>"), "translate")
        self.assertIsNone(decoder_task("captions", ""))
        self.assertEqual(decoder_task("transcribe", "ko"), "transcribe")
        self.assertEqual(decoder_task("translate", "ko"), "translate")

    def test_caption_request_has_a_distinct_task(self):
        self.assertEqual(decode_request('{"task":"captions","pcm":"AAAAAA=="}'), ("captions", b"\x00" * 4))
        self.assertEqual(decode_request('{"task":"caption-preview","pcm":"AAAAAA=="}'), ("caption-preview", b"\x00" * 4))

    def test_pipe_routes_each_audio_chunk_in_order(self):
        requests = io.StringIO(
            json.dumps({"task": "translate", "pcm": base64.b64encode(b"\x00\x80").decode()})
            + "\n"
            + json.dumps({"task": "transcribe", "pcm": base64.b64encode(b"\x20\x00").decode()})
            + "\n"
        )
        output = io.StringIO()
        heard = []

        def recognize(task, pcm):
            heard.append((task, pcm))
            return " English caption " if task == "translate" else " Deutsches Diktat "

        serve(requests, output, recognize)
        self.assertEqual(heard, [("translate", b"\x00\x80"), ("transcribe", b"\x20\x00")])
        self.assertEqual(
            [json.loads(line) for line in output.getvalue().splitlines()],
            [{"text": "English caption"}, {"text": "Deutsches Diktat"}],
        )

    def test_pipe_recovers_after_invalid_task_or_pcm(self):
        output = io.StringIO()
        audio = io.StringIO(
            '{"task":"delete","pcm":"AAAA"}\n'
            '{"task":"translate","pcm":"@@@"}\n'
            '{"task":"translate","pcm":"AA=="}\n'
            '{"task":"translate","pcm":"AAAAAA=="}\n'
        )
        calls = []

        def recognize(*args):
            calls.append(args)
            return "OK"

        serve(audio, output, recognize)
        results = [json.loads(line) for line in output.getvalue().splitlines()]
        self.assertTrue(all(result.get("error") for result in results[:3]))
        self.assertEqual(results[-1], {"text": "OK"})
        self.assertEqual(calls, [("translate", b"\x00" * 4)])

    def test_long_clip_is_split_at_nearby_quiet_audio(self):
        # 34 seconds of signal with a pause near the NPU processing boundary.
        rate = 16000
        clip = [1] * (34 * rate)
        quiet = 23 * rate + 3200
        clip[quiet - 640 : quiet + 640] = [0] * 1280
        chunks = list(speech_windows(clip))
        self.assertEqual(len(chunks), 2)
        self.assertEqual(sum(map(len, chunks)), len(clip))
        split = len(chunks[0])
        self.assertLessEqual(split, 24 * rate)
        self.assertLessEqual(abs(split - quiet), 640)

    def test_short_model_config_splits_long_dictation_without_losing_samples(self):
        rate = 16000
        clip = [1] * (19 * rate)
        quiet = 6 * rate + 6400
        clip[quiet - 1600 : quiet + 1600] = [0] * 3200
        brief_pause = 7 * rate + 3200
        clip[brief_pause - 320 : brief_pause + 320] = [0] * 640
        with tempfile.TemporaryDirectory() as arena:
            model = Path(arena)
            (model / "preprocessor_config.json").write_text('{"chunk_length": 10}')
            limit = backend.model_window_seconds(model)
        self.assertEqual(limit, 8)
        chunks = list(speech_windows(clip, limit))
        self.assertTrue(all(0 < len(chunk) <= 8 * rate for chunk in chunks))
        self.assertLessEqual(abs(len(chunks[0]) - quiet), 640)
        self.assertEqual([sample for chunk in chunks for sample in chunk], clip)

    def test_wave_rejects_mismatched_format(self):
        with tempfile.TemporaryDirectory() as arena:
            path = Path(arena) / "speech.wav"
            with wave.open(str(path), "wb") as target:
                target.setparams((1, 2, 16000, 0, "NONE", "not compressed"))
                target.writeframes(b"\xff\x7f")
            self.assertEqual(read_wave(path), b"\xff\x7f")
            with wave.open(str(path), "wb") as target:
                target.setparams((2, 2, 48000, 0, "NONE", "not compressed"))
                target.writeframes(b"\x00" * 4)
            with self.assertRaises(ValueError):
                read_wave(path)


if __name__ == "__main__":
    unittest.main()
