#!/usr/bin/env python3
"""The warp rewrites of pixel shaders (vka_spvpatch.c vka_spv_fs_warp, vka_spv_shfl_up): which modules they take, that each result is valid, and that each shuffle reads the lane the
guest's reads. Needs cc, spirv-as, spirv-dis and spirv-val."""
import os, re, shutil, subprocess, tempfile, unittest
from pathlib import Path
SRC = Path(__file__).resolve().parents[2] / 'gfx/vk_android'
MAIN = r'''
#include "vka_spvpatch.h"
#include <stdio.h>
#include <stdlib.h>
int main(int c, char **v) {
    FILE *f = fopen(v[2], "rb"); static uint32_t w[65536]; size_t n = fread(w, 4, 65536, f), o = 0; fclose(f); int a = 0, b = 0; char e[256] = "";
    uint32_t *r = v[1][0] == 'u' ? vka_spv_shfl_up(w, n, &o, &a, e, 256) : vka_spv_fs_warp(w, n, &o, &a, &b, e, 256);
    printf("%d %d %d %s\n", !!r, a, b, e); if (r) { f = fopen(v[3], "wb"); fwrite(r, 4, o, f); fclose(f); free(r); } return 0;
}'''
HEAD = '''OpCapability Shader
OpCapability GroupNonUniformBallot
OpCapability GroupNonUniformShuffle
OpMemoryModel Logical GLSL450
OpEntryPoint Fragment %main "main" %v %lane{io}
OpExecutionMode %main OriginUpperLeft
OpName %k "k"
OpDecorate %v Location 0
{flat}
OpDecorate %lane BuiltIn SubgroupLocalInvocationId
OpDecorate %lane Flat
OpDecorate %ra ArrayStride 4
OpDecorate %sb BufferBlock
OpMemberDecorate %sb 0 Offset 0
OpDecorate %buf DescriptorSet 0
OpDecorate %buf Binding 0
{deco}%void = OpTypeVoid
%vf = OpTypeFunction %void
%bool = OpTypeBool
%uint = OpTypeInt 32 0
%uv4 = OpTypeVector %uint 4
%float = OpTypeFloat 32
%c0 = OpConstant %uint 0
%c1 = OpConstant %uint 1
%c2 = OpConstant %uint 2
%c3 = OpConstant %uint 3
%c31 = OpConstant %uint 31
%c96 = OpConstant %uint 96
%true = OpConstantTrue %bool
%ra = OpTypeRuntimeArray %uint
%sb = OpTypeStruct %ra
%psb = OpTypePointer Uniform %sb
%pu = OpTypePointer Uniform %uint
%pin = OpTypePointer Input %uint
%pout = OpTypePointer Output %uint
%buf = OpVariable %psb Uniform
%v = OpVariable %pin Input
%lane = OpVariable %pin Input
{glob}%main = OpFunction %void None %vf
%l0 = OpLabel
%k = OpLoad %uint %v
'''
ELECT = '''OpBranch %h
%h = OpLabel
OpLoopMerge %m %ct None
OpBranch %bd
%bd = OpLabel
%b = OpGroupNonUniformBallot %uv4 %c3 %true
%bx = OpCompositeExtract %uint %b 0
%s = OpGroupNonUniformShuffle %uint %c3 %k %bx
%eq = OpIEqual %bool %s %k
%mine = OpGroupNonUniformBallot %uv4 %c3 %eq
%mx = OpCompositeExtract %uint %mine 0
OpBranch %ct
%ct = OpLabel
OpBranchConditional %eq %m %h
%m = OpLabel
%ln = OpLoad %uint %lane
%z = OpBitwiseAnd %uint %mx %ln
%skip = OpINotEqual %bool {skip} %c0
OpSelectionMerge %st None
OpBranchConditional %skip %rt %st
%rt = OpLabel
OpReturn
%st = OpLabel
%ad = OpShiftRightLogical %uint %k %c2
%p = OpAccessChain %pu %buf %c0 %ad
OpStore %p {val}
OpReturn
OpFunctionEnd
'''
SHUF = '''%ln = OpLoad %uint %lane
%seg = OpBitwiseAnd %uint %ln %c31
%src = {op} %uint %seg %c2
%hi = OpBitwiseAnd %uint %ln %c96
%id = OpBitwiseOr %uint %hi %src
%mk = OpBitwiseAnd %uint %c2 %c31
%r = {shuf}
OpStore %out %r
OpReturn
OpFunctionEnd
'''


