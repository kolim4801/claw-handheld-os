import os
from pathlib import Path
import tempfile
import unittest

from firefox_audio import FirefoxStream, is_claw_firefox, record_command, select_firefox_streams


SINKS = [
    {"index": 10, "monitor_source": "hdmi.monitor"},
    {"index": 20, "monitor_source": "analog.monitor"},
    {"index": 30, "monitor_source": "@DEFAULT_SOURCE@"},
]


def sink_input(index, *, sink=10, pid="1234", binary="firefox", app="Firefox",
               media_class="Stream/Output/Audio", corked=False):
    return {
        "index": index,
        "sink": sink,
        "corked": corked,
        "properties": {
            "application.name": app,
            "application.process.binary": binary,
            "application.process.id": pid,
            "media.class": media_class,
        },
    }


class FirefoxAudioTests(unittest.TestCase):
    def test_selects_verified_active_firefox_streams_newest_first(self):
        inputs = [
            sink_input(35),
            sink_input(23, sink=20),
            sink_input(81, binary="steam", app="Steam"),
            sink_input(82, pid="9999"),  # Display properties alone are insufficient.
            sink_input(83, media_class="Stream/Input/Audio"),
            sink_input(84, corked=True),
            sink_input(85, sink=30),  # Never capture a default source or physical mic.
            sink_input(86, sink=999),
            sink_input(87, pid="-1"),
        ]
        self.assertEqual(
            select_firefox_streams(inputs, SINKS, lambda pid: pid == 1234),
            [FirefoxStream(35, "hdmi.monitor", 1234), FirefoxStream(23, "analog.monitor", 1234)],
        )

    def test_requires_the_claw_profile_and_firefox_process(self):
        with tempfile.TemporaryDirectory() as arena:
            proc = Path(arena)
            status = proc / "1234"
            status.mkdir()
            (status / "comm").write_text("firefox\n")
            profile = Path("/home/demo/.local/share/claw-sdl/browser-profile")
            (status / "cmdline").write_bytes(b"firefox\0--profile\0" + os.fsencode(profile) + b"\0")
            self.assertTrue(is_claw_firefox(1234, profile, proc))
            self.assertFalse(is_claw_firefox(1234, profile.parent / "other", proc))
            (status / "comm").write_text("other\n")
            self.assertFalse(is_claw_firefox(1234, profile, proc))
            self.assertFalse(is_claw_firefox(9999, profile, proc))

    def test_command_pins_sink_input_and_output_monitor(self):
        args = record_command(FirefoxStream(35, "hdmi.monitor", 1234))
        self.assertEqual(args[:1], ["parec"])
        for value in ("--raw", "--format=s16le", "--rate=16000", "--channels=1",
                      "--device=hdmi.monitor", "--monitor-stream=35",
                      "--property=node.dont-fallback=true",
                      "--property=node.dont-reconnect=true"):
            self.assertIn(value, args)
        with self.assertRaises(ValueError):
            record_command(FirefoxStream(35, "@DEFAULT_SOURCE@", 1234))


if __name__ == "__main__":
    unittest.main()
