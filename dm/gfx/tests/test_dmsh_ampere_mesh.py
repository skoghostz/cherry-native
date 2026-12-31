#!/usr/bin/env python3
"""Switch 2 task / mesh programs through the offline translator (dmsh_xlate, arch sm86, stage ts / ms): the stage memory instructions 0x923 / 0x927
(Ryujinx Instructions/InstEmitAmpereMesh.cs) in hand-encoded programs, emitted as SPV_EXT_mesh_shader TaskEXT / MeshEXT entry points (CodeGen/Spirv/SpirvMeshEntry.cs)
that must pass spirv-val --target-env vulkan1.3 (SPIRV_VAL, default spirv-val on PATH), and forms the translator refuses. Needs DMSH_TEST_XLATE (the translator)
like the other translator tests."""
import json, os, shutil, struct, subprocess, tempfile, unittest
from pathlib import Path

EXIT = (0x000fea0003800000, 0x000000000000794d)   # hi, lo: EXIT
RZ = 255
CTL = (1 << 41) | (7 << 46) | (7 << 49)   # control bits: stall 1, no write or read barrier, no wait
STAGE_LOAD, STAGE_STORE = 0x923, 0x927
HEADER, TASK_READ, TASK_WRITE, PLANES, INDICES, COUNTS = 0x7800, 0x3800, 0xb800, 0xf800, 0x8000, 0x8800   # the mode words (bits 64..95)
VAL = os.environ.get('SPIRV_VAL') or shutil.which('spirv-val')


def inst(hi, lo): return struct.pack('<QQ', lo, hi)


def stage(op, mode, rd=0, ra=RZ, rb=0, imm=0):
    """0x923 Rd, [Ra + imm] / 0x927 [Ra + imm], Rb, unpredicated"""
    return inst(mode | CTL, op | 0x7000 | rd << 16 | ra << 24 | rb << 32 | imm << 40)


def program(*insts): return bytes(0x80) + b''.join(insts) + inst(*EXIT)   # a zero SPH (no local memory), as the code area of a graphics stage


# SPIR-V numbers the checks read
OP_ENTRY_POINT, OP_EXECUTION_MODE, OP_DECORATE, OP_VARIABLE, OP_EMIT_MESH_TASKS, OP_SET_MESH_OUTPUTS = 15, 16, 71, 59, 5294, 5295
MODEL_TASK, MODEL_MESH = 5364, 5365
MODE_LOCAL_SIZE, MODE_OUTPUT_VERTICES, MODE_OUTPUT_PRIMITIVES, MODE_OUTPUT_TRIANGLES = 17, 26, 5270, 5298
DEC_SPEC_ID, DEC_BUILTIN, DEC_LOCATION, DEC_PER_PRIMITIVE = 1, 11, 30, 5271
BUILTIN_PRIMITIVE_TRIANGLE_INDICES = 5296
BUILTIN_POINT_SIZE, BUILTIN_PRIMITIVE_POINT_INDICES, BUILTIN_CULL_PRIMITIVE = 1, 5294, 5299
MODE_OUTPUT_POINTS = 27
OP_MEMBER_DECORATE = 72
SC_TASK_PAYLOAD = 5402


def parse(spv):
    """→ {opcode: [operand word lists]} of a SPIR-V module"""
    w = struct.unpack(f'<{len(spv) // 4}I', spv)
    ops, i = {}, 5
    while i < len(w):
        n = w[i] >> 16
        ops.setdefault(w[i] & 0xffff, []).append(list(w[i + 1:i + n]))
        i += max(1, n)
    return w[1], ops


