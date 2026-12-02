"""Command-level tests with local sources and providers."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
LOOK = ROOT / "build/kilix-look"
FAKE = f"python3 {ROOT}/tests/fake_detect.py"


class Commands(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.path = Path(self.temp.name)
        self.env = dict(os.environ, PATH=f"{self.path}:{os.environ['PATH']}",
                        KILIX_LOOK_HOME=str(self.path / "look"),
                        KILIX_OBJECT_DETECTOR=FAKE)

    def tool(self, name, body):
        file = self.path / name
        file.write_text("#!/bin/sh\n" + body + "\n")
        file.chmod(0o755)

    def run_look(self, *args):
        return subprocess.run([LOOK, *args], env=self.env, capture_output=True,
                              text=True, timeout=12)

    def test_image_display_redacts_both_outcomes(self):
        source = "rtsp://fixture:synthetic-marker@example.invalid/input"
        self.tool("ffmpeg", "head -c 16384 /dev/zero")
        for ok in (False, True):
            with self.subTest(ok=ok):
                self.tool("ffprobe", "echo 64x64" if ok else "exit 1")
                if not ok:
                    self.tool("ffmpeg", "exit 1")
                else:
                    self.tool("ffmpeg", "head -c 16384 /dev/zero")
                r = self.run_look("image", source)
                self.assertEqual(r.returncode, 0 if ok else 1)
                self.assertNotIn("synthetic-marker", r.stdout + r.stderr)
                self.assertIn("example.invalid/input", r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
