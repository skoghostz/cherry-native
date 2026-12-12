"""The Android shader library's delta update (android/SHADERS.md#delta-updates): vk_android_delta.py's entry hash, manifest and ABI digest, the profiles' committed
manifests (hashes only: the leak check), and the launcher's side of it on the JVM (ShaderLibs.java with android/app/src/jvmtest's ShaderLibsJvmTest: which older library
plays while the update runs, how many shaders an update translates). The libraries here are small ones written with the header layout of dmsh_abi_vk.h. No game files;
the JVM part is skipped without a JDK. The whole delta (a version A library upgraded to B, byte-identical to a full B build) is the Mac simulation in SHADERS.md."""
import json
import ast
import collections
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
WORDS = REPO / 'android/app/src/main/java/dev/nxnative/android/Words.java'   # the pure classes' text (Words), compiled with them
sys.path.insert(0, str(REPO / 'dm/gfx/tools'))
import vk_android_delta as delta   # noqa: E402

try: from compression import zstd
except ImportError:
    try: from backports import zstd   # pyright: ignore[reportMissingImports]
    except ImportError: zstd = None

SRC = REPO / 'android/app/src/main/java/dev/nxnative/android/ShaderLibs.java'
TEST = REPO / 'android/app/src/jvmtest/java/dev/nxnative/android/ShaderLibsJvmTest.java'
VK = delta.VK
GAME = '040074A01BF12000'


def spirv(n, seed):   # a SPIR-V-looking module of n words
    return struct.pack('<5I', 0x07230203, 0x00010300, 0, 8, 0) + bytes((seed * 7 + i) & 0xff for i in range(4 * n - 20))


def entry(key, stage=4, nmods=1, nb=1, c1=b'', m0=0, b0=0, c1_off=0):
    return delta.ENTRY.pack(int(key, 16), 0, stage, nmods, 0x40, m0, b0, nb, 0, 1, 1, 1, 1, 0, 0, c1_off, len(c1), 0)


def bind(n): return struct.pack('<BBHBBHhHBBhHHI', 1, 6, 4 * 64 + n, 0, 0, 1, n, 0, 0, 0, -1, 0xFFFF, 0, 0)


def borrowed(*names):
    """Functions of dmsh_build.py by name (vk_android_build.py takes them the same way: borrow)"""
    src = (REPO / 'dm/gfx/tools/dmsh_build.py').read_text()
    ns = {'os': os, 'collections': collections}
    exec(compile(ast.Module(body=[n for n in ast.parse(src).body if isinstance(n, ast.FunctionDef) and n.name in names], type_ignores=[]), 'dmsh_build.py', 'exec'), ns)
    return [ns[n] for n in names]


def profile_keys(prof):
    """The keys a phone builds for a profile folder: delta.phone_keys with the profile's map, selected set and pairs"""
    load_pairs, build_keys = borrowed('load_pairs', 'build_keys')
    mapk = {c[3] for c in (l.rstrip('\n').split('\t') for l in (prof / 'shader_map.tsv').read_text().splitlines()) if len(c) > 4 and c[0].endswith('.bin')}
    seen = prof / delta.SELECTED
    g = type('G', (), {'table': lambda self, t: prof / t})()
    return delta.phone_keys(mapk, seen.read_text() if seen.exists() else None, load_pairs(g, str(prof / 'shader_map.tsv')), build_keys)


def write_lib(path, version, game=GAME, abi='', shaders=(), codec=1, inputs='5dd843bed8d1'):
    """A library with shaders [(key, [SPIR-V modules], c1)], as write_library lays it out (entries sorted, then bindings, modules, the blob 16-aligned)"""
    entries, binds, mods, blob = bytearray(), bytearray(), bytearray(), bytearray()
    nb = nm = 0
    def put(b):
        nonlocal blob
        blob += b'\0' * (-len(blob) % 16); o = len(blob); blob += b; return o
    for key, ms, c1 in sorted(shaders):
        c1o = put(c1) if c1 else 0; m0, b0 = nm, nb
        for v, s in enumerate(ms):
            st = zstd.compress(s) if codec == 1 else s
            mods += delta.MOD.pack(put(st), len(s), len(st), v, codec, 0); nm += 1
        binds += bind(0); nb += 1
        entries += entry(key, nmods=len(ms), c1=c1, m0=m0, b0=b0, c1_off=c1o)
    eo = 128; bo = eo + len(entries); mo = bo + len(binds); blo = (mo + len(mods) + 15) // 16 * 16
    pad = lambda s: s.encode().ljust(16, b'\0')
    head = delta.HEAD.pack(VK['LIB_MAGIC'], VK['LIB_VERSION'], pad('a139922bad5c'), pad(version), pad(game), pad(inputs), len(shaders), eo, nb, bo, nm, mo,
                           blo, len(blob), 64, 64, abi.encode().ljust(12, b'\0'))
    data = head + entries + binds + mods
    data += b'\0' * (blo - len(data)) + blob
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    Path(path).write_bytes(data)


@unittest.skipIf(zstd is None, 'no zstd in this Python')
class EntryHash(unittest.TestCase):
    def setUp(self): self.tmp = Path(tempfile.mkdtemp(prefix='vkdelta_'))
    def tearDown(self): shutil.rmtree(self.tmp, ignore_errors=True)

    def test_hash_ignores_positions_codec_and_header(self):
        a, b = spirv(40, 1), spirv(60, 2)
        sh = [('00000000000000aa', [a], b'\x01' * 16), ('00000000000000bb', [b, spirv(60, 3)], b'')]
        write_lib(self.tmp / 'A.lib', '111111111111', shaders=sh)
        write_lib(self.tmp / 'B.lib', '222222222222', abi='0123456789ab', shaders=sh[::-1] + [('0000000000000001', [spirv(10, 9)], b'\x02' * 8)], codec=0)   # another order of the blob, raw
        _, ha = delta.library_hashes(str(self.tmp / 'A.lib'), zstd)
        L, hb = delta.library_hashes(str(self.tmp / 'B.lib'), zstd)
        self.assertEqual((L.version, L.game, L.abi), ('222222222222', GAME, '0123456789ab'))
        self.assertEqual(ha['00000000000000aa'], hb['00000000000000aa'])
        self.assertEqual(ha['00000000000000bb'], hb['00000000000000bb'])
        self.assertEqual(delta.to_translate(ha, hb), ['0000000000000001'])
        self.assertEqual(delta.Library(str(self.tmp / 'A.lib')).abi, '', 'a library made before the field has no ABI')

    def test_damaged_module_is_a_value_error(self):
        """A damaged module in an older library makes that entry one to translate, never a stop: a frame zstd refuses is a ValueError (ZstdError is none), and one it
        decodes anyway (the frames carry no checksum) gives other SPIR-V, so another hash"""
        write_lib(self.tmp / 'A.lib', '111111111111', shaders=[('00000000000000aa', [spirv(400, 1)], b'')])
        L = delta.Library(str(self.tmp / 'A.lib')); good = L.hash_of(0, zstd)[1]
        off, size, stored, *_ = delta.MOD.unpack_from(L.m, L.mo); L.close()
        outcomes = set()
        for at in range(stored):
            d = bytearray((self.tmp / 'A.lib').read_bytes()) if at == 0 else d
            d0 = bytes(d); d[L.blob_off + off + at] ^= 0x5a; (self.tmp / 'B.lib').write_bytes(bytes(d)); d = bytearray(d0)
            L2 = delta.Library(str(self.tmp / 'B.lib'))
            try: outcomes.add('other hash' if L2.hash_of(0, zstd)[1] != good else 'SAME')
            except ValueError: outcomes.add('refused')
            finally: L2.close()
        self.assertNotIn('SAME', outcomes)
        self.assertIn('refused', outcomes)

    def test_hash_sees_every_part(self):
        e, bd, c1, m = entry('00000000000000aa'), bind(0), b'\x01' * 16, [(0, spirv(40, 1))]
        h = delta.entry_hash(e, bd, c1, m)
        self.assertEqual(h, delta.entry_hash(entry('00000000000000aa', m0=7, b0=9, c1_off=48), bd, c1, m), 'positions in the file are not part of an entry')
        for other in (delta.entry_hash(entry('00000000000000aa', stage=0), bd, c1, m), delta.entry_hash(e, bind(1), c1, m), delta.entry_hash(e, bd, b'\x02' * 16, m),
                      delta.entry_hash(e, bd, c1, [(1, m[0][1])]), delta.entry_hash(e, bd, c1, [(0, spirv(40, 2))]), delta.entry_hash(e, bd, c1, m + [(1, spirv(8, 1))])):
            self.assertNotEqual(h, other)

    def test_high_offset_bits(self):
        """Offsets past 4 GiB (a blob as Pokemon Pokopia's, 9.8 GB) keep their high bits in the module's off_hi and the entry's c1_off_hi: read as part of the offset
        (here they point past this small blob, so the entry is refused), and not part of the hash, as the low bits are not"""
        write_lib(self.tmp / 'A.lib', '111111111111', shaders=[('00000000000000aa', [spirv(40, 1)], b'\x01' * 16)])
        L = delta.Library(str(self.tmp / 'A.lib')); L.entry(0); mo, eo = L.mo, L.eo; L.close()
        for at in (mo + 14, eo + 56):   # off_hi, c1_off_hi
            d = bytearray((self.tmp / 'A.lib').read_bytes()); struct.pack_into('<H', d, at, 1); (self.tmp / 'B.lib').write_bytes(bytes(d))
            L2 = delta.Library(str(self.tmp / 'B.lib'))
            with self.assertRaises(ValueError): L2.entry(0)
            L2.close()
        self.assertEqual(delta.mod_off(0x10, 2), 0x200000010)
        e = bytearray(entry('00000000000000aa', c1_off=0x20)); struct.pack_into('<I', e, 56, 3)
        self.assertEqual(delta.c1_off(e), 0x300000020)
        self.assertEqual(delta.entry_hash(bytes(e), bind(0), b'', []), delta.entry_hash(entry('00000000000000aa'), bind(0), b'', []), 'c1_off_hi is a position in the file')


