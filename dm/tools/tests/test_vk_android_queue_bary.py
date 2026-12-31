"""Synthetic modules through the persistent queue passes, per_vertex_native and the run-time barycentric rewrites, each result checked by spirv-val.
Run: python3 dm/tools/tests/test_vk_android_queue_bary.py (needs spirv-as, spirv-val, cc)"""
import os, subprocess, sys, tempfile
ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'dm/gfx/tools'))
import vk_android_spv as spv

CS = '''OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint GLCompute %main "main"
OpExecutionMode %main LocalSize 1 1 1
OpDecorate %arr ArrayStride 4
OpDecorate %blk Block
OpMemberDecorate %blk 0 Offset 0
OpDecorate %q DescriptorSet 0
OpDecorate %q Binding 0
%void = OpTypeVoid
%fn = OpTypeFunction %void
%u = OpTypeInt 32 0
%bool = OpTypeBool
%c0 = OpConstant %u 0
%c1 = OpConstant %u 1
%c9 = OpConstant %u 9
%arr = OpTypeRuntimeArray %u
%blk = OpTypeStruct %arr
%pblk = OpTypePointer StorageBuffer %blk
%pu = OpTypePointer StorageBuffer %u
%q = OpVariable %pblk StorageBuffer
%main = OpFunction %void None %fn
%e = OpLabel
OpBranch %h
%h = OpLabel
OpLoopMerge %m %c None
OpBranch %b
%b = OpLabel
%p = OpAccessChain %pu %q %c0 %c1
%old = OpAtomicCompareExchange %u %p %c1 %c0 %c0 %c9 %c0
%mn = OpAtomicUMin %u %p %c1 %c0 %c1
%ad = OpAtomicIAdd %u %p %c1 %c0 %c1
%t = OpIEqual %bool %mn %c0
OpBranch %c
%c = OpLabel
OpBranchConditional %t %h %m
%m = OpLabel
OpReturn
OpFunctionEnd
'''
PV = 64   # PER_VERTEX_BASE
def ps(interp):
    pv = ''.join(f'OpName %pv{v} "dm_pv1_{v}"\n' for v in range(3)); dec = ''.join(f'OpDecorate %pv{v} Location {PV + 3 + v}\nOpDecorate %pv{v} Flat\n' for v in range(3))
    return f'''OpCapability Shader
OpCapability FragmentBarycentricKHR
OpExtension "SPV_KHR_fragment_shader_barycentric"
OpMemoryModel Logical GLSL450
OpEntryPoint Fragment %main "main" %o %bc %pv0 %pv1 %pv2 {'%iv' if interp else ''}
OpExecutionMode %main OriginUpperLeft
{pv}OpDecorate %o Location 0
OpDecorate %bc BuiltIn BaryCoordKHR
{dec}{'OpDecorate %iv Location 1' if interp else ''}
%void = OpTypeVoid
%fn = OpTypeFunction %void
%f = OpTypeFloat 32
%v3 = OpTypeVector %f 3
%v4 = OpTypeVector %f 4
%pi3 = OpTypePointer Input %v3
%pi4 = OpTypePointer Input %v4
%po4 = OpTypePointer Output %v4
%bc = OpVariable %pi3 Input
%pv0 = OpVariable %pi4 Input
%pv1 = OpVariable %pi4 Input
%pv2 = OpVariable %pi4 Input
{'%iv = OpVariable %pi4 Input' if interp else ''}
%o = OpVariable %po4 Output
%main = OpFunction %void None %fn
%e = OpLabel
%w = OpLoad %v3 %bc
%w0 = OpCompositeExtract %f %w 0
%w1 = OpCompositeExtract %f %w 1
%w2 = OpCompositeExtract %f %w 2
%a = OpLoad %v4 %pv0
%b = OpLoad %v4 %pv1
%c = OpLoad %v4 %pv2
%a1 = OpVectorTimesScalar %v4 %a %w0
%b1 = OpVectorTimesScalar %v4 %b %w1
%c1 = OpVectorTimesScalar %v4 %c %w2
%s1 = OpFAdd %v4 %a1 %b1
%s2 = OpFAdd %v4 %s1 %c1
{'%i = OpLoad %v4 %iv' if interp else ''}
{'%r = OpFAdd %v4 %s2 %i' if interp else '%r = OpFNegate %v4 %s2'}
OpStore %o %r
OpReturn
OpFunctionEnd
'''
VS = '''OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %pos %o1
OpDecorate %pos BuiltIn Position
OpDecorate %o1 Location 1
%void = OpTypeVoid
%fn = OpTypeFunction %void
%f = OpTypeFloat 32
%v4 = OpTypeVector %f 4
%po = OpTypePointer Output %v4
%c = OpConstant %f 1
%k = OpConstantComposite %v4 %c %c %c %c
%pos = OpVariable %po Output
%o1 = OpVariable %po Output
%main = OpFunction %void None %fn
%e = OpLabel
OpStore %pos %k
OpStore %o1 %k
OpReturn
OpFunctionEnd
'''
C = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "vka_spvpatch.h"
static uint32_t *rd(const char *p, size_t *n) { FILE *f = fopen(p, "rb"); fseek(f, 0, 2); long z = ftell(f); rewind(f); uint32_t *w = malloc(z); if (fread(w, 1, z, f) != (size_t)z) exit(9); fclose(f); *n = z / 4; return w; }
static void wr(const char *p, const uint32_t *w, size_t n) { FILE *f = fopen(p, "wb"); fwrite(w, 4, n, f); fclose(f); }
int main(int c, char **v) {
    size_t nv, nf, on = 0; uint32_t *vs = rd(v[1], &nv), *fs = rd(v[2], &nf); char er[256] = ""; vka_vs_out_sig sig; vka_bary_gs_info info; memset(&sig, 0, sizeof sig); memset(&info, 0, sizeof info);
    uint32_t *o = vka_spv_bary_flatten(fs, nf, &on, er, sizeof er); if (!o) { printf("flatten: %s\n", er); return 1; } wr(v[3], o, on);
    if (vka_spv_vs_outs(vs, nv, &sig) != 0) { printf("vs_outs\n"); return 1; }
    o = vka_spv_bary_to_gs(fs, nf, 32, &info, &on, er, sizeof er); if (!o) { printf("bary_to_gs: %s\n", er); return 1; } wr(v[4], o, on);
    o = vka_spv_make_bary_gs(&sig, &info, &on, er, sizeof er); if (!o) { printf("make_gs: %s\n", er); return 1; } wr(v[5], o, on);
    return 0;
}
'''
def main():
    fails = 0
    with tempfile.TemporaryDirectory() as d:
        P = lambda n: os.path.join(d, n)
        def asm(name, text):
            open(P(name + '.txt'), 'w').write(text)
            subprocess.run(['spirv-as', '--target-env', 'vulkan1.1', P(name + '.txt'), '-o', P(name)], check=True); return P(name)
        def val(name):
            nonlocal fails
            r = subprocess.run(['spirv-val', '--target-env', 'vulkan1.1', P(name)], capture_output=True, text=True)
            print('ok  ' if r.returncode == 0 else 'FAIL', name, (r.stdout + r.stderr).strip()[:300]); fails += r.returncode != 0
        val(os.path.basename(asm('cs', CS)))
        m = spv.Module(open(P('cs'), 'rb').read()); q = spv.find_persistent_queue(m)
        assert q is not None, 'the queue was not found'
        r = spv.order_persistent_queue(m, q); n = spv.cap_non_barrier_loops(m, 4096)
        assert r == (3, 2) and n == 1, (r, n)
        open(P('cs_out'), 'wb').write(m.data()); val('cs_out')
        src = os.path.join(ROOT, 'dm/gfx/vk_android'); open(P('t.c'), 'w').write(C)
        subprocess.run(['cc', '-O1', '-w', '-D_GNU_SOURCE', '-I', src, P('t.c'), os.path.join(src, 'vka_spvpatch.c'), '-lm', '-o', P('t')], check=True)
        asm('vs', VS)
        for interp in (0, 1):
            n = f'ps{interp}'; asm(n, ps(interp))
            m = spv.Module(open(P(n), 'rb').read()); assert spv.per_vertex_native(m) == [1]
            open(P(n + '_native'), 'wb').write(m.data()); val(n + '_native')
            r = subprocess.run([P('t'), P('vs'), P(n + '_native'), P(n + '_flat'), P(n + '_fs'), P(n + '_gs')], capture_output=True, text=True)
            if r.returncode: print('FAIL', n, r.stdout, r.returncode); fails += 1; continue
            for s in ('_flat', '_fs', '_gs'): val(n + s)
            if '--dis' in sys.argv: print(subprocess.run(['spirv-dis', '--no-color', P(n + '_gs')], capture_output=True, text=True).stdout[:6000])
    print('FAILED' if fails else 'test_vk_android_queue_bary: ok'); return fails
if __name__ == '__main__': sys.exit(1 if main() else 0)
