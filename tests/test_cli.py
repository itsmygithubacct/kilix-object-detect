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

    def test_model_failures_and_noisy_startup(self):
        import struct
        backend = ROOT / "tools/kilix-look-detect"
        self.env["PYTHONPATH"] = str(self.path)
        module = self.path / "ultralytics.py"
        def run():
            return subprocess.run(["python3", backend, "--geometry", "1x1"],
                                  input=bytes(4), capture_output=True, env=self.env,
                                  timeout=5)
        module.write_text("raise RuntimeError('missing weights')\n")
        r = run()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn(b"missing weights", r.stderr)
        self.assertEqual(r.stdout, b"")
        (self.path / "numpy.py").write_text(
            "uint8 = int\nclass Image:\n"
            " def reshape(self, dims): return self\n"
            " def __getitem__(self, key): return self\n"
            "def frombuffer(*args, **kwargs): return Image()\n")
        module.write_text(
            "import os\nos.write(1,b'loading model\\n')\n"
            "class Conf(list):\n def argsort(self, descending): return [0]\n"
            "class Coords(list):\n def tolist(self): return self\n"
            "class Boxes:\n conf=Conf([.9]); cls=[0]; xyxy=[Coords([0,0,1,1])]\n"
            "class YOLO:\n boxes=Boxes()\n def __init__(self,name): pass\n"
            " def predict(self,*args,**kw): return [self]\n")
        r = run()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn(b"loading model", r.stderr)
        self.assertEqual(len(r.stdout), 480)
        self.assertAlmostEqual(struct.unpack_from("<f", r.stdout, 4)[0], .9)
        crowded = module.read_text().replace("return [0]", "return range(len(self))")
        crowded = crowded.replace("Conf([.9]); cls=[0]; xyxy=[Coords([0,0,1,1])]",
                                  "Conf([.95]*20+[.9]); cls=[61]*20+[0]; xyxy=[Coords([0,0,1,1])]*21")
        module.write_text(crowded)
        self.env["KILIX_LOOK_CLASSES"] = "0,2"
        r = run()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(struct.unpack_from("<f",r.stdout)[0], 0)
        self.assertAlmostEqual(struct.unpack_from("<f",r.stdout,4)[0], .9)
        module.write_text("class YOLO:\n def __init__(self,name): pass\n"
                          " def predict(self,*args,**kw): raise ValueError('failed inference')\n")
        r = run()
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(r.stdout, b"")

    def test_archive_is_consumed_once_in_order(self):
        colors = list(range(20, 180, 20))
        clip = self.path / "sequence.mkv"
        raw = b"".join(bytes([v,v,v,255]) * 4096 for v in colors)
        subprocess.run(["ffmpeg","-v","error","-f","rawvideo","-pix_fmt","bgra",
                        "-s","64x64","-r","30","-i","pipe:0","-threads","1",
                        "-c:v","ffv1",clip], input=raw, check=True)
        provider = self.path / "slow.py"
        provider.write_text("import sys,time\n"
            "while frame := sys.stdin.buffer.read(16384):\n"
            " with open(sys.argv[1],'a') as log: print(frame[0],file=log)\n"
            " time.sleep(.04)\n sys.stdout.buffer.write(bytes(480)); sys.stdout.buffer.flush()\n")
        seen = self.path / "seen"
        self.env["KILIX_OBJECT_DETECTOR"] = f"python3 {provider} {seen}"
        args = ["--decode","64x64","--size","64","--whole-frame","--fast","--seconds","3"]
        result = self.run_look("scan",clip,*args)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([int(v) for v in seen.read_text().splitlines()], colors)
        self.assertNotEqual(self.run_look("scan",self.path/"missing",*args).returncode, 0)

    def test_bad_numbers_are_usage_errors(self):
        backend = ROOT / "tools/kilix-look-detect"
        for args in (["--geometry","0x64"], ["--geometry","64x4097"],
                     ["--conf","nan"], ["--conf","1.01"]):
            with self.subTest(args=args):
                r = subprocess.run(["python3", backend, *args], stdin=subprocess.DEVNULL,
                                   capture_output=True, env=self.env, timeout=2)
                self.assertEqual(r.returncode, 2)
        for args in (["--threshold","oops"], ["--hear","nan"], ["--seconds","-1"],
                     ["--seconds","1oops"], ["--decode","64x64px"], ["--size","64.5"]):
            with self.subTest(args=args):
                self.assertEqual(self.run_look("image","unused",*args).returncode, 2)

    def test_watch_copies_before_releasing_slot(self):
        clip = self.path / "frames.mkv"
        subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=64x64:r=20",
                        "-t","2","-threads","1","-c:v","ffv1",clip], check=True)
        dest = self.path / "frame.ppm"
        r = subprocess.run([ROOT/"build/watch-slot","watch",clip,"--whole-frame",
                            "--decode","64x64","--render",dest,"--seconds","4"],
                           env=self.env, capture_output=True, timeout=8)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(dest.read_bytes()[-3:], bytes([64,64,64]))

    def test_image_matches_selected_rotated_stream(self):
        base, clip = self.path/"base.mp4", self.path/"rotated.mp4"
        subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","testsrc2=s=96x64",
                        "-f","lavfi","-i","color=green:s=128x80","-map","0:v","-map","1:v",
                        "-t","0.1","-threads","1","-c:v","mpeg4",base],check=True)
        subprocess.run(["ffmpeg","-v","error","-display_rotation:v:0","90","-i",base,
                        "-map","0:v","-disposition:v:0","0","-disposition:v:1","default",
                        "-c","copy",clip], check=True)
        expected = subprocess.check_output(["ffmpeg","-v","error","-i",clip,"-map","0:v:0",
                         "-frames:v","1","-vcodec","ppm","-f","image2pipe","pipe:1"])
        self.assertTrue(expected.startswith(b"P6\n64 96\n"))
        dest = self.path/"actual.ppm"
        self.env["FAKE_SCORE"] = "0"
        r = self.run_look("image",clip,"--render",dest)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(dest.read_bytes(), expected)

    def test_image_timeout_and_failed_render(self):
        import time
        header = "printf 'P6\\n64 64\\n255\\n'"
        for prefix in ("", header+";", header+"; head -c 12288 /dev/zero;"):
            with self.subTest(prefix=prefix):
                self.tool("ffmpeg", prefix + " exec sleep 4")
                start = time.monotonic()
                r = self.run_look("image","unused","--seconds","1")
                self.assertNotEqual(r.returncode, 0)
                self.assertIn("timed out",r.stderr)
                self.assertLess(time.monotonic()-start, 2.5)
        self.tool("ffmpeg",header+"; head -c 12288 /dev/zero")
        dest = self.path/"missing"/"out.ppm"
        r = self.run_look("image","fixture","--render",dest)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn(str(dest),r.stderr)

    def test_watch_remains_responsive_during_classification(self):
        clip = self.path/"sound.mkv"
        subprocess.run(["ffmpeg","-v","error","-f","lavfi","-i","color=s=64x64:r=20",
                        "-f","lavfi","-i","anullsrc=r=16000:cl=mono","-t","4",
                        "-threads","1","-c:v","ffv1","-c:a","pcm_s16le",clip],check=True)
        marker = self.path/"classifying"
        classifier = self.path/"slow.py"
        classifier.write_text("import os,sys,time\ntime.sleep(.2)\n"
            "assert len(sys.stdin.buffer.read(32000)) == 32000\n"
            "open(os.environ['TEST_BUSY_MARKER'],'w').close()\ntime.sleep(8)\n")
        self.env.update(TEST_BUSY_MARKER=str(marker),
                        KILIX_SOUND_CLASSIFIER=f"python3 {classifier}")
        r = subprocess.run([ROOT/"build/watch-slot","watch",clip,"--listen","--whole-frame",
                            "--decode","64x64","--seconds","9"],env=self.env,input=b"q",
                           capture_output=True,timeout=12)
        self.assertTrue(marker.exists())
        self.assertEqual(r.returncode,0,r.stderr)

    def test_quiet_logs_use_separate_files_in_fresh_data_home(self):
        import shutil
        import shlex
        clip = self.path/"streams.mkv"
        ffmpeg = shutil.which("ffmpeg")
        subprocess.run([ffmpeg,"-v","error","-f","lavfi","-i","color=s=64x64:r=20",
                        "-f","lavfi","-i","anullsrc=r=16000:cl=mono","-t","3",
                        "-threads","1","-c:v","ffv1","-c:a","pcm_s16le",clip],check=True)
        self.tool("ffmpeg", 'case " $* " in *" s16le "*) echo audio-marker >&2;; esac\n'
                            + "exec " + shlex.quote(ffmpeg) + ' "$@"')
        self.tool("object-model", "echo object-marker >&2\nexec python3 "
                  + shlex.quote(str(ROOT/"tests/fake_detect.py")) + ' "$@"')
        classifier = self.path/"audio.py"
        classifier.write_text("import sys\nprint('class-marker',file=sys.stderr,flush=True)\n"
                              "while sys.stdin.buffer.read(32000):\n"
                              " sys.stdout.buffer.write(bytes(480)); sys.stdout.buffer.flush()\n")
        del self.env["KILIX_LOOK_HOME"]
        self.env.update(KILIX_OBJECT_DETECTOR="object-model",
                        KILIX_SOUND_CLASSIFIER=f"python3 {classifier}",
                        XDG_DATA_HOME=str(self.path/"data"), TEST_BUSY_MARKER=str(clip))
        r = subprocess.run([ROOT/"build/watch-slot","watch",clip,"--listen","--whole-frame",
                            "--decode","64x64","--seconds","5"],env=self.env,input=b"q",
                           capture_output=True,timeout=10)
        self.assertEqual(r.returncode,0,r.stderr)
        logs = self.path/"data/gpu_terminal/kilix-object-detect"
        for name, marker in (("detect.log","object-marker"),("classify.log","class-marker"),
                             ("ffmpeg-audio.log","audio-marker")):
            content = (logs/name).read_text()
            self.assertIn(marker,content)
            self.assertEqual(content.count("-marker"),1)

    def test_concurrent_selftests_use_private_directories(self):
        self.env.update(TMPDIR=str(self.path),TEST_PPM_PATH="1")
        children = [subprocess.Popen([ROOT/"build/watch-slot","--selftest"],
                    env=self.env,stdout=subprocess.PIPE,text=True) for _ in range(2)]
        paths = []
        for child in children:
            output, _ = child.communicate(timeout=6)
            self.assertEqual(child.returncode,0)
            paths.append(Path(next(s.removeprefix("ppm-path ") for s in output.splitlines()
                                   if s.startswith("ppm-path "))))
        self.assertNotEqual(paths[0].parent,paths[1].parent)
        self.assertTrue(all(p.parent.parent == self.path for p in paths))
        self.assertEqual(list(self.path.iterdir()),[])

    def test_image_display_redacts_both_outcomes(self):
        source = "rtsp://fixture:synthetic-marker@example.invalid/input"
        for ok in (False, True):
            with self.subTest(ok=ok):
                if not ok:
                    self.tool("ffmpeg", "exit 1")
                else:
                    self.tool("ffmpeg", "printf 'P6\\n64 64\\n255\\n'; head -c 12288 /dev/zero")
                r = self.run_look("image", source)
                self.assertEqual(r.returncode, 0 if ok else 1)
                self.assertNotIn("synthetic-marker", r.stdout + r.stderr)
                self.assertIn("example.invalid/input", r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
