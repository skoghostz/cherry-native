#!/usr/bin/env python3
"""The frame limit a Switch 1 game starts with (FrameRateCaps.startLimit; jvmtest FrameRateStartJvmTest), and that GameActivity passes it to the host"""
import pathlib
import shutil
import subprocess
import tempfile
import unittest

REPO = pathlib.Path(__file__).resolve().parents[3]
SRC = REPO / 'android/app/src'
STUBS = {'BuildConfig.java': 'package dev.nxnative.android;\npublic final class BuildConfig { public static final String NX_PROFILES = ""; }\n',
         's1/S1Config.java': 'package dev.nxnative.android.s1;\npublic final class S1Config { public static final String NX_PROFILES = ""; }\n'}


class FpsStart(unittest.TestCase):
    def test_passed_at_the_start(self):
        act = (SRC / 'main/java/dev/nxnative/android/GameActivity.java').read_text(encoding='utf-8')
        self.assertIn('FrameRateCaps.startLimit(prof, Prefs.paceMenuValue(this, id), Prefs.paceCap(this, id)); env.add("DM_FPS_LIMIT=" + limitRate(pace));', act)

    @unittest.skipUnless(shutil.which('javac') and shutil.which('java'), 'no JDK')
    def test_rule(self):
        with tempfile.TemporaryDirectory() as d:
            d = pathlib.Path(d); stubs = d / 'stubs/dev/nxnative/android'; out = d / 'out'
            for name, text in STUBS.items():
                (stubs / name).parent.mkdir(parents=True, exist_ok=True); (stubs / name).write_text(text, encoding='utf-8')
            path = ':'.join(map(str, (d / 'stubs', SRC / 'main/java', SRC / 'jvmtest/java')))
            subprocess.run(['javac', '-encoding', 'UTF-8', '-nowarn', '-proc:none', '-d', str(out), '-sourcepath', path,
                            str(SRC / 'jvmtest/java/dev/nxnative/android/FrameRateStartJvmTest.java')], check=True)
            r = subprocess.run(['java', '-cp', str(out), 'dev.nxnative.android.FrameRateStartJvmTest'], capture_output=True, text=True)
            self.assertEqual((r.returncode, r.stdout.strip()[:2]), (0, 'ok'), r.stdout + r.stderr)


if __name__ == '__main__':
    unittest.main()