@unittest.skipUnless(os.environ.get('DMSH_TEST_XLATE'), 'set DMSH_TEST_XLATE to the offline translator')
class Mesh(unittest.TestCase):
    def run_jobs(self, code, **job):
        d = tempfile.mkdtemp(prefix='ampere_mesh_'); self.addCleanup(shutil.rmtree, d, True)
        work = Path(d); (work / 'k.bin').write_bytes(code)
        j = dict(key='k', code=str(work / 'k.bin'), arch='sm86', tex={}, img={}, attr={}, fout={}, debug=True, subgroup_size=64, ssbo_align=64, gs_passthrough=False)
        j.update(job)
        (work / 'jobs.json').write_text(json.dumps([j]))
        r = subprocess.run([os.environ['DMSH_TEST_XLATE'], str(work / 'jobs.json'), d], capture_output=True, text=True)
        return r, work

    def translate(self, code, **job):
        r, work = self.run_jobs(code, **job)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        spv = (work / 'k.spv').read_bytes()
        if VAL:
            v = subprocess.run([VAL, '--target-env', 'vulkan1.3', str(work / 'k.spv')], capture_output=True, text=True)
            self.assertEqual(v.returncode, 0, v.stdout + v.stderr)
        return parse(spv), json.loads((work / 'k.res.json').read_text())

    def refused(self, code, text, **job):
        r, work = self.run_jobs(code, **job)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('[RED] k: NotSupportedException', r.stderr)
        self.assertIn(text, r.stderr)
        self.assertFalse((work / 'k.spv').exists())

    # A task: its workgroup index (header word 0) into the payload at 0x10, and as the mesh workgroups to launch (+4)
    TASK = program(stage(STAGE_LOAD, HEADER, rd=0), stage(STAGE_STORE, TASK_WRITE, rb=0, imm=0x10), stage(STAGE_STORE, TASK_WRITE, rb=0, imm=4))

    def test_task(self):
        (version, ops), res = self.translate(self.TASK, stage='ts', local=[32, 1, 1], mesh=[0, 0, 64])
        self.assertEqual(version, 0x10400)   # SPV_EXT_mesh_shader takes SPIR-V 1.4
        self.assertEqual([e[0] for e in ops[OP_ENTRY_POINT]], [MODEL_TASK])
        self.assertIn([ops[OP_ENTRY_POINT][0][1], MODE_LOCAL_SIZE, 32, 1, 1], ops[OP_EXECUTION_MODE])
        self.assertEqual(len(ops[OP_EMIT_MESH_TASKS]), 1)
        payload = [v for v in ops[OP_VARIABLE] if v[2] == SC_TASK_PAYLOAD]
        self.assertEqual(len(payload), 1)
        self.assertEqual(ops[OP_EMIT_MESH_TASKS][0][3], payload[0][1])   # the payload goes with the launch
        self.assertEqual(res['stage'], 'ts')

    # A mesh program: its index (task memory word 0), a payload word by it, the four position planes and the generic planes of vertex 0, one per-primitive value of
    # primitive 0, triangle 0's indices (bytes 4..6) and the primitive count (byte 3)
    MESH = program(stage(STAGE_LOAD, TASK_READ, rd=1), stage(STAGE_LOAD, TASK_READ, rd=2, ra=1, imm=0x10),
                   *[stage(STAGE_STORE, PLANES, rb=2, imm=0x80 * p) for p in range(6)],
                   stage(STAGE_STORE, PLANES, rb=2, imm=2 * 6 * 0x80),   # 64 vertices: 2 chunks of 6 planes, then the per-primitive chunk
                   stage(STAGE_STORE, INDICES, rb=RZ, imm=4), stage(STAGE_STORE, INDICES, rb=1, imm=5), stage(STAGE_STORE, INDICES, rb=2, imm=6),
                   stage(STAGE_STORE, COUNTS, rb=1, imm=3))
    MESH_LAYOUT = [64, 32, 64, 0, 1, 2, 3, 4, 5, -1, 8, -3, 9, -2, 3]   # g0.xy per vertex, g1.xy per primitive (values 0 and 2; 1 has no output), g3 padded

    def test_mesh(self):
        (version, ops), res = self.translate(self.MESH, stage='ms', local=[32, 1, 1], mesh=self.MESH_LAYOUT, gl_depth_spec=0)
        self.assertEqual(version, 0x10400)
        ep = ops[OP_ENTRY_POINT][0]
        self.assertEqual(ep[0], MODEL_MESH)
        modes = {m[1]: m[2:] for m in ops[OP_EXECUTION_MODE] if m[0] == ep[1]}
        self.assertEqual(modes[MODE_OUTPUT_VERTICES], [64])
        self.assertEqual(modes[MODE_OUTPUT_PRIMITIVES], [32])
        self.assertIn(MODE_OUTPUT_TRIANGLES, modes)
        self.assertEqual(len(ops[OP_SET_MESH_OUTPUTS]), 1)
        decos = {}
        for dc in ops[OP_DECORATE]: decos.setdefault(dc[0], {})[dc[1]] = dc[2:]
        locations = {d[DEC_LOCATION][0]: DEC_PER_PRIMITIVE in d for d in decos.values() if DEC_LOCATION in d}
        self.assertEqual(locations, {0: False, 1: True, 3: False})   # per vertex g0 and the padded g3, per primitive g1
        self.assertTrue(any(d.get(DEC_BUILTIN) == [BUILTIN_PRIMITIVE_TRIANGLE_INDICES] for d in decos.values()))
        self.assertTrue(any(d.get(DEC_SPEC_ID) == [0] for d in decos.values()))   # the GL depth constant
        self.assertEqual(len([v for v in ops[OP_VARIABLE] if v[2] == SC_TASK_PAYLOAD]), 1)
        self.assertEqual(res['mesh'], {'max_vertices': 64, 'max_primitives': 32, 'vertex_locations': [0, 3], 'primitive_locations': [1]})
        # SPIR-V 1.4: the entry point lists every global variable
        self.assertEqual(set(ep[2 + (len(b'main') + 4) // 4:]), {v[1] for v in ops[OP_VARIABLE] if v[2] != 7})

    # Fast Fusion's pairs: the task lists its meshlets as half-words (mode 0xb400), the mesh reads them back (0x3400), and the mesh's one per-primitive value is the
    # primitive id (value code 133)
    def test_task_halfword_store(self):
        OP_ATOMIC_AND, OP_ATOMIC_OR = 240, 241
        (_, ops), _ = self.translate(program(stage(STAGE_LOAD, HEADER, rd=0), stage(STAGE_STORE, 0xb400, ra=0, rb=0, imm=0x12), stage(STAGE_STORE, TASK_WRITE, rb=0, imm=4)),
                                     stage='ts', local=[32, 1, 1], mesh=[0, 0, 64])
        self.assertEqual((len(ops.get(OP_ATOMIC_AND, [])), len(ops.get(OP_ATOMIC_OR, []))), (1, 1))   # the word's other half may be another invocation's

    def test_mesh_halfword_load(self):
        OP_BITFIELD_U_EXTRACT = 203
        (_, ops), _ = self.translate(program(stage(STAGE_LOAD, TASK_READ, rd=1), stage(STAGE_LOAD, 0x3400, rd=2, ra=1, imm=0x10), stage(STAGE_STORE, PLANES, rb=2), stage(STAGE_STORE, COUNTS, rb=1, imm=3)),
                                     stage='ms', local=[32, 1, 1], mesh=[64, 32, 64, 0, 1, 2, 3])
        self.assertEqual(len(ops.get(OP_BITFIELD_U_EXTRACT, [])), 1)

    def test_mesh_planes_read_back(self):   # mode 0xf800 on a load: from the workgroup copy of the planes, as a mesh program cannot read its outputs
        OP_FUNCTION, OP_LOAD, SC_OUTPUT = 54, 61, 3
        code = program(stage(STAGE_LOAD, TASK_READ, rd=1), stage(STAGE_STORE, PLANES, rb=1), stage(STAGE_LOAD, PLANES, rd=2, ra=1), stage(STAGE_STORE, PLANES, rb=2, imm=0x80), stage(STAGE_STORE, COUNTS, rb=1, imm=3))
        (_, ops), _ = self.translate(code, stage='ms', local=[32, 1, 1], mesh=[64, 32, 64, 0, 1, 2, 3])
        (_, plain), _ = self.translate(program(stage(STAGE_LOAD, TASK_READ, rd=1), stage(STAGE_STORE, PLANES, rb=1), stage(STAGE_STORE, PLANES, rb=1, imm=0x80), stage(STAGE_STORE, COUNTS, rb=1, imm=3)),
                                       stage='ms', local=[32, 1, 1], mesh=[64, 32, 64, 0, 1, 2, 3])
        self.assertEqual(len(ops[OP_FUNCTION]), len(plain[OP_FUNCTION]) + 1)   # the plane load
        outputs = {v[1] for v in ops[OP_VARIABLE] if v[2] == SC_OUTPUT}
        self.assertFalse([l for l in ops[OP_LOAD] if l[2] in outputs])

    @staticmethod
    def cull_flags(ops): return [d for d in ops[OP_DECORATE] if d[1:] == [DEC_BUILTIN, BUILTIN_CULL_PRIMITIVE]]

    def test_mesh_viewport_mask(self):   # Final Fantasy VII Rebirth's 306 mesh programs: the per-primitive viewport mask (code 134, the last value) culls the primitive
        for layout, locations in (([64, 32, 64, 0, 1, 2, 3, 4, 5, -1, 134], []), ([64, 32, 64, 0, 1, 2, 3, 8, 9, -1, 4, 134], [0])):
            with self.subTest(layout=layout):
                (_, ops), res = self.translate(self.MESH, stage='ms', local=[32, 1, 1], mesh=layout)
                self.assertEqual(len(self.cull_flags(ops)), 1)
                self.assertEqual(res['mesh']['primitive_locations'], locations)   # the mask is no location
        self.refused(self.MESH, '', stage='ms', local=[32, 1, 1], mesh=[64, 32, 64, 0, 1, 2, 3, 4, 134])   # not per vertex

    def test_mesh_cull_distance(self):   # Final Fantasy VII Rebirth's cull distance 7 (code 151): negative at the three corners culls, with no CullDistance built-in
        OP_FORD_LESS_THAN, CAP_CULL_DISTANCE = 184, 33
        for layout, slots in (([64, 32, 64, 0, 1, 2, 3, 4, 151], 1), ([64, 32, 64, 0, 1, 2, 3, 4, 145, 151], 2), ([64, 32, 64, 0, 1, 2, 3, 4, 151, -1, 134], 1),
                              ([124, 126, 64, *range(4, 60), 0, 1, 2, 3, 151], 1)):   # (the last: more planes than the workgroup copy holds)
            with self.subTest(layout=layout):
                (_, ops), res = self.translate(self.MESH, stage='ms', local=[32, 1, 1], mesh=layout)
                self.assertNotIn([CAP_CULL_DISTANCE], ops[17])
                self.assertEqual(len(self.cull_flags(ops)), 1)
                self.assertEqual(len(ops[OP_FORD_LESS_THAN]), 3 * slots * -(-layout[1] // 32))   # (each of the 32 threads tests its share of the primitives)
        self.refused(self.MESH, '', stage='ms', local=[32, 1, 1], mesh=[64, 32, 64, 0, 1, 2, 3, -1, 151])   # not per primitive

    @unittest.skipUnless(shutil.which('cc') and os.name == 'posix', 'a C compiler')
    def test_mesh_cull_through_compute(self):   # the same programs as the compute fallback draws them (vk_android/vka_memu_spv.c): both of its modules validate
        import ctypes as C
        root = Path(__file__).resolve().parents[1]; d = tempfile.mkdtemp(prefix='memu_'); self.addCleanup(shutil.rmtree, d, True)
        subprocess.run(['cc', '-shared', '-fPIC', '-O1', '-w', '-I', str(root / 'vk_android'), '-I', str(root / 'nvn'), str(root / 'vk_android/vka_memu_spv.c'), '-o', d + '/m.so'], check=True)
        lib = C.CDLL(d + '/m.so'); L = C.create_string_buffer(65536); U = C.POINTER(C.c_uint32)
        lib.vka_memu_cs.restype = lib.vka_memu_vs.restype = U
        lib.vka_memu_layout_of.argtypes = [U, C.c_size_t, C.c_char_p, C.c_char_p, C.c_size_t]
        for layout in ([64, 32, 64, 0, 1, 2, 3, 4, 5, -1, 134], [64, 32, 64, 0, 1, 2, 3, 4, 151], [64, 32, 64, 0, 1, 2, 3, 4, 151, -1, 134]):
            r, work = self.run_jobs(self.MESH, stage='ms', local=[32, 1, 1], mesh=layout)
            self.assertEqual(r.returncode, 0, r.stderr)
            w = (work / 'k.spv').read_bytes(); src = (C.c_uint32 * (len(w) // 4)).from_buffer_copy(w)
            e0 = C.create_string_buffer(256); self.assertTrue(lib.vka_memu_layout_of(src, len(src), L, e0, 256), e0.value)
            forms = (('cs', lambda n, err: lib.vka_memu_cs(src, C.c_size_t(len(src)), 0, C.byref(n), err, C.c_size_t(256))), ('vs', lambda n, err: lib.vka_memu_vs(L, 0, C.byref(n), err, C.c_size_t(256))))
            for name, f in forms:
                with self.subTest(layout=layout, form=name):
                    n, err = C.c_size_t(), C.create_string_buffer(256)
                    out = f(n, err); self.assertTrue(out, err.value)
                    (work / 'c.spv').write_bytes(C.string_at(out, n.value * 4))
                    if VAL:
                        v = subprocess.run([VAL, '--target-env', 'vulkan1.3', str(work / 'c.spv')], capture_output=True, text=True)
                        self.assertEqual(v.returncode, 0, v.stdout + v.stderr)

    def test_mesh_shared_area(self):   # Final Fantasy VII Rebirth: 0xb800 stores and loads right after the planes (control +0x5c bytes, job mesh_shared)
        code = program(stage(STAGE_STORE, TASK_WRITE, rb=1, imm=0x800), stage(STAGE_LOAD, TASK_WRITE, rd=2, imm=0x804), stage(STAGE_STORE, PLANES, rb=2), stage(STAGE_STORE, COUNTS, rb=RZ, imm=3))
        job = dict(stage='ms', local=[32, 1, 1], mesh=[128, 126, 128, 0, 1, 2, 3])
        (_, ops), _ = self.translate(code, mesh_shared=384, **job)
        consts = {c[1]: c[2] for c in ops[43]}; arrays = {a[0]: consts.get(a[2]) for a in ops[28]}; ptrs = {p[0]: p[2] for p in ops[32] if p[1] == 4}
        self.assertIn(96 + 1, [arrays.get(ptrs[v[0]]) for v in ops[OP_VARIABLE] if v[2] == 4])
        self.refused(code, 'without a shared area', **job)

    def test_mesh_primitive_id(self):
        BUILTIN_PRIMITIVE_ID = 7
        code = program(stage(STAGE_LOAD, HEADER, rd=1), stage(STAGE_STORE, PLANES, rb=1), stage(STAGE_STORE, PLANES, rb=1, imm=2 * 4 * 0x80), stage(STAGE_STORE, COUNTS, rb=1, imm=3))
        for layout in ([64, 32, 64, 0, 1, 2, 3, -1, 133], [256, 256, 64, *range(4), *range(4, 60), -1, 133]):   # with the plane copy, and past its budget
            (_, ops), res = self.translate(code, stage='ms', local=[32, 1, 1], mesh=layout)
            ids = [dc[0] for dc in ops[OP_DECORATE] if dc[1:3] == [DEC_BUILTIN, BUILTIN_PRIMITIVE_ID]]
            self.assertEqual(len(ids), 1)
            self.assertIn([ids[0], DEC_PER_PRIMITIVE], ops[OP_DECORATE])
            self.assertEqual((res['mesh']['primitive_locations'], res['mesh']['primitive_id']), ([], True))

    def test_mesh_without_payload(self):   # a mesh program run without a task reads only its index: no task payload declared
        (_, ops), _ = self.translate(program(stage(STAGE_LOAD, HEADER, rd=1), stage(STAGE_STORE, PLANES, rb=1), stage(STAGE_STORE, COUNTS, rb=RZ, imm=3)),
                                     stage='ms', local=[32, 1, 1], mesh=[32, 16, 128, 0, 1, 2, 3])
        self.assertFalse([v for v in ops[OP_VARIABLE] if v[2] == SC_TASK_PAYLOAD])

    # A point mesh, as Ocarina of Time's foliage depth meshes (28f82c129deea140): the point size in plane 0 (code 132, before position), position, one index byte per
    # point at 4 + t (mesh_topology 1)
    POINTS = program(stage(STAGE_LOAD, HEADER, rd=1), *[stage(STAGE_STORE, PLANES, rb=1, imm=0x80 * p) for p in range(5)],
                     stage(STAGE_STORE, INDICES, rb=RZ, imm=4), stage(STAGE_STORE, COUNTS, rb=1, imm=3))

    def test_point_mesh(self):
        (_, ops), res = self.translate(self.POINTS, stage='ms', local=[32, 1, 1], mesh=[32, 32, 128, 132, 0, 1, 2, 3], mesh_topology=1)
        ep = ops[OP_ENTRY_POINT][0]
        modes = {m[1]: m[2:] for m in ops[OP_EXECUTION_MODE] if m[0] == ep[1]}
        self.assertIn(MODE_OUTPUT_POINTS, modes)
        self.assertNotIn(MODE_OUTPUT_TRIANGLES, modes)
        builtins = [dc[2] for dc in ops[OP_DECORATE] if dc[1] == DEC_BUILTIN]
        self.assertIn(BUILTIN_PRIMITIVE_POINT_INDICES, builtins)
        self.assertIn(BUILTIN_CULL_PRIMITIVE, builtins)   # points past the program's count are culled (a point cannot be degenerate)
        self.assertNotIn(BUILTIN_PRIMITIVE_TRIANGLE_INDICES, builtins)
        self.assertIn(BUILTIN_POINT_SIZE, [md[3] for md in ops[OP_MEMBER_DECORATE] if md[2] == DEC_BUILTIN])
        self.assertEqual(res['mesh']['vertex_locations'], [])   # the point size is no generic location

    def test_position_invariant_under_relaxed_precision(self):   # as the vertex stages' gl_Position: a prepass and an EQUAL pass must agree on it
        DEC_INVARIANT = 18
        for reduced in (True, False):
            (_, ops), _ = self.translate(self.MESH, stage='ms', local=[32, 1, 1], mesh=self.MESH_LAYOUT, reduced=reduced)
            self.assertEqual(any(md[1:3] == [0, DEC_INVARIANT] for md in ops.get(OP_MEMBER_DECORATE, [])), reduced)

    def test_triangle_mesh_has_no_point_size(self):
        (_, ops), _ = self.translate(self.MESH, stage='ms', local=[32, 1, 1], mesh=self.MESH_LAYOUT)
        self.assertNotIn(BUILTIN_POINT_SIZE, [md[3] for md in ops.get(OP_MEMBER_DECORATE, []) if md[2] == DEC_BUILTIN])

    def test_refused_points_without_point_size(self):
        self.refused(self.POINTS, 'point mesh program without a point size plane', stage='ms', local=[32, 1, 1], mesh=[32, 32, 128, 0, 1, 2, 3], mesh_topology=1)

    def test_refused_lines(self):
        self.refused(self.POINTS, '2 vertices per primitive', stage='ms', local=[32, 1, 1], mesh=[32, 32, 128, 132, 0, 1, 2, 3], mesh_topology=2)

    def test_refused_mode(self):
        self.refused(program(stage(STAGE_STORE, 0x9800, rb=0)), 'stage memory mode 0x9800', stage='ms', local=[32, 1, 1], mesh=[32, 16, 128, 0, 1, 2, 3])

    def test_refused_window_of_the_other_stage(self):
        self.refused(program(stage(STAGE_STORE, TASK_WRITE, rb=0, imm=4)), 'in a mesh program', stage='ms', local=[32, 1, 1], mesh=[32, 16, 128, 0, 1, 2, 3])
        self.refused(program(stage(STAGE_STORE, PLANES, rb=0)), 'in a task program', stage='ts', local=[32, 1, 1], mesh=[0, 0, 64])

    def test_refused_outside_task_and_mesh(self):
        self.refused(program(stage(STAGE_STORE, PLANES, rb=0)), 'outside a task / mesh program', stage='vs')

    def test_refused_header_word(self):   # only the header word at 0 is known
        self.refused(program(stage(STAGE_LOAD, HEADER, rd=1, imm=4)), 'other than [RZ + 0]', stage='ts', local=[32, 1, 1], mesh=[0, 0, 64])


if __name__ == '__main__':
    unittest.main()