class Manifest(unittest.TestCase):
    H = {'00000000000000aa': '0123456789abcdef', '00000000000000bb': '-'}

    def setUp(self): self.tmp = Path(tempfile.mkdtemp(prefix='vkmanifest_'))
    def tearDown(self): shutil.rmtree(self.tmp, ignore_errors=True)

    def test_round_trip(self):
        t = delta.format_manifest('76b097613f15', GAME, '5dd843bed8d1', self.H, [('66d1dd2cd5ff', 2322)])
        m = delta.parse_manifest(t)
        self.assertEqual((m['version'], m['game'], m['inputs'], m['from'], m['hashes']), ('76b097613f15', GAME, '5dd843bed8d1', {'66d1dd2cd5ff': 2322}, self.H))

    def test_stamp_rows(self):
        o, n = 'a' * 64, 'b' * 64
        t = delta.format_manifest('76b097613f15', GAME, '5dd843bed8d1', self.H, [('66d1dd2cd5ff', 0)], [('66d1dd2cd5ff', o, n)])
        self.assertEqual(delta.parse_manifest(t)['stamp'], {'66d1dd2cd5ff': (o, n)})
        for bad in (f'stamp\t66d1dd2cd5ff\t{o}', f'stamp\t66d1dd2cd5ff\t{o}\t{n}\t1', f'stamp\t66d1dd2cd5ff\t{o[:-1]}g\t{n}', f'stamp\t/home/x\t{o}\t{n}'):
            self.assertTrue(delta.manifest_problems(t + bad + '\n'), bad)

    def test_stamp_only(self):
        sh = [('00000000000000aa', [spirv(10, 1)], b''), ('00000000000000bb', [spirv(12, 2)], b'')]
        a, b, c = self.tmp / 'a.lib', self.tmp / 'b.lib', self.tmp / 'c.lib'
        write_lib(a, '66d1dd2cd5ff', shaders=sh)
        write_lib(b, '6607c8d19abc', abi='01b52a48538b', shaders=sh)
        self.assertTrue(delta.stamp_only(a, b))
        self.assertEqual(delta.restamped_header(a.read_bytes()[:128], '6607c8d19abc', '01b52a48538b'), b.read_bytes()[:128])
        write_lib(c, '6607c8d19abc', abi='01b52a48538b', shaders=sh[:1] + [('00000000000000bb', [spirv(12, 3)], b'')])
        self.assertFalse(delta.stamp_only(a, c), 'a module differs')
        write_lib(c, '6607c8d19abc', game='0100000000001000', abi='01b52a48538b', shaders=sh)
        self.assertFalse(delta.stamp_only(a, c), 'another game in the header')

    def test_leaks_refused(self):
        t = delta.format_manifest('76b097613f15', GAME, '5dd843bed8d1', self.H)
        for extra in ('/home/someone/game\t1', 'name\tDonkey', '00000000000000cc\t0123456789abcdeg', '00000000000000cc\t0123', 'version\t76b097613f15', 'from\tabc\t1'):
            self.assertTrue(delta.manifest_problems(t + extra + '\n'), extra)
        self.assertTrue(delta.manifest_problems(t.replace('# The Android', '# /home/x The Android')))
        self.assertTrue(delta.manifest_problems(t.replace(f'game\t{GAME}\n', '')))
        with self.assertRaises(ValueError): delta.format_manifest('76b097613f15', GAME, '/home/x/inputs', self.H)

    def test_committed_manifests(self):
        """Every profile's vk_delta.tsv holds keys and hashes only, of that profile's shader map. One of an older version than this tree's is stale (a full build of this
        version gives it again: vk_android_build.py --publish-delta), which a phone takes as no manifest: a full build"""
        found = 0
        for f in sorted(REPO.glob('dm/games/*/vk_delta.tsv')):
            found += 1
            text = f.read_text()
            self.assertEqual(delta.manifest_problems(text), [], f)
            m = delta.parse_manifest(text)
            self.assertEqual(m['game'], f.parent.name, f)
            hdr = (REPO / 'dm/gfx/nvn/dmsh_chain_vk.h').read_text()
            # only a manifest of this tree's version must hold exactly the keys a phone builds: an older one serves no phone (it is a full build until it is published again),
            # and its profile may have gained keys since (shader_seen.tsv) that only a build of that older version could hash
            # (an excuse-only manifest, hashes none and every row "-": it names the shaders that do not build, so the phone's REQUIRE_ALL step excuses them, and gives no entry to
            # reuse; written for a version whose full Mac build was not made, Forgejo #339. It is not a published delta, and a phone translates everything else as before)
            excuse_only = bool(m['hashes']) and set(m['hashes'].values()) == {'-'}
            if f'"{m["version"]}"' in hdr and not excuse_only:
                self.assertEqual(set(m['hashes']), profile_keys(f.parent), f'{f}: not the keys a phone builds (its shader_map.tsv, or its shader_seen.tsv with their pairs)')
            if f'"{m["version"]}"' not in hdr: print(f'\n{f} is of version {m["version"]}, older than this tree\'s: phones make a full build until it is published again', file=sys.stderr)
            self.assertNotIn(m['version'], m['from'])


@unittest.skipIf(zstd is None, 'no zstd in this Python')
class KeyList(unittest.TestCase):
    """A key-list build (a profile's selected set, as the phone passes it) with the profile's manifest: what it keeps from older libraries, what it translates and what
    its end checks, for a manifest of the same selection, of another (a shader_seen.tsv changed since it was published) and for older libraries of either"""
    A, B, C, D, E = (f'00000000000000{x}' for x in ('aa', 'bb', 'cc', 'dd', 'ee'))

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='vkkeys_'))
        self.mod = {k: [spirv(20 + i, i)] for i, k in enumerate((self.A, self.B, self.C, self.D, self.E))}
        write_lib(self.tmp / 'new.lib', '222222222222', shaders=[(k, m, b'') for k, m in self.mod.items()])   # the Mac's library of this version
        _, self.h = delta.library_hashes(str(self.tmp / 'new.lib'), zstd)
        # the profile's manifest: its selection A, B, C (D, E are other shaders of the map); C did not build on the Mac
        self.man = delta.parse_manifest(delta.format_manifest('222222222222', GAME, '5dd843bed8d1', {self.A: self.h[self.A], self.B: self.h[self.B], self.C: '-'}))

    def tearDown(self): shutil.rmtree(self.tmp, ignore_errors=True)

    def lib(self, name, version, shaders):
        write_lib(self.tmp / name, version, shaders=shaders)
        return delta.Library(str(self.tmp / name))

    def test_reuse(self):
        """The selection's keys whose entry an older library has as the manifest has it are kept; one whose entry changed is translated; "-" is never taken"""
        old = self.lib('old.lib', '111111111111', [(self.A, self.mod[self.A], b''), (self.B, [spirv(9, 9)], b''), (self.C, self.mod[self.C], b'')])
        keys = [self.A, self.B, self.C]
        cand = delta.reuse_candidates(self.man, keys, set())
        self.assertEqual(cand, [self.A, self.B], 'C did not build on the Mac: translated, never taken')
        got = {k: delta.find_entry(self.man, k, [old], zstd)[0] for k in cand}
        self.assertEqual(got[self.A].version, '111111111111')
        self.assertIsNone(got[self.B], 'B changed in this version: translated')
        L, ent, errs = delta.find_entry(self.man, self.A, [old], zstd)
        self.assertEqual((ent[0], errs), (self.A, []))
        self.assertEqual(delta.reuse_candidates(self.man, keys, {self.A}), [self.B], 'a key with a result already (an earlier run) is not taken again')
        old.close()

    def test_partial_reuse_newest_first(self):
        """Two older libraries: each key from the newest that has it as the manifest has it; a damaged entry is passed over for an older one"""
        new_old = self.lib('v2.lib', '111111111112', [(self.A, [spirv(9, 9)], b''), (self.B, self.mod[self.B], b'')])
        old_old = self.lib('v1.lib', '111111111111', [(self.A, self.mod[self.A], b''), (self.B, self.mod[self.B], b'')])
        libs = [new_old, old_old]
        self.assertEqual(delta.find_entry(self.man, self.A, libs, zstd)[0].version, '111111111111', 'A changed in the newer one: the older one\'s is as the manifest has it')
        self.assertEqual(delta.find_entry(self.man, self.B, libs, zstd)[0].version, '111111111112', 'newest first')
        for L in libs: L.close()
        d = bytearray((self.tmp / 'v2.lib').read_bytes()); L = delta.Library(str(self.tmp / 'v2.lib'))
        _, _, _, _, mods = L.entry(L.index[self.B]); off = delta.MOD.unpack_from(L.m, L.mo + delta.MOD.size * 1)[0]; L.close()
        d[L.blob_off + off:L.blob_off + off + 8] = b'\xff' * 8; (self.tmp / 'v2.lib').write_bytes(bytes(d))
        libs = [delta.Library(str(self.tmp / 'v2.lib')), delta.Library(str(self.tmp / 'v1.lib'))]
        L, _, errs = delta.find_entry(self.man, self.B, libs, zstd)
        self.assertEqual(L.version, '111111111111', 'the damaged newest entry passed over')
        for L in libs: L.close()

    def test_selection_changed(self):
        """A build of another selection than the manifest's (shader_seen.tsv changed, the manifest not published again): only the keys both have are kept and checked;
        a key the manifest lacks is translated and not checked, whatever an older library holds for it; the manifest's other keys do not count"""
        old = self.lib('old.lib', '111111111111', [(k, m, b'') for k, m in self.mod.items()])   # an older library holding every key unchanged
        keys = [self.A, self.E]
        self.assertEqual(delta.coverage(self.man, keys), ([self.A], [self.E]))
        self.assertEqual(delta.reuse_candidates(self.man, keys, set()), [self.A], 'E is not in the manifest: never kept, even with an entry in an older library')
        inm, outm, diff = delta.check(self.man, keys, {self.A: self.h[self.A], self.E: self.h[self.E]})
        self.assertEqual((inm, outm, diff), ([self.A], [self.E], []), 'E built here is not a difference; B (in the manifest, not in this build) is not missing')
        self.assertEqual(delta.not_built_there(self.man, [self.E]), set(), 'a failure of E is not excused by the manifest')
        self.assertEqual(delta.coverage(None, keys), ([], keys))
        old.close()

    def test_check(self):
        """The end of the build: an entry not as the manifest has it, one the manifest has and the library lacks, and "-" not built: as the manifest has it"""
        keys = [self.A, self.B, self.C]
        self.assertEqual(delta.check(self.man, keys, {self.A: self.h[self.A], self.B: self.h[self.B]})[2], [])
        self.assertEqual(delta.check(self.man, keys, {self.A: self.h[self.A]})[2], [(self.B, self.h[self.B], None)])
        self.assertEqual(delta.check(self.man, keys, {self.A: self.h[self.B], self.B: self.h[self.B], self.C: self.h[self.C]})[2],
                         [(self.A, self.h[self.A], self.h[self.B]), (self.C, '-', self.h[self.C])])

    def test_phone_keys(self):
        """The keys a published manifest must hold: the map without a selected set; with one, its keys in the map and their paired pixel shaders in the map"""
        load_pairs, build_keys = borrowed('load_pairs', 'build_keys')
        mapk = {self.A, self.B, self.C, self.D}
        pairs = collections.defaultdict(set, {self.A: {self.D, self.E}})
        self.assertEqual(delta.phone_keys(mapk, None, pairs, build_keys), mapk)
        seen = f'key\tstage\n{self.A}\tvertex\n{self.E}\tvertex\n{self.A}\tvertex\n'
        self.assertEqual(delta.selection(seen, mapk), [self.A], 'only keys of the map, once')
        self.assertEqual(delta.phone_keys(mapk, seen, pairs, build_keys), {self.A, self.D}, 'A with its pixel shader D (E is no shader of the map)')
        with self.assertRaises(ValueError): delta.phone_keys(mapk, 'key\tstage\n', pairs, build_keys)

    def test_selected_profiles(self):
        """Every profile with a selected set: its phone keys are the selection with the pixel shaders its pairs name (Pokopia: 8,161)"""
        for seen in sorted((REPO / 'dm/games').glob('*/' + delta.SELECTED)):
            k = profile_keys(seen.parent)
            self.assertTrue(k and k <= {c[3] for c in (l.split('\t') for l in (seen.parent / 'shader_map.tsv').read_text().splitlines()) if len(c) > 4 and c[0].endswith('.bin')}, seen.parent.name)


