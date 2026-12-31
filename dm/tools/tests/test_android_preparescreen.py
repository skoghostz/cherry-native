"""The launcher's compiling-shaders screen (android/README.md, In-game notices; PrepareScreen.java with android/app/src/jvmtest's PrepareScreenJvmTest): the host's boot
hold status "<checked> <total> <seconds left or -1> <step> <builds being finished>" (vka_pso.c nxhost_pso_prepare_status), the words shown, and the wiring from the host to the launcher, including this
fork's choices: the hold waits at the first submission (mtl_prepare, outside the graphics gate) and has no time limit by default. The JVM part is skipped without a JDK."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
SRC = REPO / 'android/app/src/main/java/dev/nxnative/android/PrepareScreen.java'
TEST = REPO / 'android/app/src/jvmtest/java/dev/nxnative/android/PrepareScreenJvmTest.java'
WORDS = REPO / 'android/app/src/main/java/dev/nxnative/android/Words.java'   # the pure classes' text, compiled with them


class Wiring(unittest.TestCase):
    def test_switches_and_status_are_wired(self):
        tsv = (REPO / 'docs/env_switches.tsv').read_text(encoding='utf-8')
        for k in ('DM_VK_PREPARE', 'DM_VK_PREPARE_CLOCK', 'DM_VK_PREPARE_SLOTS', 'DM_VK_PREPARE_MAX_S', 'DM_VK_PREPARE_STALL_S', 'DM_VK_PREPARE_SHOW_MS'):
            self.assertIn(k + '\t', tsv)
        pso = (REPO / 'dm/gfx/vk_android/vka_pso.c').read_text(encoding='utf-8')
        self.assertIn('void nxhost_pso_prepare_status(char *buf, size_t n)', pso)
        self.assertIn('void nxhost_pso_prepare_skip(void)', pso)
        c = (REPO / 'android/app/src/main/cpp/nxlaunch.c').read_text(encoding='utf-8')
        self.assertIn('Native_prepareStatus', c); self.assertIn('Native_prepareSkip', c)
        j = (REPO / 'android/app/src/main/java/dev/nxnative/android/Native.java').read_text(encoding='utf-8')
        self.assertIn('native String prepareStatus', j); self.assertIn('native void prepareSkip', j)
        self.assertIn('prepareStart();', (REPO / 'android/app/src/main/java/dev/nxnative/android/GameActivity.java').read_text(encoding='utf-8'))
        # the hold waits before the submission enters the graphics gate, so going to the background (dm_gfx_suspend) does not wait for it
        self.assertIn('vka_pso_prepare_hold();', (REPO / 'dm/gfx/vk_android/vka_exec.c').read_text(encoding='utf-8'))

    def test_no_time_limit_by_default(self):
        # the owner's decision (upstream's default is 90 s): play never starts with the prewarm list unfinished unless a limit is set
        pso = (REPO / 'dm/gfx/vk_android/vka_pso.c').read_text(encoding='utf-8')
        self.assertIn('VKA_ENV("DM_VK_PREPARE_MAX_S", 0)', pso)
        self.assertNotIn('VKA_ENV("DM_VK_PREPARE_MAX_S", 9', pso)
        row = [l for l in (REPO / 'docs/env_switches.tsv').read_text(encoding='utf-8').split('\n') if l.startswith('DM_VK_PREPARE_MAX_S\t')][0]
        self.assertIn('0 = no limit', row); self.assertIn('upstream', row.lower())

    def test_the_status_format_matches(self):
        # the host writes five numbers; PrepareScreen.parse takes three (an older host) or five
        self.assertIn('"%u %u %d %d %d"', (REPO / 'dm/gfx/vk_android/vka_pso.c').read_text(encoding='utf-8'))

    def test_every_title_language_has_the_new_words(self):
        res = REPO / 'android/app/src/main/res'
        for f in sorted(res.glob('values*/strings.xml')):
            t = f.read_text(encoding='utf-8')
            if 'name="boot_hold_title"' not in t: continue
            for k in ('boot_hold_step_recorded', 'boot_hold_step_compute', 'boot_hold_step_predicted', 'boot_hold_step_heavy', 'boot_hold_finishing', 'boot_hold_start_now'):
                self.assertIn('name="%s"' % k, t, f)

    def test_shader_libraries_line_is_wired(self):
        # the libraries made ahead (DM_VK_PSO_LIBS_AHEAD) show while they build, as the pipelines do
        self.assertIn('int nxhost_pso_libs_progress(void)', (REPO / 'dm/gfx/vk_android/vka_pso.c').read_text(encoding='utf-8'))
        self.assertIn('Native_psoLibsProgress', (REPO / 'android/app/src/main/cpp/nxlaunch.c').read_text(encoding='utf-8'))
        self.assertIn('native int psoLibsProgress()', (REPO / 'android/app/src/main/java/dev/nxnative/android/Native.java').read_text(encoding='utf-8'))
        overlay = (REPO / 'android/app/src/main/java/dev/nxnative/android/Overlay.java').read_text(encoding='utf-8')
        self.assertIn('Native.psoLibsProgress()', overlay); self.assertIn('R.string.building_libraries', overlay)


@unittest.skipUnless(shutil.which('javac') and shutil.which('java'), 'no JDK')
class Screen(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix='preparescreen_'))
        subprocess.run(['javac', '-Xlint:all', '-Werror', '-encoding', 'UTF-8', '-d', str(cls.tmp / 'classes'), str(WORDS), str(SRC), str(TEST)], check=True, capture_output=True, text=True)

    @classmethod
    def tearDownClass(cls): shutil.rmtree(cls.tmp, ignore_errors=True)

    def java(self, *a):
        r = subprocess.run(['java', '-Dstdout.encoding=UTF-8', '-cp', str(self.tmp / 'classes'), 'dev.nxnative.android.PrepareScreenJvmTest', *map(str, a)],
                           capture_output=True, text=True, encoding='utf-8')
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout.rstrip('\n').split(' ', 1)[1]

    def test_parse(self):
        self.assertEqual(self.java('parse', '812 1875 41'), '812 1875 41 0 0')
        self.assertEqual(self.java('parse', '3 1875 -1'), '3 1875 -1 0 0')
        self.assertEqual(self.java('parse', '1900 1875 0'), '1875 1875 0 0 0')   # more taken than listed (the threads count as they take): capped
        self.assertEqual(self.java('parse', '900 1875 30 1 4'), '900 1875 30 1 4')
        self.assertEqual(self.java('parse', '900 1875 30 3 0'), '900 1875 30 3 0')
        self.assertEqual(self.java('parse', '900 1875 30 7 0'), '900 1875 30 3 0')   # an unknown step: the last one
        for s in ('-', '', '812 1875', 'a b c', '5 0 3', '1 2 3 4', '1 2 3 4 5 6'):
            self.assertEqual(self.java('parse', s if s else '-'), 'null', s)

    def test_words(self):
        self.assertEqual(self.java('show', '812 1875 41'), '812 of 1,875|About 45 s left|0.433')
        self.assertEqual(self.java('show', '12 1875 -1'), '12 of 1,875|Working out the time left|0.006')
        self.assertEqual(self.java('show', '1800 1875 4'), '1,800 of 1,875|Almost done|0.960')
        self.assertEqual(self.java('show', '100 1875 150'), '100 of 1,875|About 3 min left|0.053')
        self.assertEqual(self.java('show', '100 1875 89'), '100 of 1,875|About 1 min left|0.053')
        self.assertEqual(self.java('show', '900 1875 30 1 4'), '900 of 1,875|Finishing the pipelines already compiling: 4|0.480')

    def test_one_title_a_step_line_and_two_step_skip(self):
        # one title throughout, the step as a line under the count; a first Skip while builds run turns the button into Start now (vka_pso.c nxhost_pso_prepare_skip)
        self.assertEqual(self.java('words', '812 1875 41'), 'Compiling pipelines|Recorded pipelines|Skip')
        self.assertEqual(self.java('words', '812 1875 41 0 0'), 'Compiling pipelines|Recorded pipelines|Skip')
        self.assertEqual(self.java('words', '900 1875 30 1 0'), 'Compiling pipelines|Compute pipelines|Skip')
        self.assertEqual(self.java('words', '900 1875 30 2 0'), 'Compiling pipelines|Predicted pipelines|Skip')
        self.assertEqual(self.java('words', '900 1875 30 2 4'), 'Compiling pipelines|Predicted pipelines|Start now')
        self.assertEqual(self.java('words', '1800 1875 600 3 0'), 'Compiling pipelines|Slowest predicted pipelines|Skip')


if __name__ == '__main__':
    unittest.main()
