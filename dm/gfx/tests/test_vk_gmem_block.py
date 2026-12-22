"""The Vulkan library's direct_raw_loads (vk_android_spv.py) on a bone palette: words at pointer + X + constants for one X, read one by one in column order (The
Witcher 3: 4 bones of 64 bytes a vertex, 60 to 124 single words). The copy checks each bone's block once and reads it in rows; the outputs are the original's for
blocks inside a pool, leaving one, running into the next one, in no pool, and for an X whose constants wrap.

The address is the translator's: the constant of a column is added to X in 32 bits, X to the pointer with the carry into the high word, then the row's 16, 32 or 48
with its own carry."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[0] / 'tools')); sys.path.insert(0, str(HERE))
import vk_android_spv as spv  # noqa: E402
from test_vk_gmem_cache import run  # noqa: E402
from test_vk_gmem_direct import SHADER as DIRECT, copy_only, outputs  # noqa: E402
from test_vk_gmem_helpers import pool_table  # noqa: E402

M = 0xffffffff
ROWS, COLS = 4, 4
HEAD = DIRECT[:DIRECT.index('uint gwide(')]


def body(bones, var=False):   # var: the index goes through a variable written once a bone; every value a name of its own: main must stay one block without variables, as the game's
    s, n = '    uint alo = io.w[0], ahi = io.w[1], g0 = 0u;\n', 0
    for b in range(bones):
        s += f'    uint x{b} = io.w[{4 + b}] ^ 0xffffffffu;\n' if not var else f'    y = io.w[{4 + b}] ^ 0xffffffffu;\n'
        for c in range(COLS):
            x = 'y' if var else f'x{b}'; v = f'({x} + {4 * c}u)' if c else x
            for r in range(ROWS):
                if (r, c) == (3, 3): continue   # (a word nobody reads)
                if r: s += f'    uint l{b}{c}{r} = l{b}{c}0 + {16 * r}u, h{b}{c}{r} = h{b}{c}0 + (l{b}{c}{r} < l{b}{c}0 ? 1u : 0u);\n'
                else: s += f'    uint l{b}{c}0 = alo + {v}, h{b}{c}0 = ahi + (l{b}{c}0 < alo ? 1u : 0u);\n'
                s += f'    uint g{n + 1} = (g{n} ^ gload(l{b}{c}{r}, h{b}{c}{r})) * 16777619u;\n'; n += 1
        s += f'    o{b} = g{n};\n'
    return s


# a main with a branch, a variable written on both sides and a buffer write after the loads: it must run once
TAIL = '''    uint q = o0; if ((g7 & 1u) != 0u) { q = g9 * 3u; o2 = q + 1u; } else { q ^= g4; o2 = q; }
    o3 = q + o1; io.w[9] = q;
'''


def build(d, bones=2, var=False, tail='    o2 = o0 + o1; o3 = o0;\n', io='readonly'):
    src = HEAD + 'void main()\n{\n' + ('    uint y;\n' if var else '') + body(bones, var) + tail + '}\n'
    (d / 's.vert').write_text(src.replace('@IO@', io))
    r = subprocess.run(['glslangValidator', '-V', '--target-env', 'vulkan1.2', str(d / 's.vert'), '-o', str(d / 's.spv')], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    m = spv.Module((d / 's.spv').read_bytes())
    spv.promote_locals(m); spv.loop_pool_search(m)
    tables, runs = {next(v['id'] for v in m.resources() if v['binding'] == 0)}, {}
    spv.cache_raw_loads(m, tables, runs)
    before = spv.Module(m.data()); n = spv.direct_raw_loads(m, tables, runs)
    (d / 'r.spv').write_bytes(m.data())
    return before, spv.Module(m.data()), n, subprocess.run(['spirv-val', '--target-env', 'vulkan1.3', str(d / 'r.spv')], capture_output=True, text=True)


@unittest.skipUnless(shutil.which('glslangValidator') and shutil.which('spirv-val'), 'needs glslang and SPIRV-Tools')
class GmemBlock(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with tempfile.TemporaryDirectory() as t:
            cls.before, cls.after, cls.n, cls.val = build(Path(t))
            cls.branchy = build(Path(t), var=True, tail=TAIL, io='')

    def test_shape(self):
        """valid; every word read directly; one check and four row reads a bone, not fifteen of each"""
        self.assertEqual(self.val.returncode, 0, self.val.stdout + self.val.stderr)
        self.assertEqual(self.n, 30)
        x = copy_only(self.after); a, e = x.function_range(x.entry_function())
        reads = [i for i in x.ins[a:e] if i[0] & 0xffff == spv.OP_CONVERT_U_TO_PTR]
        self.assertEqual(len(reads), 8)
        self.assertEqual(sorted(x.types[x.pointee(i[1])[1]][3] for i in reads), [3, 3, 4, 4, 4, 4, 4, 4])

    def cases(self):
        table, pools, sink = pool_table(300)
        s151, _, d151 = pools[150]; e2 = pools[151][0]   # two pools that touch
        table[151 * 8 + 2:151 * 8 + 4] = [e2 & M, e2 >> 32]; pools[150] = (s151, e2, d151)
        cases = []
        for p in (1, 64, 65, 151, 152, 200, 300):
            s_, e_, _ = pools[p - 1]; mid = (s_ + e_) // 2 & ~3; far = min(e_ - s_, M) & ~63
            cases += [(s_, 0, 64), (mid, 0, 640), (mid, 64, 0), (s_, far - 64, 0), (s_, far - 60, 0), (s_, far - 56, 0), (s_, far - 4, 0), (s_, far, 0), (s_, 0, far + 64)]
            cases += [(e_ - 64, 0, 0), (e_ - 60, 0, 0), (e_ - 48, 0, 0), (e_ - 16, 0, 0), (e_ - 4, 0, 0), (e_, 0, 0), (s_ - 4, 0, 64), (s_ - 64, 64, 0), (mid, 0, e_ - mid - 32)]
        s_, e_, _ = pools[99]; mid = (s_ + e_) // 2 & ~3
        cases += [(mid, M, 0), (mid, M - 3, 0), (mid, M - 11, 64), (mid, M - 15, 64), (mid, 0x80000000, 0), (0, 0, 0), (0, mid & M, 0), (sink, 0, 64), (M << 32 | 0xfffffff0, 0, 32),
                  (M << 32 | 0xffffffc0, 64, 0), ((mid >> 32 << 32) + 0xfffffff8, 0, 4), (0xf_ffff_fff0, 0, 64)]
        return table, pools, sink, cases

    def test_same_outputs(self):
        table, pools, sink, cases = self.cases()
        alone = copy_only(self.after); direct = slow = 0
        held = lambda a, x: x <= M - 12 and any(s_ <= a < e_ and s_ <= a + x and a + x + 60 <= e_ for s_, e_, _ in pools)
        for a, x, y in cases:
            io = {0: a & M, 1: a >> 32, 2: 0, 3: 0, 4: ~x & M, 5: ~y & M}; what = f'A {a:#x}, x {x:#x}, y {y:#x}'; r0, r1 = [], []
            want = outputs(self.before, table, io, r0)
            self.assertEqual(outputs(self.after, table, io, r1), want, what)
            seen = set(r0)
            for addr, n in r1:
                self.assertTrue((addr, n) in seen or sink <= addr and addr + n <= sink + 8192 or any(q + dl <= addr and addr + n <= e + dl for q, e, dl in pools), f'{what}: {n} bytes read at {addr:#x}')
            if held(a, x & M) and held(a, y & M): direct += 1; self.assertEqual(outputs(alone, table, io), want, f'{what}: the copy alone')
            elif outputs(alone, table, io) != want: slow += 1
        self.assertGreater(direct, 20); self.assertGreater(slow, 20)

    def test_branches(self):
        """a main with branches, variables and a buffer write: its loads are read in rows in the first block, the helper's calls stay behind the failed check, everything
        else is there once; the outputs and the word written are the original's"""
        before, after, n, val = self.branchy
        self.assertEqual(val.returncode, 0, val.stdout + val.stderr); self.assertEqual(n, 30)
        count = lambda m, op: sum(1 for x in m.ins[slice(*m.function_range(m.entry_function()))] if x[0] & 0xffff == op)
        self.assertEqual(count(after, spv.OP_FUNCTION_CALL), 30); self.assertEqual(count(after, spv.OP_STORE), count(before, spv.OP_STORE))
        self.assertEqual(count(after, spv.OP_CONVERT_U_TO_PTR), 8)
        table, pools, sink, cases = self.cases(); taken = set()
        for a, x, y in cases:
            io = {0: a & M, 1: a >> 32, 2: 0, 3: 0, 4: ~x & M, 5: ~y & M}; got = []
            for m in (before, after):
                mem, reads = {}, []; io2, stores = run(m, table, io, mem, reads)
                got.append(({loc: mem[('v', v)] for loc, (v, _) in m.io(spv.SC_OUTPUT).items()}, io2, stores))
            self.assertEqual(got[1], got[0], f'A {a:#x}, x {x:#x}, y {y:#x}'); taken.add(got[0][0][2] == got[0][1][9])
            for addr, k in reads: self.assertTrue(sink <= addr < sink + 8192 or any(q + dl <= addr and addr + k <= e + dl for q, e, dl in pools), f'{k} bytes read at {addr:#x}')
        self.assertEqual(taken, {True, False}, 'both sides of the branch')


if __name__ == '__main__':
    unittest.main()