class Abi(unittest.TestCase):
    def test_header_current(self):
        self.assertIn(f'#define DMSH_VK_ABI "{delta.abi_digest()}"', (REPO / 'dm/gfx/nvn/dmsh_chain_vk.h').read_text(),
                      'dm/gfx/nvn/dmsh_chain_vk.h is stale: run dm/gfx/tools/vk_android_build.py --header and commit it')

    def test_comments_do_not_count(self):
        d = Path(tempfile.mkdtemp(prefix='vkabi_'))
        try:
            a, b = d / 'dmsh_abi_vk.h', d / 'dmsh_abi.h'
            shutil.copy(delta.ABI_VK, a); shutil.copy(delta.ABI, b)
            base = delta.abi_digest((str(a), str(b)))
            self.assertEqual(base, delta.abi_digest(), 'the digest of a copy is the digest')
            a.write_text(a.read_text().replace('// The Vulkan shader library ABI', '/* a note */\n//   The   Vulkan shader library ABI, reflowed'))
            self.assertEqual(delta.abi_digest((str(a), str(b))), base)
            a.write_text(re.sub(r'(#define DMSH_VK_ABI_REV )(\d+)', lambda m: m[1] + str(int(m[2]) + 1), a.read_text()))
            self.assertNotEqual(delta.abi_digest((str(a), str(b))), base, 'DMSH_VK_ABI_REV moves it')
            shutil.copy(delta.ABI_VK, a); b.write_text(b.read_text() + '\n#define DMSH_SOMETHING_NEW 4\n')
            self.assertNotEqual(delta.abi_digest((str(a), str(b))), base, 'dmsh_abi.h is part of it')
        finally: shutil.rmtree(d, ignore_errors=True)

    def test_compat_table_is_for_this_abi(self):
        """dm/gfx/vk_android/vka_abi_compat.h: the older ABIs the replay and the launcher also play were checked against this tree's ABI (VKA_ABI_COMPAT_FOR), none of
        them is this ABI, and the file is not one the digest reads (a row moves no version)"""
        h = (REPO / 'dm/gfx/vk_android/vka_abi_compat.h').read_text()
        define = lambda n: re.search(rf'#define\s+{n}\s+"([^"]*)"', h).group(1)
        self.assertEqual(define('VKA_ABI_COMPAT_FOR'), delta.abi_digest(),
                         'DMSH_VK_ABI moved: check vka_abi_compat.h\'s rows against the ABI headers\' diff, then raise VKA_ABI_COMPAT_FOR (docs/reference/shaders.md)')
        rows = re.findall(r'\{"([0-9a-f]{12})",', h)
        self.assertEqual(define('DMSH_VK_ABI_COMPAT').split(), rows, 'DMSH_VK_ABI_COMPAT (the launcher\'s list) is the table\'s ABIs in order')
        self.assertNotIn(delta.abi_digest(), rows)
        self.assertNotIn('vka_abi_compat', ' '.join(map(os.path.basename, (delta.ABI_VK, delta.ABI))))
        self.assertIn('674db0a4ff79', rows, 'the ABI before a319e773 (the write log of pages): libraries of it play while their update runs')

    def test_build_uses_these(self):
        src = (REPO / 'dm/gfx/tools/vk_android_build.py').read_text()
        self.assertIn("'tools/vk_android_delta.py'", src, 'vk_android_delta.py decides what a build reuses: it is one of DMSH_VK_CHAIN\'s files')
        self.assertIn('delta.HEAD.pack(', src)


