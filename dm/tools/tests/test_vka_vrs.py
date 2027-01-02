#!/usr/bin/env python3
"""DM_VK_VRS (vka_spvpatch.c, both engines): which pixel shaders coarse shading may take (vka_spv_pixel_cuts) and the sample number read as 0 (vka_spv_sample_zero), on shaders compiled here.
Needs cc, glslangValidator and spirv-val."""
import shutil, subprocess, tempfile, unittest
from pathlib import Path
ROOT = Path(__file__).resolve().parents[3]
MAIN = r"""
#include "vka_spvpatch.h"
#include <stdio.h>
#include <stdlib.h>
int main(int c, char **v) { static uint32_t w[65536]; FILE *f = fopen(v[1], "rb"); size_t n = fread(w, 4, 65536, f), o = 0; fclose(f); int a = vka_spv_pixel_cuts(w, n), b = a;
    uint32_t *r = vka_spv_sample_zero(w, n, &o); if (r) { b = vka_spv_pixel_cuts(r, o); f = fopen(v[2], "wb"); fwrite(r, 4, o, f); fclose(f); } printf("%d %d %d\n", a, !!r, b); free(r); return 0; }"""
HEAD = '#version 450\nlayout(location=0) in vec4 x; layout(location=0) out vec4 c; layout(set=0,binding=0) buffer B { uint w[]; } b;\n'
CASES = {   # source: cuts as built, whether it reads the sample number, cuts after
    'plain': ('void main() { c = x; }', (0, 0, 0)),
    'discard': ('void main() { if (x.x < 0.5) discard; c = x; }', (1, 0, 1)),
    'own variable': ('void f(out int a) { a = int(x.x); } void main() { int k; f(k); c = vec4(k); }', (0, 0, 0)),
    'store': ('void main() { b.w[3] = 1u; c = x; }', (254, 0, 254)),
    'sum': ('void main() { atomicAdd(b.w[3], 1u); c = x; }', (254, 0, 254)),
    'maximum': ('void main() { atomicMax(b.w[3], 1u); c = x; }', (0, 0, 0)),
    'depth': ('void main() { gl_FragDepth = x.z; c = x; }', (255, 0, 255)),
    'sample': ('void main() { c = x * float(b.w[gl_SampleID + 2]); }', (255, 1, 0)),
    'sample mask': ('void main() { c = x * float(gl_SampleMaskIn[0] + gl_SampleID); }', (255, 1, 255)),
}


@unittest.skipUnless(all(map(shutil.which, ('cc', 'glslangValidator', 'spirv-val'))), 'needs cc, glslang and SPIRV-Tools')
class Vrs(unittest.TestCase):
    def engine(self, src):
        with tempfile.TemporaryDirectory() as t:
            d = Path(t); (d / 'm.c').write_text(MAIN)
            units = [str(src / 'vka_spvpatch.c')]
            r = subprocess.run(['cc', '-O1', '-g', '-w', '-fsanitize=address,undefined', f'-I{src}', f'-I{src.parent}', f'-I{src.parent}/nvn', str(d / 'm.c'), *units, '-lm', '-o', str(d / 'm')], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            for name, (body, want) in CASES.items():
                with self.subTest(name):
                    (d / 's.frag').write_text(HEAD + body); subprocess.run(['glslangValidator', '-V', str(d / 's.frag'), '-o', str(d / 's.spv')], capture_output=True, check=True)
                    r = subprocess.run([str(d / 'm'), str(d / 's.spv'), str(d / 'o.spv')], capture_output=True, text=True); self.assertEqual(r.returncode, 0, r.stderr)
                    self.assertEqual(tuple(map(int, r.stdout.split())), want)
                    if want[1]: v = subprocess.run(['spirv-val', str(d / 'o.spv')], capture_output=True, text=True); self.assertEqual(v.returncode, 0, v.stdout + v.stderr)

    def test_switch2(self): self.engine(ROOT / 'dm/gfx/vk_android')

    @unittest.skipUnless((ROOT / 's1/dm/gfx/vk_android').is_dir(), 'no Switch 1 engine here')
    def test_switch1(self): self.engine(ROOT / 's1/dm/gfx/vk_android')


if __name__ == '__main__': unittest.main()
