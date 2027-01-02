#!/usr/bin/env python3
"""vka_spv_gmem_short (vka_spvpatch.c): the pool table's search starts at the bounds of the pointer's 2 MiB chunk. The raw load helper the libraries have, alone and after
vka_spv_gmem_group, runs before and after in a SPIR-V interpreter over the table vka_gmem.h makes of fragmented pools: the same words, far fewer table reads."""
import re, shutil, subprocess, sys, tempfile, unittest
from pathlib import Path
DM = Path(__file__).resolve().parents[2]
SRC = DM / 'gfx/vk_android'
sys.path[:0] = [str(DM / 'gfx/tests'), str(DM / 'gfx/tools')]
import vk_android_spv as spv  # noqa: E402
import test_vk_gmem_cache as base  # noqa: E402
from test_vk_gmem_helpers import pool_table  # noqa: E402
M, M64 = 0xffffffff, (1 << 64) - 1


def add(a, b):   # also the 64-bit sum of a device address and an offset (a 64-bit constant is two words)
    a, b = (v if isinstance(v, int) else v[0] | v[1] << 32 for v in (a, b))
    return (a + b) & (M64 if a > M or b > M else M)


base.BIN[128] = add
MAIN = r'''
#include "vka_spvpatch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int c, char **v) {
    FILE *f = fopen(v[1], "rb"); static uint32_t w[262144]; size_t n = fread(w, 4, 262144, f), o = 0; fclose(f); int a = 0, b = 0; char e[256] = "";
    uint32_t *g = c > 3 ? vka_spv_gmem_group(w, n, &o, &a, &b, e, 256) : NULL; if (g) { memcpy(w, g, o * 4); n = o; free(g); } b = 0;
    uint32_t *r = vka_spv_gmem_short(w, n, &o, &a);
    printf("%d %d %d %s\n", !!r, a, b, e); if (r) { f = fopen(v[2], "wb"); fwrite(r, 4, o, f); fclose(f); free(r); } return 0;
}'''
TOP = base.SHADER[:base.SHADER.index('uint plus1(')]
CONSTS = [72, 76, 8, 56, 68, 104, 0, 4, 200, 1024, 72, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 60, 64, 80, 84, 88, 92, 96, 100]


def shader(consts, off='((b + {c}u) & 0xfffffffcu)', between=None, second=None, after=''):
    s = 'void main()\n{\n    uint p = io.w[0], h = io.w[1], b = io.w[2] << 4u, p2 = io.w[3], h2 = io.w[4];\n    uint r[64];\n'
    for i, c in enumerate(consts):
        q = '2' if second and i % second == 1 else ''
        s += f'    uint l{i} = p{q} + {off.format(c=c)}; r[{i}] = gload(l{i}, h{q} + (l{i} < p{q} ? 1u : 0u));\n'
        if between and i in between: s += f'    {between[i]}\n'
    s += ''.join(f'    io.w[{100 + i}] = r[{i}];\n' for i in range(len(consts)))
    return TOP + s + after + '}\n'


