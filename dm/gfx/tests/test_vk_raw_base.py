#!/usr/bin/env python3
"""vk_android_spv.py uniform_base_loads and group_raw_loads: the shader is run here against random pool tables whose pages begin and end near the addresses read, and
every word must be what the raw helper answers; nothing outside those words may be read. The module is a small compute shader with the translator's helper and Ampere's bindless form."""
import bisect, random, shutil, subprocess, sys, tempfile, unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import vk_android_spv as spv

M32, M64 = 0xffffffff, (1 << 64) - 1
OFFSETS = [0, 4, 8, 12, 20, 40, 44, 48, 96, 100, 104, 108, 112, 1000, 1004, 4080, 4084, 4088, 4092, 4096, 4100, 8000, 8004, 9000]


def source(offsets, store=False, guard=False):
    """store: the helper is joined by one that writes memory, and the shader calls it. guard: each third run of reads lies under a branch of its own, and every other
    read's carry is compared with the offset instead of the base"""
    n = [0]; consts = {}
    def new(): n[0] += 1; return f'%n{n[0]}'
    def C(v): return consts.setdefault(v, f'%c{v}')
    f = []
    def op(line): r = new(); f.append(f'{r} = {line}'); return r
    def lt(ah, al, bh, bl, o='OpULessThan'):
        return op(f"OpLogicalOr %bool {op(f'OpULessThan %bool {ah} {bh}')} {op(f'''OpLogicalAnd %bool {op(f'OpIEqual %bool {ah} {bh}')} {op(f'{o} %bool {al} {bl}')}''')}")
    def word(entry, w): return op(f"OpLoad %uint {op(f'''OpAccessChain %pt %table {C(0)} {op(f'OpIAdd %uint {entry} {C(w)}')}''')}")
    def helper(name, write):
        f.append(f"{name} = OpFunction {'%void' if write else '%uint'} None {'%fw' if write else '%fr'}")
        lo, hi = op('OpFunctionParameter %uint'), op('OpFunctionParameter %uint'); f.append(f'{new()} = OpLabel')
        idx = C(0)
        for s in range(spv.GMEM_MAP_LOG2 - 1, -1, -1):
            c = op(f'OpIAdd %uint {idx} {C(1 << s)}'); e = op(f'OpIMul %uint {c} {C(8)}')
            idx = op(f"OpSelect %uint {lt(word(e, 1), word(e, 0), hi, lo, 'OpULessThanEqual')} {c} {idx}")
        e = op(f'OpIMul %uint {idx} {C(8)}'); ok = lt(hi, lo, word(e, 3), word(e, 2)); inside, out = new(), new()
        f.extend([f'OpSelectionMerge {out} None', f'OpBranchConditional {ok} {inside} {out}', f'{inside} = OpLabel'])
        hl = op(f'OpIAdd %uint {lo} {word(e, 4)}')
        hh = op(f"OpIAdd %uint {op(f'OpIAdd %uint {hi} {word(e, 5)}')} {op(f'''OpSelect %uint {op(f'OpULessThan %bool {hl} {lo}')} {C(1)} {C(0)}''')}")
        p = op(f"OpConvertUToPtr %pp {op(f'''OpBitcast %ulong {op(f'OpCompositeConstruct %v2 {hl} {hh}')}''')}")
        if write: f.extend([f'OpStore {p} {C(1)} Aligned 4', f'OpBranch {out}', f'{out} = OpLabel', 'OpReturn', 'OpFunctionEnd'])
        else: f.extend([f"OpReturnValue {op(f'OpLoad %uint {p} Aligned 4')}", f'{out} = OpLabel', f'OpReturnValue {C(0)}', 'OpFunctionEnd'])
    f.append('%main = OpFunction %void None %fv'); f.append(f'{new()} = OpLabel')
    def cb(w): return op(f"OpLoad %uint {op(f'OpAccessChain %pu %cbuf {C(0)} {C(w)}')}")
    merge = None
    for i, o in enumerate(offsets):   # the descriptor decoded again at every read, as the translator does
        if guard and i % 5 == 0:
            if merge: f.extend([f'OpBranch {merge}', f'{merge} = OpLabel']); merge = None
            if i % 3 == 0:
                inside, merge = new(), new(); on = op(f"OpINotEqual %bool {cb(2 + i % 6)} {C(0)}")
                f.extend([f'OpSelectionMerge {merge} None', f'OpBranchConditional {on} {inside} {merge}', f'{inside} = OpLabel'])
        lo = op(f'OpShiftLeftLogical %uint {cb(0)} {C(4)}')
        hi = op(f"OpBitwiseAnd %uint {op(f'''OpBitwiseOr %uint {op(f'OpShiftLeftLogical %uint {cb(1)} {C(4)}')} {op(f'OpShiftRightLogical %uint {cb(0)} {C(28)}')}''')} {C(131071)}")
        if o:
            a = op(f'OpIAdd %uint {lo} {C(o)}'); hi = op(f"OpIAdd %uint {hi} {op(f'''OpSelect %uint {op(f'OpULessThan %bool {a} {C(o) if guard and i % 2 else lo}')} {C(1)} {C(0)}''')}"); lo = a
        v = op(f'OpFunctionCall %uint %helper {lo} {hi}')
        f.append(f"OpStore {op(f'OpAccessChain %pw %shared {C(i)}')} {v}")
        if store and not i: op(f'OpFunctionCall %void %writer {lo} {hi}')
    if merge: f.extend([f'OpBranch {merge}', f'{merge} = OpLabel'])
    f.extend(['OpReturn', 'OpFunctionEnd'])
    helper('%helper', False)
    if store: helper('%writer', True)
    size = C(len(offsets)); C(1)
    head = '''OpCapability Shader
OpCapability Int64
OpCapability PhysicalStorageBufferAddresses
OpExtension "SPV_KHR_physical_storage_buffer"
OpMemoryModel PhysicalStorageBuffer64 GLSL450
OpEntryPoint GLCompute %main "main"
OpExecutionMode %main LocalSize 1 1 1
OpDecorate %ta ArrayStride 4
OpDecorate %ts BufferBlock
OpMemberDecorate %ts 0 Offset 0
OpDecorate %table DescriptorSet 0
OpDecorate %table Binding 0
OpDecorate %ca ArrayStride 16
OpDecorate %cs Block
OpMemberDecorate %cs 0 Offset 0
OpDecorate %cbuf DescriptorSet 0
OpDecorate %cbuf Binding 1
%void = OpTypeVoid
%bool = OpTypeBool
%uint = OpTypeInt 32 0
%ulong = OpTypeInt 64 0
%v2 = OpTypeVector %uint 2
%fv = OpTypeFunction %void
%fr = OpTypeFunction %uint %uint %uint
%fw = OpTypeFunction %void %uint %uint
'''
    types = f'''%ta = OpTypeRuntimeArray %uint
%ts = OpTypeStruct %ta
%pts = OpTypePointer Uniform %ts
%pt = OpTypePointer Uniform %uint
%table = OpVariable %pts Uniform
%ca = OpTypeArray %uint {C(8)}
%cs = OpTypeStruct %ca
%pcs = OpTypePointer Uniform %cs
%pu = OpTypePointer Uniform %uint
%cbuf = OpVariable %pcs Uniform
%pp = OpTypePointer PhysicalStorageBuffer %uint
%wa = OpTypeArray %uint {size}
%pwa = OpTypePointer Private %wa
%pw = OpTypePointer Private %uint
%shared = OpVariable %pwa Private
'''.replace('%pu = OpTypePointer Uniform %uint\n', '')
    return head + ''.join(f'{i} = OpConstant %uint {v}\n' for v, i in consts.items()) + types + '\n'.join(f).replace('%pu ', '%pt ') + '\n'