@unittest.skipUnless(shutil.which('javac') and shutil.which('java'), 'no JDK')
@unittest.skipIf(zstd is None, 'no zstd in this Python')
class Launcher(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix='shlibs_'))
        subprocess.run(['javac', '-Xlint:all', '-Werror', '-d', str(cls.tmp / 'classes'), str(SRC), str(WORDS), str(TEST)], check=True, capture_output=True, text=True)

    @classmethod
    def tearDownClass(cls): shutil.rmtree(cls.tmp, ignore_errors=True)

    def java(self, *a):
        r = subprocess.run(['java', '-Dstdout.encoding=UTF-8', '-cp', str(self.tmp / 'classes'), 'dev.nxnative.android.ShaderLibsJvmTest', *map(str, a)],
                           capture_output=True, text=True, encoding='utf-8')
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout.rstrip('\n').split(' ', 1)[1]

    def test_card_updating_text(self):
        # the game card's state while the background shader update runs (MainActivity.updateTick)
        self.assertEqual(self.java('updating', 1234, 22852, 'about 12 min left', 0), 'Ready \u00b7 updating shaders 1,234 / 22,852 \u00b7 about 12 min left')
        self.assertEqual(self.java('updating', 1234, 22852, '-', 0), 'Ready \u00b7 updating shaders 1,234 / 22,852')
        self.assertEqual(self.java('updating', 0, 0, '-', 0), 'Ready \u00b7 updating shaders')                      # no count from the job yet
        self.assertEqual(self.java('updating', 500, 400, '-', 0), 'Ready \u00b7 updating shaders 400 / 400')         # never more than the total
        self.assertEqual(self.java('updating', 1234, 22852, 'about 12 min left', 1), 'Ready \u00b7 shader update paused 1,234 / 22,852')

    def test_header_as_python_reads_it(self):
        p = self.tmp / 'h/v-222222222222/dmsh_vk.lib'
        write_lib(p, '222222222222', abi='0123456789ab', shaders=[('00000000000000aa', [spirv(10, 1)], b'')])
        L = delta.Library(str(p))
        self.assertEqual(self.java('header', p), '\t'.join([L.chain, L.version, L.game, L.inputs, L.abi]))
        write_lib(p, '222222222222', shaders=[])
        self.assertEqual(self.java('header', p).split('\t')[4], '')
        p.write_bytes(b'not a library' * 20)
        self.assertEqual(self.java('header', p), 'null')

    def test_playable(self):
        pack = self.tmp / 'pack'; abi = delta.abi_digest(); cur = '76b097613f15'
        sh = [('00000000000000aa', [spirv(10, 1)], b'')]
        write_lib(pack / 'shaders/v-111111111111/dmsh_vk.lib', '111111111111', abi=abi, shaders=sh)
        self.assertEqual(self.java('playable', pack, GAME, cur, abi), 'v-111111111111')
        time.sleep(0.02); os.utime(pack / 'shaders/v-111111111111/dmsh_vk.lib', (time.time() - 100, time.time() - 100))
        write_lib(pack / 'shaders/v-222222222222/dmsh_vk.lib', '222222222222', abi=abi, shaders=sh)
        write_lib(pack / 'shaders/v-333333333333/dmsh_vk.lib', '333333333333', abi='0123456789ab', shaders=sh)   # another ABI
        write_lib(pack / 'shaders/v-444444444444/dmsh_vk.lib', '444444444444', shaders=sh)                         # made before the field
        write_lib(pack / 'shaders/v-555555555555/dmsh_vk.lib', '555555555555', game='0100000000001000', abi=abi, shaders=sh)   # another game
        self.assertEqual(self.java('playable', pack, GAME, cur, abi), 'v-222222222222', 'the newest of this game with this ABI')
        self.assertEqual(self.java('playable', pack, GAME, '222222222222', abi), 'v-111111111111', 'never the current version (that is the usual check)')
        self.assertEqual(self.java('playable', pack, GAME, cur, 'unknown'), 'none', 'an APK built without the ABI plays its own version only')
        self.assertEqual(self.java('older', pack, GAME, '222222222222'), '111111111111,333333333333,444444444444')
        self.assertEqual(self.java('playable', self.tmp / 'nothing', GAME, cur, abi), 'none')
        # made before the abi field: not playable by the ABI rule, but the last resort the launcher does not block (with a warning) and the replay loads
        self.assertEqual(self.java('legacy', pack, GAME, cur), 'v-444444444444')
        self.assertEqual(self.java('legacy', pack, GAME, '444444444444'), 'none', 'never the current version')
        self.assertEqual(self.java('legacy', pack, '0100000000001000', cur), 'none', 'never another game\'s')

    def test_carry(self):
        """A code update's new pack takes the library its predecessor plays on: one library, whole, under its own name, and nothing is left when it cannot be copied"""
        old, new, abi, cur = self.tmp / 'carry_old', self.tmp / 'carry_new', delta.abi_digest(), '222222222222'; sh = [('00000000000000aa', [spirv(20, 1)], b'')]
        new.mkdir()
        self.assertEqual(self.java('carry', old, new, GAME, cur, abi), 'null', 'the old pack has no library')
        self.assertEqual(list(new.iterdir()), [])
        write_lib(old / 'shaders/v-333333333333/dmsh_vk.lib', '333333333333', abi='0123456789ab', shaders=sh)
        self.assertEqual(self.java('carry', old, new, GAME, cur, abi), 'null', 'an ABI the host does not play')
        lib = old / 'shaders/v-111111111111/dmsh_vk.lib'
        write_lib(lib, '111111111111', abi=abi, shaders=sh); (lib.parent / 'inputs.tsv').write_text('inputs\t5dd843bed8d1\n')
        self.assertEqual(self.java('carry', old, new, '0100000000001000', cur, abi), 'null', 'another game\'s')
        self.assertEqual(self.java('carry', old, old, GAME, cur, abi), 'null', 'onto itself')
        self.assertEqual(self.java('carry', old, new, GAME, cur, abi), 'v-111111111111')
        self.assertEqual([p.name for p in (new / 'shaders').iterdir()], ['v-111111111111'], 'no temporary folder stays')
        for n in ('dmsh_vk.lib', 'inputs.tsv'): self.assertEqual((new / 'shaders/v-111111111111' / n).read_bytes(), (lib.parent / n).read_bytes())
        self.assertEqual(self.java('playable', new, GAME, cur, abi), 'v-111111111111', 'the host plays it')
        self.assertEqual(self.java('carry', old, new, GAME, cur, abi), 'null', 'there already')
        full = self.tmp / 'carry_full'; full.mkdir(); (full / 'shaders').write_text('')   # no folder can be made: the copy fails
        self.assertEqual(self.java('carry', old, full, GAME, cur, abi), 'failed')

    def test_sample_candidate(self):
        """A sampled keep may take over an older library exactly when the update would be optional (same ABI and inputs, the layer covers the game) and no sample for this version
        concluded about that library yet; DM_SHADER_SAMPLE=0 turns it off; the result file's verdict is read back"""
        pack = self.tmp / 'pack_sample'; abi = delta.abi_digest(); cur = '76b097613f15'; inp = '5dd843bed8d1'
        write_lib(pack / 'shaders/v-222222222222/dmsh_vk.lib', '222222222222', abi=abi, shaders=[('00000000000000aa', [spirv(20, 1)], b'')], inputs=inp)
        self.assertEqual(self.java('samplecand', pack, GAME, cur, abi, inp), 'v-222222222222', 'on by default')
        self.assertEqual(self.java('samplecand', pack, GAME, cur, abi, inp, 'DM_SHADER_SAMPLE=300'), 'v-222222222222')
        self.assertEqual(self.java('samplecand', pack, GAME, cur, abi, inp, 'DM_SHADER_SAMPLE=0'), 'none')
        self.assertEqual(self.java('samplecand', pack, GAME, cur, abi, inp, 'DM_SHADER_SAMPLE=25\nDM_VK_LAYER=1'), 'v-222222222222')
        self.assertEqual(self.java('samplecand', pack, GAME, cur, abi, inp, 'DM_VK_LAYER=0'), 'none', 'no layer: nothing would verify what is played')
        self.assertEqual(self.java('samplecand', pack, GAME, cur, abi, 'bbbbbbbbbbbb'), 'none', 'other inputs')
        self.assertEqual(self.java('samplecand', pack, '0100000000001000', cur, abi, inp), 'none', 'another game\'s library')
        self.assertEqual((self.java('samplesize'), self.java('samplesize', 'DM_SHADER_SAMPLE=25'), self.java('samplesize', 'X=1;DM_SHADER_SAMPLE=0')), ('300', '25', '0'))
        self.assertEqual((self.java('samplefirst'), self.java('samplefirst', 'DM_SHADER_SAMPLE_FIRST=50'), self.java('samplesize', 'DM_SHADER_SAMPLE_FIRST=50'),
                          self.java('samplefirst', 'DM_SHADER_SAMPLE=25')), ('200', '50', '300', '200'))
        self.assertEqual(self.java('sampleresult', pack, cur), 'none')
        (pack / f'shaders/.sample-{cur}.json').write_text('{"accepted": false, "old": "222222222222", "version": "%s"}\n' % cur)
        self.assertEqual(self.java('sampleresult', pack, cur), 'declined 222222222222')
        self.assertEqual(self.java('samplecand', pack, GAME, cur, abi, inp, 'DM_SHADER_SAMPLE=300'), 'none', 'a library a sample declined is not asked about again')
        write_lib(pack / 'shaders/v-333333333333/dmsh_vk.lib', '333333333333', abi=abi, shaders=[('00000000000000aa', [spirv(20, 1)], b'')], inputs=inp)
        self.assertEqual(self.java('samplecand', pack, GAME, cur, abi, inp, 'DM_SHADER_SAMPLE=300'), 'v-333333333333', 'another older library is a new question')
        (pack / f'shaders/.sample-{cur}.json').write_text('{"accepted": true, "old": "333333333333"}\n')
        self.assertEqual(self.java('sampleresult', pack, cur), 'accepted 333333333333')
        write_lib(pack / f'shaders/v-{cur}/dmsh_vk.lib', cur, abi=abi, shaders=[], inputs=inp)
        self.assertEqual(self.java('samplecand', pack, GAME, cur, abi, inp), 'none', 'this version\'s library is there')

    def test_optional_update(self):
        """An older library makes the update optional only when the host plays it as it was made (this APK's own ABI, not an older ABI's), from the profile's own inputs, and
        the shader layer covers what it lacks (a Switch title, DM_VK_LAYER not 0 in the player's lines)"""
        pack = self.tmp / 'pack_optional'; abi = delta.abi_digest(); cur = '76b097613f15'; inp = '5dd843bed8d1'
        sh = [('00000000000000aa', [spirv(10, 1)], b'')]
        self.assertEqual(self.java('optional', pack, GAME, cur, abi, inp), 'none', 'no library at all: required')
        write_lib(pack / 'shaders/v-333333333333/dmsh_vk.lib', '333333333333', abi='0123456789ab', shaders=sh)   # another ABI
        self.assertEqual(self.java('optional', pack, GAME, cur, abi, inp), 'none', 'another ABI: required')
        write_lib(pack / 'shaders/v-111111111111/dmsh_vk.lib', '111111111111', abi=abi, shaders=sh, inputs='aaaaaaaaaaaa')
        self.assertEqual(self.java('optional', pack, GAME, cur, abi, inp), 'none', 'the same ABI from other shader tables: required')
        write_lib(pack / 'shaders/v-222222222222/dmsh_vk.lib', '222222222222', abi=abi, shaders=sh)
        os.utime(pack / 'shaders/v-222222222222/dmsh_vk.lib', (time.time() + 100, time.time() + 100))
        self.assertEqual(self.java('optional', pack, GAME, cur, abi, inp), 'v-222222222222', 'the same ABI and inputs: optional (the library the host takes)')
        self.assertEqual(self.java('optional', pack, GAME, cur, abi, inp, 'DM_FOO=1\nDM_VK_LAYER=1'), 'v-222222222222')
        self.assertEqual(self.java('optional', pack, GAME, cur, abi, inp, 'DM_FOO=1\nDM_VK_LAYER=0'), 'none', 'the player switched the layer off: required')
        self.assertEqual(self.java('optional', pack, GAME, cur, abi, inp, 'DM_VK_LAYER=00'), 'v-222222222222', 'only the value 0 switches it off')
        self.assertEqual(self.java('optional', pack, '0100000000001000', cur, abi, inp), 'none', 'another game\'s library')
        os.utime(pack / 'shaders/v-111111111111/dmsh_vk.lib', (time.time() + 200, time.time() + 200))
        self.assertEqual(self.java('optional', pack, GAME, cur, abi, inp), 'none', 'the host takes the newest library of its ABI: this one has other tables')
        self.assertEqual(self.java('optional', pack, GAME, cur, 'unknown', inp), 'none')
        self.assertEqual(self.java('optional', pack, GAME, cur, abi, 'bbbbbbbbbbbb'), 'none', 'the profile has other inputs than the library')

    def test_on_demand(self):
        """A pack with no library this app can play on starts anyway when the shader layer covers the game (the launcher's "Ready"): no library at
        all, or only one of an ABI the host cannot play; an older library the host plays, one from before the ABI field, this version's own library and a layer
        switched off keep their usual states"""
        pack = self.tmp / 'pack_ondemand'; abi = delta.abi_digest(); cur = '76b097613f15'
        sh = [('00000000000000aa', [spirv(10, 1)], b'')]
        self.assertEqual(self.java('ondemand', pack, GAME, cur, abi), 'true', 'no library at all')
        write_lib(pack / 'shaders/v-333333333333/dmsh_vk.lib', '333333333333', abi='0123456789ab', shaders=sh)   # another ABI
        self.assertEqual(self.java('ondemand', pack, GAME, cur, abi), 'true', 'only a library of an ABI the host cannot play')
        self.assertEqual(self.java('ondemand', pack, GAME, cur, abi, '0123456789ab'), 'false', 'that ABI is one the host follows: it plays on it')
        self.assertEqual(self.java('ondemand', pack, GAME, cur, abi, '-', 'DM_VK_LAYER=0'), 'false', 'layer switched off: Shaders needed')
        self.assertEqual(self.java('ondemand', pack, '0100000000001000', cur, abi), 'true', 'the layer covers a Maxwell title')
        write_lib(pack / 'shaders/v-444444444444/dmsh_vk.lib', '444444444444', abi='', shaders=sh)   # before the ABI field: the host plays it as a last resort
        self.assertEqual(self.java('ondemand', pack, GAME, cur, abi), 'false', 'a legacy library plays')
        shutil.rmtree(pack / 'shaders/v-444444444444')
        write_lib(pack / 'shaders/v-222222222222/dmsh_vk.lib', '222222222222', abi=abi, shaders=sh)
        self.assertEqual(self.java('ondemand', pack, GAME, cur, abi), 'false', 'an older library of this ABI plays (the optional update)')
        shutil.rmtree(pack / 'shaders/v-222222222222'); shutil.rmtree(pack / 'shaders/v-333333333333')
        write_lib(pack / f'shaders/v-{cur}/dmsh_vk.lib', cur, abi=abi, shaders=sh, inputs='aaaaaaaaaaaa')
        self.assertEqual(self.java('ondemand', pack, GAME, cur, abi), 'false', 'this version\'s library (even of other tables) is the one the host loads')

    def test_layer_covers(self):
        self.assertEqual(self.java('layer', GAME), 'true')
        self.assertEqual(self.java('layer', '0100000000010000'), 'true', 'the host captures Maxwell controls')
        self.assertEqual(self.java('layer', '0100000000010000', 'DM_VK_LAYER=0'), 'false')
        self.assertEqual(self.java('layer', '0200000000010000'), 'false')
        self.assertEqual(self.java('layer', '01'), 'false')
        self.assertEqual(self.java('layer', GAME, 'DM_VK_LAYER = 0'), 'false')
        self.assertEqual(self.java('layer', GAME, 'DM_VK_LAYER=0;DM_X=1'), 'false')
        self.assertEqual(self.java('layer', GAME, 'XDM_VK_LAYER=0'), 'true')

    def test_playable_older_abi(self):
        """A library of an older ABI the host also plays (vka_abi_compat.h DMSH_VK_ABI_COMPAT): taken only when the pack has none of the APK's own ABI, the newest of them;
        never another game's or the current version; an APK without the list (or with an empty one) does not take it"""
        pack = self.tmp / 'compat'; abi = delta.abi_digest(); cur = '76b097613f15'; old = '674db0a4ff79'; compat = f'{old} 0a0a0a0a0a0a'
        sh = [('00000000000000aa', [spirv(10, 1)], b'')]
        write_lib(pack / 'shaders/v-d64f157175fd/dmsh_vk.lib', 'd64f157175fd', abi=old, shaders=sh)
        write_lib(pack / 'shaders/v-999999999999/dmsh_vk.lib', '999999999999', game='0100000000001000', abi=old, shaders=sh)   # another game
        self.assertEqual(self.java('playable', pack, GAME, cur, abi, compat), 'v-d64f157175fd')
        self.assertEqual(self.java('playable', pack, GAME, cur, abi), 'none', 'without the list')
        self.assertEqual(self.java('playable', pack, GAME, cur, abi, ''), 'none', 'with an empty list (an APK whose table is for another ABI)')
        self.assertEqual(self.java('playable', pack, GAME, cur, abi, '0123456789ab'), 'none', 'another older ABI')
        self.assertEqual(self.java('playable', pack, GAME, 'd64f157175fd', abi, compat), 'none', 'never the current version')
        self.assertEqual(self.java('playable', pack, GAME, cur, 'unknown', compat), 'none', 'an APK built without the ABI plays its own version only')
        os.utime(pack / 'shaders/v-d64f157175fd/dmsh_vk.lib', (time.time() - 200, time.time() - 200))
        write_lib(pack / 'shaders/v-114c794bab3e/dmsh_vk.lib', '114c794bab3e', abi=old, shaders=sh)
        self.assertEqual(self.java('playable', pack, GAME, cur, abi, compat), 'v-114c794bab3e', 'the newest of the older ABI')
        os.utime(pack / 'shaders/v-114c794bab3e/dmsh_vk.lib', (time.time() - 100, time.time() - 100))
        write_lib(pack / 'shaders/v-111111111111/dmsh_vk.lib', '111111111111', abi=abi, shaders=sh)
        os.utime(pack / 'shaders/v-111111111111/dmsh_vk.lib', (time.time() - 300, time.time() - 300))
        self.assertEqual(self.java('playable', pack, GAME, cur, abi, compat), 'v-111111111111', 'one of the APK\'s own ABI first, even when older')
        self.assertEqual(self.java('legacy', pack, GAME, cur), 'none', 'a library of an older ABI is no legacy one')

    def test_restamp(self):
        pack = self.tmp / 'rs'; cur = '6607c8d19abc'; abi = '01b52a48538b'
        sh = [('00000000000000aa', [spirv(10, 1)], b''), ('00000000000000bb', [spirv(40, 2)], b'x' * 33)]
        old = pack / 'shaders/v-66d1dd2cd5ff'; write_lib(old / 'dmsh_vk.lib', '66d1dd2cd5ff', shaders=sh); (old / 'inputs.tsv').write_text('game\t040074A01BF12000\ninputs\t5dd843bed8d1\n')
        mac = self.tmp / 'mac.lib'; write_lib(mac, cur, abi=abi, shaders=sh)
        o, n = delta.sha256_file(old / 'dmsh_vk.lib'), delta.sha256_file(mac)
        self.assertEqual(self.java('restamp', pack, GAME, cur, abi, f'66d1dd2cd5ff:{o}:{"0" * 64}'), 'none', 'a copy that is not the Mac library is never taken')
        self.assertFalse((pack / f'shaders/v-{cur}').exists() or (pack / f'shaders/.restamp-{cur}').exists(), 'and leaves nothing behind')
        self.assertEqual(self.java('restamp', pack, GAME, cur, abi, f'66d1dd2cd5ff:{"0" * 64}:{n}'), 'none', 'an older library that is not the one compared')
        self.assertEqual(self.java('restamp', pack, '0100000000001000', cur, abi, f'66d1dd2cd5ff:{o}:{n}'), 'none', 'another game')
        self.assertEqual(self.java('restamp', pack, GAME, cur, abi, f'111111111111:{o}:{n};66d1dd2cd5ff:{o}:{n}'), '66d1dd2cd5ff')
        new = pack / f'shaders/v-{cur}'
        self.assertEqual((new / 'dmsh_vk.lib').read_bytes(), mac.read_bytes(), 'the Mac library byte for byte')
        self.assertEqual((new / 'inputs.tsv').read_text(), (old / 'inputs.tsv').read_text())
        self.assertTrue((old / 'dmsh_vk.lib').is_file(), 'the older library stays')
        self.assertEqual(self.java('restamp', pack, GAME, cur, abi, f'66d1dd2cd5ff:{o}:{n}'), 'none', 'once only: this version has its library')
        self.assertEqual(self.java('restamp', pack, GAME, cur, abi, ''), 'none')

    def test_known_transition(self):
        """A library of a VK chain the table knows for this chain is MOVED in as this version's (one rename, the header's version, abi and chain rewritten in place, the
        marker last, an accepted result file; no copy, the older folder is gone); another chain, or a pack with this version's library, changes nothing"""
        pack = self.tmp / 'kn'; cur = '19662e4c4a25'; abi = '4fbeb79f5ab7'; chain = 'c87c663335cf'
        sh = [('00000000000000aa', [spirv(10, 1)], b''), ('00000000000000bb', [spirv(40, 2)], b'x' * 33)]
        old = pack / 'shaders/v-65883461079b'; write_lib(old / 'dmsh_vk.lib', '65883461079b', abi='228b73bd10f6', shaders=sh); (old / 'inputs.tsv').write_text('game\t040074A01BF12000\ninputs\t5dd843bed8d1\n')
        body = (old / 'dmsh_vk.lib').read_bytes()[128:]
        self.assertEqual((self.java('knownis', '65883461079b', '65883461079b'), self.java('knownis', 'aaaaaaaaaaaa 65883461079b', '65883461079b'), self.java('knownis', '', '65883461079b'),
                          self.java('knownis', '65883461079b', '111111111111')), ('true', 'true', 'false', 'false'))
        self.assertEqual(self.java('known', pack, old / 'dmsh_vk.lib', cur, abi, chain, '111111111111'), 'none', 'not a known chain')
        self.assertTrue((old / 'dmsh_vk.lib').is_file()); self.assertFalse((pack / f'shaders/v-{cur}').exists() or (pack / f'shaders/.known-{cur}').exists())
        self.assertEqual(self.java('known', pack, old / 'dmsh_vk.lib', cur, abi, chain, '65883461079b'), '65883461079b')
        new = pack / f'shaders/v-{cur}'
        self.assertFalse(old.exists(), 'moved: no second copy'); self.assertFalse((pack / f'shaders/.known-{cur}').exists() or (new / 'known-move.txt').exists())
        L = delta.Library(str(new / 'dmsh_vk.lib'))
        self.assertEqual((L.version, L.abi, L.chain, L.game), (cur, abi, chain, GAME)); L.close()
        self.assertEqual((new / 'dmsh_vk.lib').read_bytes()[128:], body, 'every byte after the header is the older library\'s')
        self.assertIn('5dd843bed8d1', (new / 'inputs.tsv').read_text())
        m = json.loads((new / 'sampled-keep.json').read_text())
        self.assertEqual((m['kind'], m['old'], m['from_chain'], m['version'], m['sample'], m['date']), ('known-transition', '65883461079b', '65883461079b', cur, 0, '2026-11-16'))
        r = json.loads((pack / f'shaders/.sample-{cur}.json').read_text()); self.assertTrue(r['accepted']); self.assertEqual(r['old'], '65883461079b')
        self.assertEqual(self.java('sampleresult', pack, cur), 'accepted 65883461079b')

    # Job.java's apk(), apkChanged(), keptLibrarySettles() and settleKeptChain() run as written, over ShaderLibs and a minimal stand-in for org.json and BuildConfig
    JOB_FIXTURE = r'''
package dev.nxnative.android;
import java.io.File;
import java.util.HashMap;
class JSONException extends Exception { private static final long serialVersionUID = 1; }
class JSONObject {
    final HashMap<String, Object> m = new HashMap<>();
    JSONObject put(String k, Object v) throws JSONException { m.put(k, v); return this; }
    JSONObject optJSONObject(String k) { Object v = m.get(k); return v instanceof JSONObject ? (JSONObject) v : null; }
    String optString(String k) { Object v = m.get(k); return v == null ? "" : v.toString(); }
    boolean optBoolean(String k) { return Boolean.TRUE.equals(m.get(k)); }
}
class BuildConfig { static String NX_PACK_ENGINE = "real", NX_DMSH_CHAIN = "c87c663335cf", NX_DMSH_VK_CHAIN = "a0229957fa6d", NX_XLATE_SOURCE = "x1"; static int VERSION_CODE = 45; }
public class JobKeptFixture {
    static final String[] STEPS = {"identify", "rewrite", "split", "shaders", "pack"};
    static final int SHADERS = 3;
    JSONObject o = new JSONObject(); File pack; String[] st = {"done", "done", "done", "done", "done"}; long created; boolean published;
    boolean codeOnly() { return o.optBoolean("code_only"); }
    int next() { for (int i = 0; i < st.length; i++) if (!st[i].equals("done")) return i; return -1; }
    void stepState(String s, String v) { st[java.util.Arrays.asList(STEPS).indexOf(s)] = v; }
    long created() { return created; }
    boolean publishedPack() { return published; }
    File pack() { return pack; }
    String titleId() { return "040074A01BF12000"; }
METHODS
    public static void main(String[] a) throws Exception {
        JobKeptFixture j = new JobKeptFixture(); j.pack = new File(a[0]);
        j.o.put("apk", apk().put("dmsh_vk_chain", a[1]).put("dmsh_chain", a[2]));
        for (int i = Integer.parseInt(a[3]); i >= 0 && i < STEPS.length; i++) j.st[i] = "pending";
        if (a.length > 4) {   // a job reset for the chain: created at a[4], its pack complete as Play judges it when a[5] is 1
            j.created = Long.parseLong(a[4]); j.published = a[5].equals("1");
            boolean ends = j.keptLibraryEndsReset();
            if (ends) j.endWithKeptLibrary();
            System.out.println(ends + " " + j.next());
            return;
        }
        boolean before = j.apkChanged(); String old = j.settleKeptChain();
        System.out.println(before + " " + old + " " + j.apkChanged() + " " + (j.o.optString("kept_from").isEmpty() ? "-" : j.o.optString("kept_from")));
    }
}
'''

    def test_kept_library_settles_the_job(self):
        """A finished Prepare job made under an older Vulkan chain, in a pack whose library a known transition kept for this chain, is settled by that library (it records this
        APK and no longer counts as changed, so PackService does not translate its shaders again); without the kept marker, with the result declined, with DMSH_CHAIN moved
        too, or with steps still to run, it still counts as changed. A job an earlier APK already reset for the chain ends from its complete pack (Job.keptLibraryEndsReset),
        never with no complete pack, a full build started after the keep, another DMSH_CHAIN or no kept marker"""
        job = (REPO / 'android/app/src/ondevice/java/dev/nxnative/android/Job.java').read_text()
        methods = job[job.index("    /** What this APK's outputs depend on"):job.index("    /** Starts the chain's steps over")]
        service = (REPO / 'android/app/src/ondevice/java/dev/nxnative/android/PackService.java').read_text()
        start = service[service.index('    @Override public int onStartCommand'):service.index('    private int restartMode()')]
        self.assertLess(start.index('settleKept(j)'), start.index('boolean go ='), 'settled before go, the GPU recheck and work() look at apkChanged')
        self.assertIn('j.settleKeptChain()', service)
        cls = self.tmp / 'jobkept'
        src = cls / 'JobKeptFixture.java'; cls.mkdir(exist_ok=True)
        src.write_text(self.JOB_FIXTURE.replace('METHODS', methods))
        r = subprocess.run(['javac', '-Xlint:all', '-Werror', '-cp', str(self.tmp / 'classes'), '-d', str(cls), str(src)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        def run(pack, vk='5059bb97119b', chain='c87c663335cf', nxt=-1, *reset):
            r = subprocess.run(['java', '-cp', f'{self.tmp / "classes"}{os.pathsep}{cls}', 'dev.nxnative.android.JobKeptFixture', str(pack), vk, chain, str(nxt), *map(str, reset)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            return r.stdout.strip()
        cur, abi, chain = 'a0229957fa6d', '4fbeb79f5ab7', 'c87c663335cf'
        sh = [('00000000000000aa', [spirv(10, 1)], b'')]
        pack = self.tmp / 'kept-job'
        write_lib(pack / 'shaders/v-5059bb97119b/dmsh_vk.lib', '5059bb97119b', abi=abi, shaders=sh)
        self.assertEqual(run(pack), 'true null true -', 'no library of this version: translate')
        self.assertEqual(self.java('known', pack, pack / 'shaders/v-5059bb97119b/dmsh_vk.lib', cur, abi, chain, '5059bb97119b'), '5059bb97119b')
        self.assertEqual(run(pack), 'true 5059bb97119b false 5059bb97119b', 'the kept library settles the shader step')
        self.assertEqual(run(pack, vk=cur), 'false null false -', 'a job of this chain is not touched')
        self.assertEqual(run(pack, chain='111111111111'), 'true null true -', 'DMSH_CHAIN moved too: not settled')
        self.assertEqual(run(pack, nxt=3), 'true null true -', 'a job still in its steps: not settled')
        # a job an earlier APK already reset for the chain (apk this APK's, split on pending), created before the keep: ended from its complete pack, nothing translated
        kept_at = int((pack / f'shaders/v-{cur}/sampled-keep.json').stat().st_mtime * 1000)
        self.assertEqual(run(pack, cur, chain, 2, kept_at - 60000, 1), 'true -1', 'reset job, complete pack, kept library: the remaining steps are done')
        self.assertEqual(run(pack, cur, chain, 3, kept_at - 60000, 1), 'true -1', 'stopped in its shader step: the same')
        self.assertEqual(run(pack, cur, chain, 2, kept_at - 60000, 0), 'false 2', 'no complete pack (a first Prepare): translate')
        self.assertEqual(run(pack, cur, chain, 2, kept_at + 60000, 1), 'false 2', 'a full build started after the keep: translate')
        self.assertEqual(run(pack, cur, chain, 1, kept_at - 60000, 1), 'false 1', 'its rewrite still to run: not this case')
        self.assertEqual(run(pack, cur, '111111111111', 2, kept_at - 60000, 1), 'false 2', 'the job is of another DMSH_CHAIN: translate')
        self.assertIn('j.keptLibraryEndsReset()', service)
        result = pack / f'shaders/.sample-{cur}.json'
        result.write_text(result.read_text().replace('"accepted": true', '"accepted": false'))
        self.assertEqual(run(pack), 'true null true -', 'this version\'s sample declined: translate')
        result.write_text(result.read_text().replace('"accepted": false', '"accepted": true'))
        (pack / f'shaders/v-{cur}/sampled-keep.json').unlink()
        self.assertEqual(run(pack), 'true null true -', 'no kept marker: translate')
        self.assertEqual(run(pack, cur, chain, 2, kept_at - 60000, 1), 'false 2', 'no kept marker: a reset job translates')

    def test_known_transition_crash_recovery(self):
        """A move a crash left in shaders/.known-<V>/ (after the first rename, the header half rewritten or not) is finished at the next start; when the pack has a library of
        this version meanwhile, the older one is put back with its header as it was"""
        cur = '19662e4c4a25'; abi = '4fbeb79f5ab7'; chain = 'c87c663335cf'
        sh = [('00000000000000aa', [spirv(10, 1)], b'')]
        for case in ('finish', 'back'):
            pack = self.tmp / f'knr_{case}'; mid = pack / f'shaders/.known-{cur}'
            write_lib(mid / 'dmsh_vk.lib', '65883461079b', abi='228b73bd10f6', shaders=sh)
            L = delta.Library(str(mid / 'dmsh_vk.lib')); oc = L.chain; L.close()
            (mid / 'known-move.txt').write_text(f'65883461079b\t65883461079b\t228b73bd10f6\t{oc}\t{cur}\t{abi}\t{chain}\n')
            if case == 'back': write_lib(pack / f'shaders/v-{cur}/dmsh_vk.lib', cur, abi=abi, shaders=sh)
            self.assertEqual(self.java('knownrecover', pack, cur), 'true' if case == 'finish' else 'false')
            self.assertFalse(mid.exists(), case)
            if case == 'finish':
                L = delta.Library(str(pack / f'shaders/v-{cur}/dmsh_vk.lib')); self.assertEqual((L.version, L.abi, L.chain), (cur, abi, chain)); L.close()
                self.assertTrue((pack / f'shaders/v-{cur}/sampled-keep.json').is_file())
            else:
                L = delta.Library(str(pack / 'shaders/v-65883461079b/dmsh_vk.lib')); self.assertEqual((L.version, L.abi, L.chain), ('65883461079b', '228b73bd10f6', oc)); L.close()
                self.assertFalse((pack / 'shaders/v-65883461079b/sampled-keep.json').exists() or (pack / 'shaders/v-65883461079b/known-move.txt').exists())
        self.assertEqual(self.java('knownrecover', self.tmp / 'nothing', cur), 'false')

    def test_selection(self):
        """A profile's shader_seen.tsv: its keys that the map has, sorted, each once (the Mac's selected build: grep the keys, comm with the map's column 4)"""
        d = self.tmp / 'sel'; d.mkdir(exist_ok=True)
        (d / 'shader_map.tsv').write_text('# kind: evidence\npackage\tindex\tstage\tdm_ctl_sha16\tsource\n'
                                          'vs_0.bin\t0\tvs\t00000000000000bb\tx\nps_0.bin\t0\tps\t00000000000000aa\tx\ncs_0.bin\t0\tcs\t00000000000000cc\tx\n')
        self.assertEqual(self.java('selection', d), 'none', 'no shader_seen.tsv: the whole map')
        (d / 'shader_seen.tsv').write_text('# a comment 00000000000000cc\nkey\tstage\n00000000000000bb\tvertex\n00000000000000aa\tpixel\n00000000000000dd\tpixel\n00000000000000bb\tvertex\n')
        self.assertEqual(self.java('selection', d), '00000000000000aa,00000000000000bb', 'only keys of the map, sorted, once')

    def test_mac_pack_builds_the_phones_selection(self):
        """scripts/pack_android.py builds the keys the phone builds (issue 178: it built Pokopia's whole map, 131,426 shaders, where its manifest and the phone hold
        the selected set, so a new version translated every other shader from scratch): pack_android.selected_keys is ShaderLibs.selection, on a fixture and on
        every profile with a shader_seen.tsv"""
        sys.path.insert(0, str(REPO / 'scripts'))
        import pack_android
        d = self.tmp / 'sel_mac'; d.mkdir(exist_ok=True)
        (d / 'shader_map.tsv').write_text('# kind: evidence\npackage\tindex\tstage\tdm_ctl_sha16\tsource\n'
                                          'vs_0.bin\t0\tvs\t00000000000000bb\tx\nps_0.bin\t0\tps\t00000000000000aa\tx\n')
        self.assertIsNone(pack_android.selected_keys(d), 'no shader_seen.tsv: the whole map')
        (d / 'shader_seen.tsv').write_text('key\tstage\n00000000000000bb\tvertex\n00000000000000dd\tpixel\n')
        self.assertEqual(','.join(pack_android.selected_keys(d)), self.java('selection', d))
        seen = sorted(p.parent for p in (REPO / 'dm/games').glob('*/shader_seen.tsv') if (p.parent / 'shader_map.tsv').is_file())
        self.assertTrue(seen, 'Pokopia (0400A3A01EE4C000) has a selected set')
        for p in seen:
            with self.subTest(profile=p.name):
                self.assertEqual(','.join(pack_android.selected_keys(p)), self.java('selection', p))

    def test_windows_wrapper_reads_a_keys_file(self):
        """vk_android_win.py "@<file>": the keys of the file, one a line (pack_android.py passes a selected set so on Windows); other arguments as they are"""
        sys.path.insert(0, str(REPO / 'dm/gfx/tools'))
        import vk_android_win
        f = self.tmp / 'keys.txt'; f.write_text('00000000000000aa\n\n00000000000000bb\n')
        self.assertEqual(vk_android_win.expand_args(['--target', 'vulkan', 'pkg', 'out', '@' + str(f)]),
                         ['--target', 'vulkan', 'pkg', 'out', '00000000000000aa', '00000000000000bb'])

    def test_absent_optional(self):
        """A split that lacks only keys of the profile's shader_optional.tsv is the profile's (PackService splitMatchesProfile), and the shaders step leaves those out;
        a missing key that is not optional, a key the profile lacks, or no shader_optional.tsv is not"""
        d = self.tmp / 'opt'; d.mkdir(exist_ok=True)
        head = '# kind: evidence\npackage\tindex\tstage\tdm_ctl_sha16\tsource\n'
        rows = lambda *ks: head + ''.join(f'cs_0.bin\t{i}\tcompute\t{k}\tsrc\n' for i, k in enumerate(ks))
        (d / 'shader_map.tsv').write_text(rows('00000000000000aa', '00000000000000bb', '00000000000000cc'))
        split = self.tmp / 'split_map.tsv'
        split.write_text(rows('00000000000000aa', '00000000000000bb'))
        self.assertEqual(self.java('absent', d, split), 'none', 'no shader_optional.tsv')
        (d / 'shader_optional.tsv').write_text('# keys\n00000000000000cc\t1.8.0 as version 0 only\n')
        self.assertEqual(self.java('absent', d, split), '00000000000000cc')
        split.write_text(rows('00000000000000aa'))
        self.assertEqual(self.java('absent', d, split), 'none', 'bb is not optional')
        split.write_text(rows('00000000000000aa', '00000000000000bb', '00000000000000dd'))
        self.assertEqual(self.java('absent', d, split), 'none', 'a key the profile does not have')
        split.write_text(rows('00000000000000aa', '00000000000000bb', '00000000000000cc'))
        self.assertEqual(self.java('absent', d, split), 'none', 'nothing lacking: the row comparison decides')

    def test_same_map(self):
        """PackService splitMatchesProfile compares the split's shader_map.tsv with the profile's row by row without the comment lines: the split tool's header
        prose changed ("no PC shader pairing supplied"), and profiles split before carry the older line, so a correct dump must still match them"""
        d = self.tmp / 'same'; d.mkdir(exist_ok=True)
        body = 'package\tindex\tstage\tdm_ctl_sha16\tsource\ncs_0.bin\t0\tcompute\t00000000000000aa\tsrc\ncs_0.bin\t1\tcompute\t00000000000000bb\tsrc\n'
        want, have = d / 'profile_map.tsv', d / 'split_map.tsv'
        want.write_text('# kind: evidence\n# column 5 records where each key first appears\n' + body)
        have.write_text('# kind: evidence\n# column 5 records where each key first appears; no PC shader pairing supplied\n' + body)
        self.assertEqual(self.java('same', want, have), 'true', 'only the header prose differs')
        have.write_text(body.replace('00000000000000bb', '00000000000000cc'))
        self.assertEqual(self.java('same', want, have), 'false', 'another key')
        have.write_text(body + 'cs_0.bin\t2\tcompute\t00000000000000dd\tsrc\n')
        self.assertEqual(self.java('same', want, have), 'false', 'an extra row')
        have.write_text(''.join(reversed(body.splitlines(keepends=True))))
        self.assertEqual(self.java('same', want, have), 'false', 'another order')
        for p in sorted((REPO / 'dm/games').glob('*/shader_map.tsv')):
            with self.subTest(profile=p.parent.name):
                self.assertEqual(self.java('same', p, p), 'true')

    def test_other_versions_shaders(self):   # tables that are the union of two versions (shader_versions), a dump of one: the other version's tagged rows may be lacking
        d = self.tmp / 'union'; d.mkdir(exist_ok=True)
        head = '# kind: evidence\npackage\tindex\tstage\tdm_ctl_sha16\tsource\n'
        A, B, C, D = ('00000000000000' + k for k in ('aa', 'bb', 'cc', 'dd'))
        srcs = {A: '/Common/a.ptcl#BNSH@0x1000#var0', B: 'main#BNSH@0x12#var0', C: '/v200/Common/a.ptcl#BNSH@0x7e3000#var113', D: 'main@v200#BNSH@0x12#var0'}
        rows = lambda *ks: head + ''.join(f'cs_0.bin\t{i}\tcompute\t{k}\t{srcs.get(k, "src")}\n' for i, k in enumerate(ks))
        (d / 'shader_map.tsv').write_text(rows(A, B, C, D))
        (d / 'game.tsv').write_text('# a profile\ntitle_id\t0100000000000000\nshader_versions\tv100 v200\n')
        split = self.tmp / 'union_split.tsv'
        split.write_text(rows(A, B))
        line = '2 of 4 shaders in this app\'s table belong to other versions of the game (v200): not needed for v100'
        self.assertEqual(self.java('versions', d, split, 100), f'{C},{D} | v200 | {C},{D} | {line}', 'a dump of the first version lacks the second\'s own: no failure')
        self.assertEqual(self.java('absent', d, split), 'none', 'without the dump\'s version nothing is optional')
        self.assertEqual(self.java('versions', d, split, 300), 'none |  |  | none', 'a version the tables were not made from: as before')
        split.write_text(rows(A, C))
        self.assertEqual(self.java('versions', d, split, 100), f'none | v200 | {C},{D} | none', 'an untagged shader missing too: not explained by the versions, as before')
        self.assertEqual(self.java('versions', d, split, 200), 'none | v100 |  | none', 'the tags do not say what a later version dropped: as before')
        split.write_text(rows(A, B, C, D))
        self.assertEqual(self.java('versions', d, split, 100), f'none | v200 | {C},{D} | none', 'nothing lacking: the byte comparison decides, all keys required')
        split.write_text(rows(A, B, C))
        self.assertEqual(self.java('versions', d, split, 100), f'{D} | v200 | {C},{D} | 1 of 4 shaders in this app\'s table belong to other versions of the game (v200): not needed for v100')
        (d / 'shader_optional.tsv').write_text(B + '\tv100 only\n')   # what the tags cannot say, said by the profile (Super Mario Bros. Wonder, Mario Kart 8 Deluxe)
        split.write_text(rows(A, C, D))
        self.assertEqual(self.java('versions', d, split, 200), f'{B} | v100 |  | none')
        (d / 'shader_optional.tsv').unlink()
        (d / 'game.tsv').write_text('shader_versions\tv100\n')   # one version: every shader of the map is needed
        split.write_text(rows(A, B))
        self.assertEqual(self.java('versions', d, split, 100), 'none |  |  | none')
        (d / 'game.tsv').write_text('shader_versions\tv100 v2000\n')   # v200 is not v2000
        self.assertEqual(self.java('versions', d, split, 100), 'none | v2000 |  | none')

    def test_selection_of_profiles(self):
        """Every profile with a selected set: the Java selection is what the Mac's selected build passes (shader_seen.tsv keys in shader_map.tsv)"""
        for seen in sorted((REPO / 'dm/games').glob('*/shader_seen.tsv')):
            mp = seen.parent / 'shader_map.tsv'
            keys = {c[3] for c in (l.rstrip('\n').split('\t') for l in mp.read_text().splitlines()) if len(c) > 3 and not c[0].startswith('#') and c[0] != 'package'}
            want = sorted({l[:16] for l in seen.read_text().splitlines() if re.match(r'[0-9a-f]{16}', l)} & keys)
            self.assertEqual(self.java('selection', seen.parent), ','.join(want), seen.parent.name)
            self.assertEqual(delta.selection(seen.read_text(), keys), want, 'vk_android_delta.py selection, which --publish-delta checks a manifest against')

    def test_translate_and_minutes(self):
        self.assertEqual(self.java('translate', '66d1dd2cd5ff=2322,b430e271aa8a=5000', 'b430e271aa8a,66d1dd2cd5ff'), '2322')
        self.assertEqual(self.java('translate', '66d1dd2cd5ff=2322', 'b430e271aa8a'), '-1')
        self.assertEqual(self.java('translate', '', '66d1dd2cd5ff'), '-1')
        self.assertEqual(self.java('translate', '66d1dd2cd5ff=0', '66d1dd2cd5ff'), '0')
        lo, hi, text = self.java('minutes', 22852).split(' ', 2)
        self.assertTrue(18 <= int(lo) <= 25 and 32 <= int(hi) <= 42, (lo, hi))   # the full step's 20-35 minutes (android/ONDEVICE.md)
        lo2, hi2, _ = self.java('minutes', 2322).split(' ', 2)
        self.assertTrue(int(lo2) < int(lo) and int(hi2) < int(hi) and int(lo2) >= 5)
        self.assertRegex(text, r'^about \d+-\d+ minutes$')
        # A whole Prepare: the rewrite and the shaders step, by the game's shader count (DKB 22,852 within the 30-45 minutes measured and estimated, MKW 11,604 less)
        dkb = [int(x) for x in re.fullmatch(r'about (\d+)-(\d+) minutes', self.java('job', 22852)).groups()]
        mkw = [int(x) for x in re.fullmatch(r'about (\d+)-(\d+) minutes', self.java('job', 11604)).groups()]
        self.assertTrue(dkb[0] >= int(lo) and 40 <= dkb[1] <= 50 and mkw[0] < dkb[0] and mkw[1] < dkb[1], (dkb, mkw))


class RequireAll(unittest.TestCase):
    """DMSH_VK_REQUIRE_ALL (the phone's shaders step) needs every shader the Mac's full build of the same version holds: a shader the profile's manifest has as "-"
    did not build there either and does not fail the step (Mario Kart World 1.8.0: 11,603 of 11,604 by design); without a manifest of this version every shader must build"""
    M = {'hashes': {'00000000000000aa': '0123456789abcdef', '00000000000000bb': '-'}}

    def test_not_built_there(self):
        self.assertEqual(delta.not_built_there(self.M, ['00000000000000bb']), {'00000000000000bb'})
        self.assertEqual(delta.not_built_there(self.M, ['00000000000000aa', '00000000000000bb', '00000000000000cc']), {'00000000000000bb'},
                         'a shader the Mac built, or one the manifest lacks, still fails the step')
        self.assertEqual(delta.not_built_there(None, ['00000000000000bb']), set(), 'no manifest of this version: every shader must build')

    def test_manifest_of_a_game_with_unbuilt_shaders_is_of_the_current_chain(self):
        """Mario Kart World's compute 078997bf631992c5 does not build (Ampere 0x481). A manifest of an older version excuses nothing (load_manifest: not of this version), so
        the phone's step stopped at 96 % with "1 of 11603 shaders did not build" once the chain moved (0.3.25, Forgejo #339). A game whose manifest has a "-" row needs one
        of the current chain; it may hold nothing but those rows (the entries a phone can reuse need a full Mac build)"""
        chain = re.search(r'DMSH_VK_CHAIN "([0-9a-f]{12})"', (REPO / 'dm/gfx/nvn/dmsh_chain_vk.h').read_text()).group(1)
        for f in sorted((REPO / 'dm/games').glob('*/vk_delta.tsv')):
            m = delta.parse_manifest(f.read_text())
            if '-' in m['hashes'].values():
                self.assertEqual(m['version'], chain, f'{f.parent.name}: has shaders that do not build, so its manifest must be of DMSH_VK_CHAIN {chain} (a build of '
                                 'this tree excuses them only then): publish it (vk_android_build.py --publish-delta), or write the "-" rows alone')

    def test_entry_as_manifest(self):
        self.assertTrue(delta.entry_as_manifest('-', None), 'not built here, not built on the Mac: as the manifest has it')
        self.assertTrue(delta.entry_as_manifest(None, None))
        self.assertTrue(delta.entry_as_manifest('0123456789abcdef', '0123456789abcdef'))
        self.assertFalse(delta.entry_as_manifest('-', '0123456789abcdef'), 'built here, not on the Mac: a difference')
        self.assertFalse(delta.entry_as_manifest('0123456789abcdef', None), 'built on the Mac, not here')
        self.assertFalse(delta.entry_as_manifest('0123456789abcdef', 'fedcba9876543210'))

    def test_build_uses_them(self):
        src = (REPO / 'dm/gfx/tools/vk_android_build.py').read_text()
        self.assertIn('delta.not_built_there(_excuse,', src, 'REQUIRE_ALL takes the manifest\'s "-" shaders out of the failures')
        self.assertIn("_excuse = MANIFEST or load_manifest()[0]", src, 'a key list\'s build takes them from the manifest too')
        self.assertIn("MANIFEST, _why = (None, 'DMSH_VK_RAW') if RAW else load_manifest()", src, 'a key list uses the manifest (no "a key list" exception)')
        self.assertIn('delta.check(MANIFEST, keys, _hashes)', src)
        self.assertIn('delta.reuse_candidates(MANIFEST, keys, heads)', src)
        req = next(l for l in src.splitlines() if "os.environ.get('DMSH_VK_REQUIRE_ALL') == '1'" in l and l.startswith('if '))
        self.assertNotIn('want', req, 'REQUIRE_ALL holds for a key list (a selected set) too: Pokopia\'s card said Ready with 3,384 failed shaders')
        self.assertIn('if not entry_as_manifest(', (REPO / 'dm/gfx/tools/vk_android_delta.py').read_text(), 'the delta check takes a "-" shader not built as the manifest has it')

    def test_mkw_manifest(self):
        """Mario Kart World's manifest: its one shader that builds nowhere is "-", so a phone build of that version is complete without it"""
        m = delta.parse_manifest((REPO / 'dm/games/0400C3F00006E000/vk_delta.tsv').read_text())
        self.assertEqual(sorted(k for k, h in m['hashes'].items() if h == '-'), ['078997bf631992c5'])


if __name__ == '__main__':
    unittest.main()
