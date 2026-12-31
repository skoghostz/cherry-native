#!/usr/bin/env python3
"""MATCH and REDUX (dmsh_xlate, arch sm86) on a host subgroup wider than the warp: every lane read is a ShuffleXor by a constant, never the generic shuffle Mesa's ir3 lowers to a
loop of 32 passes (Swap2-Native 8667b5a08), and the lane mask / reduction is what each lane of a 64-lane subgroup must get. Needs DMSH_TEST_XLATE and spirv-val."""
import json, os, random, struct, subprocess, sys, tempfile, unittest
from pathlib import Path
sys.path[:0] = [str(Path(__file__).resolve().parent), str(Path(__file__).resolve().parents[1] / 'tools')]
from test_dmsh_ampere_mem import EXIT, inst
from test_dmsh_ampere_alu import STORE, waiting, s2r_tid
import vk_android_spv as spv

SHUFFLE, SHUFFLE_XOR, BALLOT = 345, 346, 339
MATCH = (0x000fe200000e0000 | 1 << 15, 0x00000009000673a1)     # MATCH.ANY R6, R9
REDUX_ADD = (0x000fe200000e0000 | 3 << 14, 0x00000009000473c4)  # REDUX.SUM UR4, R9
MOV_UR4 = (0x000fe20000000f00, 0x0000000400067c02)              # MOV R6, UR4


@unittest.skipUnless(os.environ.get('DMSH_TEST_XLATE'), 'set DMSH_TEST_XLATE to the offline translator')
class WideSubgroup(unittest.TestCase):
    def module(self, *code, size=64):
        with tempfile.TemporaryDirectory() as d:
            w = Path(d); (w / 'k.bin').write_bytes(inst(*s2r_tid(9)) + b''.join(inst(*waiting(i)) for i in code) + inst(*waiting(STORE)) + inst(*EXIT))
            (w / 'j').write_text(json.dumps([dict(key='k', stage='cs', arch='sm86', code=str(w / 'k.bin'), tex={}, img={}, attr={}, fout={}, local=[32, 1, 1], debug=True,
                                                  nvn2_cs=[0, 0, 3, 0x40, 0], shared=0x1000, subgroup_size=size)]))
            r = subprocess.run([os.environ['DMSH_TEST_XLATE'], str(w / 'j'), d], capture_output=True, text=True); self.assertTrue((w / 'k.spv').exists(), r.stdout + r.stderr)
            v = subprocess.run(['spirv-val', '--target-env', 'vulkan1.2', str(w / 'k.spv')], capture_output=True, text=True); self.assertEqual(v.returncode, 0, v.stderr)
            return spv.Module((w / 'k.spv').read_bytes())

    def masks(self, m):   # the constant xor mask of each ShuffleXor
        return sorted(m.consts[x[5]][1][0] for x in m.ins if x[0] & 0xffff == SHUFFLE_XOR)

    def count(self, m, op): return sum(1 for x in m.ins if x[0] & 0xffff == op)

    def test_match(self):
        m = self.module(MATCH); self.assertEqual((self.masks(m), self.count(m, SHUFFLE)), (list(range(1, 32)), 0))
        n = self.module(MATCH, size=32); self.assertEqual(self.count(n, SHUFFLE_XOR), 0); self.assertGreater(self.count(n, SHUFFLE), 0)   # a 32-lane host as before

    def test_redux(self):
        m = self.module(REDUX_ADD, MOV_UR4); self.assertEqual((self.masks(m), self.count(m, SHUFFLE)), (list(range(1, 32)), 0))


class Rule(unittest.TestCase):
    """The two rules as the translator writes them, over 64 lanes with random values and active masks"""
    def test_same_as_the_segment_loop(self):
        rnd = random.Random(3)
        for _ in range(200):
            v = [rnd.randrange(4) for _ in range(64)]; on = [rnd.getrandbits(32), rnd.getrandbits(32)]
            for lane in range(64):
                seg, active = lane & 31, on[lane >> 5]
                if not active >> seg & 1: continue
                old = sum(1 << k for k in range(32) if v[lane & ~31 | k] == v[lane]) & active
                new = 1 << seg
                for d in range(1, 32): new |= (1 << (seg ^ d)) if v[lane ^ d] == v[lane] else 0
                self.assertEqual(new & active, old)
                self.assertEqual(sum(v[lane ^ d] for d in range(32) if active >> (seg ^ d) & 1), sum(v[lane & ~31 | k] for k in range(32) if active >> k & 1))


if __name__ == '__main__': unittest.main()