def tables(m): return {v for v in m.vars if 0 in m.decos.get(v, {}).get(33, [1])}   # the pool table: binding 0


def mem(a): return (a * 2654435761 ^ a >> 7) & M32


class Run:
    """The function's instructions from its first label up to the first store; words of the table and of the constant buffer as given"""
    def __init__(self, m, table_id, table, cbuf): self.m, self.table_id, self.table, self.cbuf, self.v, self.read = m, table_id, table, cbuf, {}, []

    def get(self, i):
        if i in self.v: return self.v[i]
        w = self.m.consts[i][1]; return w[0] | (w[1] << 32 if len(w) > 1 else 0)

    def step(self, x):
        op, g, a = x[0] & 0xffff, self.get, x[3:]; t = self.m.int_type(x[1]); mask = M64 if t and t[0] == 64 else M32
        two = {128: lambda p, q: p + q & mask, 132: lambda p, q: p * q & mask, 194: lambda p, q: p >> q, 196: lambda p, q: p << q & mask, 197: lambda p, q: p | q,
               199: lambda p, q: p & q, 166: lambda p, q: p | q, 167: lambda p, q: p & q, 170: lambda p, q: int(p == q), 171: lambda p, q: int(p != q), 130: lambda p, q: p - q & mask, 176: lambda p, q: int(p < q), 178: lambda p, q: int(p <= q)}
        if op in two: r = two[op](g(a[0]), g(a[1]))
        elif op in (83, 124): r = g(a[0]); r = r[0] | r[1] << 32 if isinstance(r, tuple) else r
        elif op == 168: r = 1 - g(a[0])
        elif op == 169: r = g(a[1]) if g(a[0]) else g(a[2])
        elif op == 80: r = tuple(g(i) for i in a)
        elif op == 81:
            r = g(a[0])
            for i in a[1:]: r = r[i]
        elif op == 57:
            i, j = self.m.function_range(a[0]); f = self.m.ins[i:j + 1]
            for q, v in zip([y[2] for y in f if y[0] & 0xffff == 55], a[1:]): self.v[q] = g(v)
            r = self.run(f)
        elif op == 120: r = ('phys', g(a[0]))
        elif op == 65: r = g(a[0]) if a[0] in self.v else (a[0], g(a[-1]))
        elif op == 61:
            b, i = g(a[0])
            if b == 'phys':
                n = self.m.types[x[1]][3] if self.m.op(x[1]) == 23 else 1
                self.read += [i + 4 * j for j in range(n)]; r = mem(i) if n == 1 else tuple(mem(i + 4 * j) for j in range(n))
            else: r = self.table[i] if b == self.table_id else self.cbuf[i]
        else: raise NotImplementedError(op)
        self.v[x[2]] = r

    def run(self, body):
        labels = {x[1]: k for k, x in enumerate(body) if x[0] & 0xffff == 248}; k, prev, cur = min(labels.values()), None, None
        while True:
            x = body[k]; op = x[0] & 0xffff; k += 1
            if op == 248: prev, cur = cur, x[1]
            elif op == 249: k = labels[x[1]]
            elif op == 250: k = labels[x[2] if self.get(x[1]) else x[3]]
            elif op == 245: self.v[x[2]] = self.get(next(x[i] for i in range(3, len(x), 2) if x[i + 1] == prev))
            elif op == 62 and self.m.vars.get(self.v.get(x[1], (0,))[0], (0, 0))[1] == 6: self.out[self.v[x[1]][1]] = self.get(x[2])   # (Private)
            elif op == 253: return
            elif op == 254: return self.get(x[1])
            elif op not in (55, 246, 247): self.step(x)


