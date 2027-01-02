"""vka_spv_fair (vka_spvpatch.c; Asterwake 3f8f8024): only a compute shader that waits for another workgroup asks for fair scheduling"""
import pathlib, shutil, subprocess, tempfile, unittest
VK = pathlib.Path(__file__).resolve().parents[2] / 'gfx' / 'vk_android'
HEAD = '#version 450\nlayout(local_size_x=%d) in; layout(binding=0) buffer B { uint a[]; } b; shared uint s;\nvoid main(){ %s }\n'
CASES = {
    'poll': (1, 64, 'while (atomicAdd(b.a[0],0u)==0u) {} b.a[1]=1u;'),
    'lock': (1, 64, 'while (atomicCompSwap(b.a[0],0u,1u)!=0u) {} b.a[1]=1u;'),
    'count': (0, 64, 'for(int i=0;i<9;i++) atomicAdd(b.a[i],1u);'),
    'lockfree': (0, 64, 'uint o=b.a[0],p; do { p=o; o=atomicCompSwap(b.a[0],p,p+1u); } while (o!=p);'),
    'no_loop': (0, 64, 'b.a[1]=atomicAdd(b.a[0],0u);'),
    'wide_barrier': (0, 1024, 'barrier(); while (atomicAdd(b.a[0],0u)==0u) {} b.a[1]=1u;'),
}
MAIN = r'''#include <stdio.h>
#include <stdlib.h>
#include "vka_spvpatch.h"
int main(int c, char **v) { static uint32_t w[1 << 16]; size_t o = 0; FILE *f = fopen(v[1], "rb"); size_t n = fread(w, 4, 1 << 16, f); fclose(f);
  uint32_t *r = vka_spv_fair(w, n, &o); if (r) { f = fopen(v[2], "wb"); fwrite(r, 4, o, f); fclose(f); free(r); } printf("%d", r != NULL); return 0; }
'''


@unittest.skipUnless(shutil.which('glslangValidator') and shutil.which('spirv-val'), 'needs glslang and SPIRV-Tools')
class Fair(unittest.TestCase):
    def test_cases(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = pathlib.Path(tmp); (p / 'm.c').write_text(MAIN)
            subprocess.run(['clang', '-g', '-fsanitize=address,undefined', '-I', str(VK), '-o', str(p / 'm'), str(p / 'm.c'), str(VK / 'vka_spvpatch.c'), '-lm'], check=True)
            for name, (want, size, body) in CASES.items():
                with self.subTest(name):
                    (p / f'{name}.comp').write_text(HEAD % (size, body))
                    subprocess.run(['glslangValidator', '-V', '-o', str(p / 'i.spv'), str(p / f'{name}.comp')], check=True, capture_output=True)
                    got = subprocess.run([str(p / 'm'), str(p / 'i.spv'), str(p / 'o.spv')], check=True, capture_output=True, text=True).stdout
                    self.assertEqual(got, str(want))
                    if want: subprocess.run(['spirv-val', str(p / 'o.spv')], check=True)


if __name__ == '__main__':
    unittest.main()