@unittest.skipUnless(all(shutil.which(x) for x in ('cc', 'spirv-as', 'spirv-dis', 'spirv-val')), 'needs cc and SPIRV-Tools')
class Warp(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.d = tempfile.TemporaryDirectory(); cls.w = Path(cls.d.name); (cls.w / 'm.c').write_text(MAIN)
        subprocess.run(['cc', '-O1', '-w', '-I', SRC, '-I', SRC.parent / 'nvn', '-I', SRC.parents[1], cls.w / 'm.c', SRC / 'vka_spvpatch.c', '-o', cls.w / 'm'], check=True)

    @classmethod
    def tearDownClass(cls): cls.d.cleanup()

    def run_on(self, mode, body, out=False, flat='OpDecorate %v Flat'):
        text = HEAD.format(io=' %out' if out else '', flat=flat, deco='OpDecorate %out Location 0\n' if out else '', glob='%out = OpVariable %pout Output\n' if out else '') + body
        (self.w / 'a').write_text(text); a, b = self.w / 'a.spv', self.w / 'b.spv'; b.unlink(missing_ok=True)
        subprocess.run(['spirv-as', '--target-env', 'vulkan1.1', self.w / 'a', '-o', a], check=True); subprocess.run(['spirv-val', '--target-env', 'vulkan1.1', a], check=True)
        r = subprocess.run([self.w / 'm', mode, a, b], capture_output=True, text=True, check=True).stdout.split()[:3]
        if not b.exists(): return r, ''
        subprocess.run(['spirv-val', '--target-env', 'vulkan1.1', b], check=True)
        return r, subprocess.run(['spirv-dis', '--no-color', b], capture_output=True, text=True, check=True).stdout

    def elect(self, skip='%z', val='%c1', **k): return self.run_on('w', ELECT.format(skip=skip, val=val), **k)

    def test_election_dropped(self):
        r, t = self.elect(); self.assertEqual(r, ['1', '0', '1'])
        self.assertNotIn('OpGroupNonUniform', t.split('OpFunction ')[1]); self.assertEqual((t.count('OpStore'), t.count('OpLabel')), (1, 1))

    def test_election_kept(self):
        self.assertEqual(self.elect(skip='%k')[0][0], '0')            # the object's own number decides
        self.assertEqual(self.elect(val='%mx')[0][0], '0')            # not a constant
        self.assertEqual(self.elect(val='%k')[0][0], '0')
        self.assertEqual(self.elect(out=True)[0][0], '0')             # writes a colour too
        b = ELECT.format(skip='%z', val='%c1')
        self.assertEqual(self.run_on('w', b.replace('OpIEqual %bool %s %k', 'OpIEqual %bool %k %c0'))[0][0], '0')
        self.assertEqual(self.run_on('w', b.replace('%ad = OpShiftRightLogical %uint %k', '%ad = OpShiftRightLogical %uint %ln'))[0][0], '0')   # the address differs by lane

    def test_butterfly(self):
        r, t = self.run_on('w', SHUF.format(op='OpBitwiseXor', shuf='OpGroupNonUniformShuffle %uint %c3 %k %id'), out=True)
        self.assertEqual(r, ['1', '1', '0']); self.assertEqual(len(re.findall('ShuffleXor %uint', t)), 1)
        self.assertEqual(self.run_on('w', SHUF.format(op='OpISub', shuf='OpGroupNonUniformShuffle %uint %c3 %k %id'), out=True)[0][0], '0')   # SHFL.UP is no butterfly

    def test_up(self):
        xor = 'OpGroupNonUniformShuffleXor %uint %c3 %k %mk'
        r, t = self.run_on('u', SHUF.format(op='OpISub', shuf=xor), out=True)
        self.assertEqual(r[:2], ['1', '1']); self.assertNotIn('ShuffleXor', t)
        src = re.search(r'OpGroupNonUniformShuffle %uint %uint_3 %k (%\w+)', t)[1]; self.assertRegex(t, re.escape(src) + r' = OpISub %uint %\w+ %uint_2')
        self.assertEqual(self.run_on('u', SHUF.format(op='OpBitwiseXor', shuf=xor), out=True)[0][0], '0')   # a true butterfly stays

    def test_lanes(self):
        for lane in range(128):
            for i in range(32):
                self.assertEqual(lane & 96 | (lane & 31) ^ i, lane ^ i)
                if (lane & 31) >= i: self.assertEqual(lane & 96 | (lane & 31) - i, lane - i)


if __name__ == '__main__': unittest.main()