@unittest.skipUnless(shutil.which('spirv-as') and shutil.which('spirv-val'), 'SPIRV-Tools not installed')
class UniformBaseLoads(unittest.TestCase):
    def build(self, text):
        with tempfile.TemporaryDirectory() as d:
            s, o = Path(d) / 'a.spvasm', Path(d) / 'a.spv'; s.write_text(text)
            subprocess.run(['spirv-as', '--target-env', 'spv1.3', str(s), '-o', str(o)], check=True); m = spv.Module(o.read_bytes())
        m.index(); return m, {f: h for f in spv.raw_helpers(m) for h in [spv._raw_load_helper(m, f, tables(m))] if h}

    def test_words_are_the_helpers(self):
        m, shapes = self.build(source(OFFSETS)); self.assertEqual(len(shapes), 1)
        r = spv.uniform_base_loads(m, shapes)
        self.assertEqual((r['calls'], r['bases'], r['words']), (len(OFFSETS), 3, len(OFFSETS)))   # three groups of 4 KiB at most
        self.assertFalse(any(x[0] & 0xffff == spv.OP_FUNCTION_CALL for x in self.main(m)))
        self.check(m, shapes)

    def test_groups_are_the_helpers(self):
        offs = [c for i in range(0, 24, 4) for c in OFFSETS[::-1][i:i + 4][::-1]]   # out of order, runs of neighbours kept
        m, shapes = self.build(source(offs, guard=True))
        r = spv.group_raw_loads(m, shapes)
        self.assertGreaterEqual(r['calls'], 20); self.assertGreater(r['vectors'], 1)   # (9000 lies alone; a group's first read may not dominate them all)
        self.assertEqual(sum(1 for x in self.main(m) if x[0] & 0xffff == spv.OP_FUNCTION_CALL), r['groups'] + len(offs) - r['calls'])   # one search a group
        self.check(m, shapes, offs)

    def test_groups_beside_a_write(self):   # each read stays in its place
        m, shapes = self.build(source(OFFSETS, store=True)); self.assertEqual(spv.group_raw_loads(m, shapes)['calls'], len(OFFSETS) - 1)

    def test_the_build_step(self):   # as vk_android_build.py calls it, and cache_raw_loads after it
        m, shapes = self.build(source(OFFSETS)); st = spv.group_raw_global(m, tables(m)); self.assertEqual(st['uniform']['calls'], len(OFFSETS))
        self.assertEqual(spv.cache_raw_loads(m, tables(m), {}), 0); self.check(m, shapes)
        m, _ = self.build(source(OFFSETS, store=True)); st = spv.group_raw_global(m, tables(m)); self.assertEqual(list(st), ['grouped'])
        m, _ = self.build(source(OFFSETS[:2])); before = m.data(); self.assertEqual((spv.group_raw_global(m, tables(m)), m.data()), ({}, before))

    def main(self, m): a, e = m.function_range(m.entry_function()); return m.ins[a:e + 1]

    def check(self, m, shapes, offsets=OFFSETS):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / 'b.spv'; p.write_bytes(m.data())
            v = subprocess.run(['spirv-val', '--target-env', 'vulkan1.2', str(p)], capture_output=True, text=True); self.assertEqual(v.returncode, 0, v.stderr)
        table_id = next(iter(shapes.values()))['table']; self.assertIn(24, m.decos[table_id])   # NonWritable: a driver may move the search
        body = self.main(m)
        rng, zero, words = random.Random(1), 0, 0
        for _ in range(150):
            cbuf = [rng.getrandbits(32), rng.getrandbits(12)] + [rng.getrandbits(1) for _ in range(6)]; base = (cbuf[0] | cbuf[1] << 32) << 4 & (1 << 49) - 1
            cuts = sorted({((base >> 12) + d) << 12 for d in range(-1, 5) if rng.random() < .7}); ent = [(0, 0, 0)]
            for lo, hi in zip(cuts, cuts[1:]):
                if rng.random() < .8: ent.append((lo, hi - rng.choice([0, 0, 4, 96, 256]), (rng.getrandbits(20) << 12) + (1 << 52) - lo & M64))
            table = [M32] * (8 << spv.GMEM_MAP_LOG2)
            for i, t in enumerate(ent): table[i * 8:i * 8 + 6] = [w for v in t for w in (v & M32, v >> 32)]
            starts = [t[0] for t in ent]; run = Run(m, table_id, table, cbuf); run.out = {}; run.run(body); allowed = set()
            for i, o in enumerate(offsets):
                if i not in run.out: continue   # (its branch was not taken)
                a = base + o; t = ent[bisect.bisect_right(starts, a) - 1]; want = 0
                if a < t[1]: want = mem(a + t[2] & M64); allowed.add(a + t[2] & M64)
                self.assertEqual(run.out[i], want, (hex(a), ent)); zero += want == 0; words += 1
            self.assertLessEqual(set(run.read), allowed)
        self.assertTrue(words / 20 < zero < words * 19 / 20)   # both answers met

    def test_not_over_a_write(self):
        m, shapes = self.build(source(OFFSETS, store=True)); self.assertEqual(len(shapes), 1)
        self.assertIsNone(spv.uniform_base_loads(m, shapes))


if __name__ == '__main__': unittest.main()
