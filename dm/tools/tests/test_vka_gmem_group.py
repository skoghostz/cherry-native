#!/usr/bin/env python3
"""vka_spv_gmem_group (vka_spvpatch.c): raw global memory reads at one pointer share one pool table lookup. The shaders have the form Resident Evil 4's materials have,
P + ((B + c) & ~3), with the library's own raw load helper (vk_android_spv.py cache_raw_loads). A SPIR-V interpreter runs each before and after over a table of 300
pools: every word must be the same, and a group inside one pool must read the table for one lookup only. Needs cc, glslangValidator and spirv-val."""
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
int main(int c, char **v) {
    FILE *f = fopen(v[1], "rb"); static uint32_t w[262144]; size_t n = fread(w, 4, 262144, f), o = 0; fclose(f); int a = 0, b = 0; char e[256] = "";
    uint32_t *r = vka_spv_gmem_group(w, n, &o, &a, &b, e, 256);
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

    def same(self, src, grouped):
        before, after, reads, groups = self.patch(src); self.assertEqual((reads, groups), grouped)
        if not after: return
        self.assertIsNone(self.run_c('b', 'c')[0], 'not idempotent')
        cs = self.cases()
        for i, (a, b) in enumerate(cs):
            a2 = cs[(5 * i + 3) % len(cs)][0]; io = {0: a & M, 1: a >> 32 & M, 2: b, 3: a2 & M, 4: a2 >> 32 & M, 5: 9}
            self.assertEqual(base.run(before, self.table, io), base.run(after, self.table, io), f'{a:#x} {b:#x}')

    def test_same_words(self): self.same(shader(CONSTS), (30, 3))
    def test_small(self): self.same(shader(CONSTS[:4]), (4, 1)); self.same(shader(CONSTS[:3]), (0, 0))   # (under four the library keeps its own helper, without the kept entry)
    def test_plain_offsets(self): self.same(shader(CONSTS[:9], off='(b + {c}u)'), (9, 1))
    def test_two_pointers(self): self.same(shader(CONSTS[:20], second=2), (20, 2))
    def test_unaligned_base(self): self.same(shader(CONSTS[:9]).replace('io.w[2] << 4u', 'io.w[2]'), (0, 0))   # (B + c) & ~3 is not B + (c & ~3) then
    def test_store_between(self): self.same(shader(CONSTS[:8], between={3: 'io.w[90] = r[3];'}), (8, 2))
    def test_memory_store_between(self): self.same(shader(CONSTS[:4], between={1: 'gstore(io.w[0], io.w[1], 7u);'}), (0, 0))
    def test_barrier_between(self): self.same(shader(CONSTS[:4], between={1: 'memoryBarrier();'}), (0, 0))

    def test_block_with_successors(self):   # the cut block is a phi's parent
        self.same(shader(CONSTS[:6], after='    uint q = 5u; if (r[0] > r[1]) q = r[2]; for (uint k = 0u; k < 3u; k++) q += k ^ r[3];\n    io.w[95] = q;\n'), (6, 1))

    def test_one_lookup(self):
        _, after, _, _ = self.patch(shader(CONSTS[:12])); s = self.pools[63][0]; reads = []
        class T(list):
            n = 0
            def __getitem__(self, k): T.n += 1; return list.__getitem__(self, k)
        base.run(after, T(self.table), {0: s & M, 1: s >> 32, 2: 0x100, 5: 9}, reads=reads)
        self.assertLess(T.n, 60, 'one lookup for the group'); self.assertLessEqual(len(reads), 12)


if __name__ == '__main__': unittest.main()
