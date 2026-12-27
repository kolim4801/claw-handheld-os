import os
from pathlib import Path
import tempfile
import unittest
import time
import json
import struct
import subprocess
import sys
from caption_controller import pause_reason

HOST = Path(__file__).with_name("claw-vod-speech")
ADDON = "video-quality@claw-buildroot.local"

class ProviderLeaseTests(unittest.TestCase):
    def test_owner_lifetime_and_speech_owner_are_independent(self):
        with tempfile.TemporaryDirectory() as runtime:
            path = Path(runtime)
            with subprocess.Popen([sys.executable, HOST, "unused", ADDON],
                                  env={**os.environ, "XDG_RUNTIME_DIR": runtime},
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE) as host:
                raw = json.dumps({"type": "provider-captions"}).encode()
                host.stdin.write(struct.pack("=I", len(raw)) + raw)
                host.stdin.flush()
                deadline = time.monotonic() + 2
                while pause_reason(path) != "provider" and time.monotonic() < deadline and host.poll() is None:
                    time.sleep(.01)
                try:
                    self.assertEqual(pause_reason(path), "provider")
                    marker, = path.glob("claw-provider-captions.*.active")
                    past = time.time() - 10
                    os.utime(marker, (past, past))
                    self.assertIsNone(pause_reason(path))
                    (path / "claw-vod-speech.active").touch()
                finally:
                    host.stdin.close()
                host.wait(timeout=2)
                self.assertFalse(marker.exists())
                self.assertEqual(pause_reason(path), "ahead")