@unittest.skipUnless(all(map(shutil.which, ('cc', 'glslangValidator', 'spirv-val'))), 'needs cc, glslang and SPIRV-Tools')
class GmemGroup(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(); d = cls.d = Path(cls.tmp.name); (d / 'm.c').write_text(MAIN)
        r = subprocess.run(['cc', '-O1', '-g', '-w', '-fsanitize=address,undefined', f'-I{SRC}', f'-I{DM}/gfx/nvn', str(d / 'm.c'), str(SRC / 'vka_spvpatch.c'), '-o', str(d / 'm')], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        cls.table, cls.pools, cls.sink = pool_table(300)
        s, e, x = cls.pools[150]; e = cls.pools[151][0]; cls.table[151 * 8 + 2:151 * 8 + 4] = [e & M, e >> 32]; cls.pools[150] = (s, e, x)   # pool 151 touches pool 152

    @classmethod
    def tearDownClass(cls): cls.tmp.cleanup()

    def patch(self, src):
        d = self.d; (d / 's.comp').write_text(src)
        r = subprocess.run(['glslangValidator', '-V', '--target-env', 'vulkan1.1', str(d / 's.comp'), '-o', str(d / 's.spv')], capture_output=True, text=True); self.assertEqual(r.returncode, 0, r.stdout)
        m = spv.Module((d / 's.spv').read_bytes()); spv.promote_locals(m); spv.loop_pool_search(m)
        spv.cache_raw_loads(m, {next(v['id'] for v in m.resources() if v['binding'] == 0)}); (d / 'a.spv').write_bytes(m.data())
        return spv.Module(m.data()), *self.run_c('a', 'b')

    def run_c(self, a, b):
        d = self.d; r = subprocess.run([str(d / 'm'), str(d / f'{a}.spv'), str(d / f'{b}.spv')], capture_output=True, text=True); self.assertEqual(r.returncode, 0, r.stderr)
        x = r.stdout.split(None, 3); self.assertEqual(len(x), 3, r.stdout)
        if x[0] == '0': return None, 0, 0
        v = subprocess.run(['spirv-val', '--target-env', 'vulkan1.1', str(d / f'{b}.spv')], capture_output=True, text=True); self.assertEqual(v.returncode, 0, v.stdout + v.stderr)
        return spv.Module((d / f'{b}.spv').read_bytes()), int(x[1]), int(x[2])

    def cases(self):
        out = [(0, 0), (self.sink, 0), (0x0f_ffff_fff0, 0), (0x10_0000_8000 - 0x10000, 0x1000)]
        for p in (1, 64, 65, 151, 152, 300):
            s, e, _ = self.pools[p - 1]
            for a in (s, s - 4, s - 72, s + 0x1000, (s + e) // 2 & ~15, e - 1028, e - 1024, e - 104, e - 72, e - 4, e): out += [(a, 0), (a - 0x4000, 0x400)]
        s = self.pools[9][0]
        return out + [(s + 0x2000 - 0xfffffff0, 0x0fffffff), (s + 0x2000 - 0xffffff00, 0x0ffffff0), (s, 0x0fffffff)]   # B + c wraps at 32 bits for some of the constants

    def test_same_words_fewer_reads(self):
        import random; rnd = random.Random(3); at, pools = 0x6f_1000_0000, []
        for i in range(170): at += rnd.choice((0, 0, 0x1000, 0x40000)); n = rnd.randrange(1, 900) * 4096; pools.append((at, at + n)); at += n
        d = self.d; (d / 't.c').write_text('#include "vka_gmem.h"\n#include <stdio.h>\nstatic uint8_t t[8192 * 32]; int main(void) { static uint64_t lo[999], hi[999], s = 0x7f3a12346000ull; int k = 0; memset(t + 32, 255, sizeof t - 32);'
            ' memcpy(t + 24, &s, 8); while (scanf("%ld %ld", &lo[k], &hi[k]) == 2) { uint64_t e[4] = {lo[k], hi[k], 0x1000, 0}; memcpy(t + 32 * ++k, e, 32); } vka_gmem_hints(t, lo, hi, k); fwrite(t, 1, sizeof t, stdout); return 0; }')
        r = subprocess.run(['cc', '-w', f'-I{SRC}', str(d / 't.c'), '-o', str(d / 't')], capture_output=True, text=True); self.assertEqual(r.returncode, 0, r.stderr)
        raw = subprocess.run([str(d / 't')], input='\n'.join(f'{a} {b}' for a, b in pools).encode(), capture_output=True).stdout
        table = [int.from_bytes(raw[i:i + 4], 'little') for i in range(0, len(raw), 4)]; self.assertEqual(len(table), 65536)
        class T(list):
            n = 0
            def __getitem__(self, k): T.n += 1; return list.__getitem__(self, k)
        for consts, group in ((CONSTS[:6], 0), (CONSTS[:12], 1)):
            before, *_ = self.patch(shader(consts)); d = self.d
            r = subprocess.run([str(d / 'm'), str(d / 'a.spv'), str(d / 'c.spv')] + ['g'] * group, capture_output=True, text=True); self.assertEqual(r.stdout.split()[:2], ['1', '1'], r.stdout + r.stderr)
            v = subprocess.run(['spirv-val', '--target-env', 'vulkan1.1', str(d / 'c.spv')], capture_output=True, text=True); self.assertEqual(v.returncode, 0, v.stdout + v.stderr)
            after = spv.Module((d / 'c.spv').read_bytes()); reads = [0, 0]
            for i, (s, e) in enumerate(pools):
                for a in (s - 0x100, s + (e - s) // 2, e - 0x140, e - 0x110):
                    io = {0: a & M, 1: a >> 32, 2: i & 15, 3: 0, 4: 0, 5: 9}; got = []
                    for j, m in enumerate((before, after)): T.n = 0; got.append(base.run(m, T(table), io)); reads[j] += T.n
                    self.assertEqual(got[0], got[1], f'{a:#x}')
            print('table reads', reads); self.assertLess(reads[1] * (1 if group else 2), reads[0])

    def test_left_alone(self):
        d = self.d; (d / 'x.comp').write_text('#version 450\nlayout(local_size_x=1) in; layout(set=0,binding=0) buffer B { uint w[]; } b; void main() { int s = 4096, i = 0; do { if (b.w[i + s] < 7u) i += s; s >>= 1; } while (s != 0); b.w[0] = uint(i); }')
        subprocess.run(['glslangValidator', '-V', str(d / 'x.comp'), '-o', str(d / 'x.spv')], capture_output=True, check=True); self.assertIsNone(self.run_c('x', 'y')[0])


if __name__ == '__main__': unittest.main()
