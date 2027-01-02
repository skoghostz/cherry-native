#!/usr/bin/env python3
# Unreal Engine game files for the shader tools: pak files (version 11, UE 4.26 and later; Octopath Traveler 0 is UE5), shader code archives (.ushaderbytecode version 2) and the job files the Mac host decodes Oodle with
# (DM_OODLE_JOB, dm/host/hle_oodle.c). Octopath Traveler 0 keeps everything in one pak, Octopath_Traveler0/Content/Paks/pakchunk0-Switch.pak (1.5 GB, 159,757 files): its index is AES-256 encrypted,
# its files are stored or Oodle-compressed in blocks. Its two shader code archives are stored, but every shader inside is Oodle-compressed (Mermaid, block header 8C 0A), which no decoder in this
# repository can undo, so the game's own OodleLZ_Decompress decodes them in the Mac host (the NSP script's decode_ue_shaders, for any game with Unreal paks).
# Unreal Engine 4.27 (DRAGON QUEST VII Reimagined) keeps its packages in IoStore containers (.utoc / .ucas) and the rest in pakchunk0-Switch.pak (3,972 files, index not encrypted), among them
#   two stored shader code archives (ShaderArchive-Global-SF_GLSL_SWITCH, 1,764 shaders, and ShaderArchive-DOLL_Chunk0-SF_GLSL_SWITCH, 63,185): every shader in them is an LZ4 block, the
#   engine's default shader compression since 4.26, decoded here (lz4_shaders) without the host.
# Unreal Engine 5.6 (FINAL FANTASY RESONANCE) has no shader code archive in its pak (FFRS-Switch.pak holds configs only): the cooker converted both libraries into its IoStore container
#   (FFRS-Switch.utoc / .ucas, Oodle in 64 KB blocks, not encrypted) as one ShaderCodeLibrary chunk each (the tables) and one ShaderCode chunk per group of shaders, every group Oodle-compressed
#   on its own (Toc, io_archive). Both layers need the game's decoder, which runs in the Mac host's tool mode (OodleHost); the libraries come out as version 2 archives with every shader decoded.
# The AES key is in main (Unreal embeds it): the 32-byte window of main's read-only or data segment that decrypts the index start to its mount point ("../../../"; Octopath Traveler 0: one window of
#   116,287 tried), or, where clang split the key into two 16-byte literals, the pair main's code loads and stores together (code_keys; DRAGON QUEST III HD-2D Remake). It is only kept in
#   memory, never printed or written.
# Pak footer (version 11, the last 0xdd bytes): encryption key GUID (16), encrypted index flag (u8), magic 0x5A6F12E1, version (u32), index offset (u64), index size (u64), index SHA-1 (20),
#   5 compression method names (32 bytes each).
# Index: mount point (FString), entry count (i32), path hash seed (u64), path hash index (i32 flag, then u64 offset, u64 size, SHA-1), full directory index (the same, encrypted like the index),
#   encoded entries (i32 size + bytes), the count of unencoded entries (0 here). Directory index: i32 count, then per directory its name (FString) and its files (i32 count, then name + i32 offset into
#   the encoded entries). FString: i32 length with the NUL, UTF-8; a negative length is UTF-16.
# Encoded entry: u32 bits (0-5 compression block size >> 11, 0x3f = a u32 follows; 6-21 block count; 22 encrypted; 23-28 compression method, 1-based; 29 stored size fits 32 bits; 30 raw size fits
#   32 bits; 31 offset fits 32 bits), then offset, raw size, stored size (compressed entries only) and, for several blocks or an encrypted one, each block's u32 stored size. The data starts after
#   the FPakEntry the pak repeats in front of it (53 bytes, + 4 + 16 per block when compressed); blocks follow each other, 16-aligned when encrypted.
# Version 8 paks (UE 4.22 to 4.25: DRAGON BALL Z: KAKAROT, pakchunk0-Switch.pak 4.5 GB / 126,978 files and pakchunk1-Switch.pak 1.9 GB / 41,080 files, index not encrypted,
#   Zlib blocks) read like version 4 below, except that the footer is version 11's and an FPakEntry's compression method is an index (from 1) into its names.
# Older paks (version 4, UE 4.18: DRAGON QUEST XI S, pakchunk0-Switch.pak 6.6 GB / 264,844 files and pakchunk1-Switch.pak 7.2 GB / 147,824 files, the update's *_0_P.pak beside them) keep the
#   legacy layout. Footer (the last 0x2d bytes): encrypted index flag (u8), magic, version, index offset, index size, SHA-1. Index: mount point, entry count, then per file its name (relative to the
#   mount point) and its FPakEntry: offset, stored size, raw size (i64 each), compression flags (i32), SHA-1 (20), for a compressed file the block count (i32) and each block's start and end
#   (i64, from the file start before version 5, from the entry after), the encrypted flag (u8) and the compression block size (u32). The FPakEntry is repeated in front of the data.
#   The compression flags are no names: 1 zlib, 2 gzip, 4 custom; DRAGON QUEST XI S's engine uses 3, which is LZ5 2.0 (main exports LZ5_*; every block starts with its level, 0x2d = 45), and only the
#   game's own decoder reads it (hle_oodle.c, through a decode function given to Pak.read).
# Unreal Engine 4.27 with bShareMaterialShaderCode off (OCTOPATH TRAVELER II: Majesty/Content/Paks/Majesty-Switch.pak, version 11, 3.3 GB / 376,601 files, index not encrypted, Zlib blocks)
#   has no shader code archive at all: each material keeps its shaders in its own cooked package (.uexp) and the engine's global shaders are in Engine/GlobalShaderCache-SF_GLSL_SWITCH.bin,
#   every shader an LSLG record stored without compression, as in a legacy pak (inline_shaders; shader_split.py ue_legacy_jobs reads them). Zlib and LZ4 blocks are decoded here (Pak.read).
#   Unreal Engine 5.4 for the Switch 2 (Yoshi and the Mysterious Book: PJ045-Sage.utoc / .ucas, TOC version 6) does the same with export chunks of Unreal Engine 5's numbering, each shader an Oodle stream holding an NVN2 record with no LSLG (shader_map_entries, sage_record).
#   With IoStore on as well (Mario & Luigi: Brothership: Vermillion-Switch.utoc / .ucas, Oodle in 256 KB blocks, TOC version 3) the cooked packages are the container's export bundles (Toc.export_bundles,
#   named by Toc.names); the pak beside it keeps everything else, the global shader cache too.
# Shader code archive (version 2): shader map hashes (20 bytes each), shader hashes (20 each), shader map entries {u32 first index, u32 shader count, u32 first preload, u32 preload count}, shader
#   entries {u64 offset, u32 size, u32 raw size, u8 frequency} (17 bytes, packed), preload entries (16 each), shader indices (u32): each array is a u32 count and its elements; the code follows,
#   offsets relative to its start. A shader whose size differs from its raw size is compressed.
# Usage: uepak.py list <pak> <main NSO> <out tsv>                       every file in the pak: path, raw size, stored size, compression, encrypted, blocks
#        uepak.py job <RomFS> <main NSO> <work dir> [<Mac host> <rewritten modules>]   the shader code archives of every pak, and an Oodle job of their Oodle-compressed shaders (LZ4 ones
#                                                                       decoded at once); IoStore shader libraries (UE 5.6) decoded at once through the game's Oodle in the host (OodleHost)
#        uepak.py finish <work dir> <out dir>                           after the host has run the job: the archives with every shader decoded
import bisect, collections, ctypes, errno, functools, hashlib, json, os, posixpath, re, struct, sys, time
import shutil, tempfile
from contextlib import ExitStack
sys.path.insert(0, os.path.join(os.path.dirname(__file__), '../../tools'))
from romfs import mapped_bytes, os, open

PAK_MAGIC, ARCHIVE_VERSION = 0x5A6F12E1, 2
JOB_MAGIC, OUT_MAGIC = 0x4a4f4d44, 0x524f4d44   # "DMOJ", "DMOR" (hle_oodle.c)
FREQ = {0: 'vs', 1: 'hs', 2: 'ds', 3: 'ps', 4: 'gs', 5: 'cs'}   # EShaderFrequency (the archive's frequency census: 0 vertex, 3 pixel, 5 compute)

_cc = None
aes_bytes, aes_seconds = 0, 0.0

@functools.cache
def _android_aes():
    try:
        decrypt = ctypes.CDLL(os.environ.get('DM_AES_LIB') or 'libnxaes.so').nx_aes256_ecb_decrypt
    except (OSError, AttributeError):
        return None
    decrypt.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_size_t]
    decrypt.restype = ctypes.c_size_t
    return decrypt

def _android_aes_decrypt(key, data):
    if len(key) != 32 or len(data) % 16: raise ValueError('AES-256 ECB: a 32-byte key and a multiple of 16 bytes of data')
    if not data: return b''
    decrypt = _android_aes()
    if decrypt is not None:
        out = ctypes.create_string_buffer(len(data))
        if decrypt(bytes(key), bytes(data), out, len(data)) == len(data): return out.raw   # ctypes releases the GIL
    return aes_decrypt_py(key, data)

def aes_decrypt(key, data):
    """AES-256 ECB decryption: CommonCrypto on the Mac, CNG on Windows, libnxaes on Android when available, Python elsewhere."""
    global _cc, aes_bytes, aes_seconds
    if sys.platform == 'android':
        start = time.monotonic()
        result = _android_aes_decrypt(key, data)
        aes_seconds += time.monotonic() - start
        aes_bytes += len(data)
        return result
    if sys.platform == 'win32': return _cng_decrypt(key, data)
    if sys.platform != 'darwin': return aes_decrypt_py(key, data)
    if _cc is None:
        _cc = ctypes.CDLL('/usr/lib/libSystem.B.dylib').CCCrypt
        _cc.restype = ctypes.c_int32
        _cc.argtypes = [ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
    out = ctypes.create_string_buffer(len(data)); moved = ctypes.c_size_t()
    if _cc(1, 0, 2, key, len(key), None, data, len(data), out, len(data), ctypes.byref(moved)): raise ValueError('CCCrypt failed')   # decrypt, AES, ECB
    return out.raw[:moved.value]

_cng = None
def _cng_decrypt(key, data):
    """AES-256 ECB through Windows' CNG (bcrypt.dll, in every Windows since Vista)"""
    global _cng
    if len(data) % 16: raise ValueError('AES ECB data must be a multiple of 16 bytes')
    from ctypes import wintypes
    b = ctypes.WinDLL('bcrypt')
    if _cng is None:
        alg = ctypes.c_void_p(); mode = ctypes.create_unicode_buffer('ChainingModeECB')
        if b.BCryptOpenAlgorithmProvider(ctypes.byref(alg), ctypes.c_wchar_p('AES'), None, 0): raise ValueError('BCryptOpenAlgorithmProvider failed')
        if b.BCryptSetProperty(alg, ctypes.c_wchar_p('ChainingMode'), mode, ctypes.sizeof(mode), 0): raise ValueError('BCryptSetProperty failed')
        _cng = alg
    k = ctypes.c_void_p(); kb = ctypes.create_string_buffer(bytes(key), len(key))
    if b.BCryptGenerateSymmetricKey(_cng, ctypes.byref(k), None, 0, kb, len(key), 0): raise ValueError('BCryptGenerateSymmetricKey failed')
    try:
        src = ctypes.create_string_buffer(bytes(data), len(data)); out = ctypes.create_string_buffer(len(data)); got = wintypes.ULONG()
        if b.BCryptDecrypt(k, src, len(data), None, None, 0, out, len(data), ctypes.byref(got), 0): raise ValueError('BCryptDecrypt failed')
        return out.raw[:got.value]
    finally: b.BCryptDestroyKey(k)

def _aes_tables():
    """The S-box, its inverse and the four decryption tables (Td0..Td3: the inverse S-box times InvMixColumns' column, rotated), made from GF(2^8) arithmetic"""
    def mul(a, b):
        r = 0
        while b:
            if b & 1: r ^= a
            a = (a << 1) ^ (0x11b if a & 0x80 else 0); b >>= 1
        return r
    sb = [0] * 256; inv = [0] * 256
    for x in range(256):
        y = next((c for c in range(1, 256) if mul(x, c) == 1), 0) if x else 0   # the multiplicative inverse (0 for 0)
        s = y
        for i in range(1, 5): s ^= ((y << i) | (y >> (8 - i))) & 0xff
        sb[x] = s ^ 0x63; inv[sb[x]] = x
    td0 = [mul(v, 14) << 24 | mul(v, 9) << 16 | mul(v, 13) << 8 | mul(v, 11) for v in inv]
    ror = lambda t, n: [(w >> n | w << (32 - n)) & 0xffffffff for w in t]
    return sb, inv, td0, ror(td0, 8), ror(td0, 16), ror(td0, 24)
_AES = None

def aes_decrypt_py(key, data):
    """AES-256 ECB decryption in Python (FIPS-197's equivalent inverse cipher with 32-bit tables): under 1 MB a second; checked against FIPS-197's AES-256 example and the
    system's cipher (dm/tools/tests/test_uepak_aes.py)"""
    global _AES
    if len(key) != 32 or len(data) % 16: raise ValueError('AES-256 ECB: a 32-byte key and a multiple of 16 bytes of data')
    if _AES is None: _AES = _aes_tables()
    sb, inv, t0, t1, t2, t3 = _AES
    w = list(struct.unpack('>8I', key)); rcon = 1
    for i in range(8, 60):   # the key schedule (Nk 8, 14 rounds)
        t = w[i - 1]
        if i % 8 == 0:
            t = ((t << 8) | (t >> 24)) & 0xffffffff
            t = (sb[t >> 24] << 24 | sb[t >> 16 & 255] << 16 | sb[t >> 8 & 255] << 8 | sb[t & 255]) ^ (rcon << 24); rcon = (rcon << 1) ^ (0x11b if rcon & 0x80 else 0)
        elif i % 8 == 4: t = sb[t >> 24] << 24 | sb[t >> 16 & 255] << 16 | sb[t >> 8 & 255] << 8 | sb[t & 255]
        w.append(w[i - 8] ^ t)
    imc = lambda v: t0[sb[v >> 24]] ^ t1[sb[v >> 16 & 255]] ^ t2[sb[v >> 8 & 255]] ^ t3[sb[v & 255]]   # InvMixColumns of a round key word
    rk = [w[4 * (14 - r) + j] if r in (0, 14) else imc(w[4 * (14 - r) + j]) for r in range(15) for j in range(4)]
    words = struct.unpack(f'>{len(data) // 4}I', data); out = []
    for b in range(0, len(words), 4):
        s0, s1, s2, s3 = words[b] ^ rk[0], words[b + 1] ^ rk[1], words[b + 2] ^ rk[2], words[b + 3] ^ rk[3]
        for r in range(4, 56, 4):
            s0, s1, s2, s3 = (t0[s0 >> 24] ^ t1[s3 >> 16 & 255] ^ t2[s2 >> 8 & 255] ^ t3[s1 & 255] ^ rk[r],
                              t0[s1 >> 24] ^ t1[s0 >> 16 & 255] ^ t2[s3 >> 8 & 255] ^ t3[s2 & 255] ^ rk[r + 1],
                              t0[s2 >> 24] ^ t1[s1 >> 16 & 255] ^ t2[s0 >> 8 & 255] ^ t3[s3 & 255] ^ rk[r + 2],
                              t0[s3 >> 24] ^ t1[s2 >> 16 & 255] ^ t2[s1 >> 8 & 255] ^ t3[s0 & 255] ^ rk[r + 3])
        out += [(inv[s0 >> 24] << 24 | inv[s3 >> 16 & 255] << 16 | inv[s2 >> 8 & 255] << 8 | inv[s1 & 255]) ^ rk[56],
                (inv[s1 >> 24] << 24 | inv[s0 >> 16 & 255] << 16 | inv[s3 >> 8 & 255] << 8 | inv[s2 & 255]) ^ rk[57],
                (inv[s2 >> 24] << 24 | inv[s1 >> 16 & 255] << 16 | inv[s0 >> 8 & 255] << 8 | inv[s3 & 255]) ^ rk[58],
                (inv[s3 >> 24] << 24 | inv[s2 >> 16 & 255] << 16 | inv[s1 >> 8 & 255] << 8 | inv[s0 & 255]) ^ rk[59]]
    return struct.pack(f'>{len(out)}I', *out)

_M, _K0, _K1, _K2 = (1 << 64) - 1, 0xc3a5c85c97cb3127, 0xb492b66fbe98f273, 0x9ae16a3b2f90404f
def _rot(v, s): return ((v >> s) | (v << (64 - s))) & _M if s else v
def _f64(s, i): return struct.unpack_from('<Q', s, i)[0]
def _bswap(v): return int.from_bytes((v & _M).to_bytes(8, 'little'), 'big')
def _h16(u, v, mul=0x9ddfea08eb382d69):
    a = ((u ^ v) * mul) & _M; a ^= a >> 47
    b = ((v ^ a) * mul) & _M; b ^= b >> 47
    return (b * mul) & _M
def _weak(s, i, a, b):
    w, x, y, z = _f64(s, i), _f64(s, i + 8), _f64(s, i + 16), _f64(s, i + 24)
    a = (a + w) & _M; b = _rot((b + a + z) & _M, 21); c = a
    a = (a + x + y) & _M; b = (b + _rot(a, 44)) & _M
    return ((a + z) & _M, (b + c) & _M)
def city64(s):
    """CityHash64 (Google's CityHash 1.1, the one Unreal's Core links; checked against python-cityhash 0.4.10 on 1,500 random inputs of 0 to 299 bytes)"""
    n = len(s)
    if n <= 16:
        if n >= 8:
            mul = _K2 + n * 2; a = (_f64(s, 0) + _K2) & _M; b = _f64(s, n - 8)
            return _h16((_rot(b, 37) * mul + a) & _M, ((_rot(a, 25) + b) * mul) & _M, mul)
        if n >= 4:
            mul = _K2 + n * 2
            return _h16((n + (struct.unpack_from('<I', s, 0)[0] << 3)) & _M, struct.unpack_from('<I', s, n - 4)[0], mul)
        if n:
            y, z = s[0] + (s[n >> 1] << 8), n + (s[n - 1] << 2); v = ((y * _K2) ^ (z * _K0)) & _M
            return ((v ^ (v >> 47)) * _K2) & _M
        return _K2
    mul = _K2 + n * 2
    if n <= 32:
        a = (_f64(s, 0) * _K1) & _M; b = _f64(s, 8); c = (_f64(s, n - 8) * mul) & _M; d = (_f64(s, n - 16) * _K2) & _M
        return _h16((_rot((a + b) & _M, 43) + _rot(c, 30) + d) & _M, (a + _rot((b + _K2) & _M, 18) + c) & _M, mul)
    if n <= 64:
        a = (_f64(s, 0) * _K2) & _M; b = _f64(s, 8); c = _f64(s, n - 24); d = _f64(s, n - 32)
        e = (_f64(s, 16) * _K2) & _M; f = (_f64(s, 24) * 9) & _M; g = _f64(s, n - 8); h = (_f64(s, n - 16) * mul) & _M
        u = (_rot((a + g) & _M, 43) + (_rot(b, 30) + c) * 9) & _M; v = (((a + g) ^ d) + f + 1) & _M
        w = (_bswap((u + v) * mul) + h) & _M; x = (_rot((e + f) & _M, 42) + c) & _M
        y = ((_bswap((v + w) * mul) + g) * mul) & _M; z = (e + f + c) & _M
        a = (_bswap((x + z) * mul + y) + b) & _M; b = ((z + a) * mul + d + h) & _M; b = ((b ^ (b >> 47)) * mul) & _M
        return (b + x) & _M
    x = _f64(s, n - 40); y = (_f64(s, n - 16) + _f64(s, n - 56)) & _M; z = _h16((_f64(s, n - 48) + n) & _M, _f64(s, n - 24))
    v = _weak(s, n - 64, n, z); w = _weak(s, n - 32, (y + _K1) & _M, x); x = (x * _K1 + _f64(s, 0)) & _M
    left, i = (n - 1) & ~63, 0
    while left:
        x = (_rot((x + y + v[0] + _f64(s, i + 8)) & _M, 37) * _K1) & _M
        y = (_rot((y + v[1] + _f64(s, i + 48)) & _M, 42) * _K1) & _M
        x ^= w[1]; y = (y + v[0] + _f64(s, i + 40)) & _M; z = (_rot((z + w[0]) & _M, 33) * _K1) & _M
        v = _weak(s, i, (v[1] * _K1) & _M, (x + w[0]) & _M); w = _weak(s, i + 32, (z + w[1]) & _M, (y + _f64(s, i + 16)) & _M)
        z, x = x, z; i += 64; left -= 64
    return _h16((_h16(v[0], w[0]) + (y ^ (y >> 47)) * _K1 + z) & _M, (_h16(v[1], w[1]) + x) & _M)

def nso_image(path):
    """A decompressed NSO image (dm/tools/nso.py) and its (read-only start, data end); nso.Error (a ValueError) on a damaged file"""
    import nso
    with open(path, 'rb') as f: m = nso.load(f.read(), path)
    return bytes(m.image), m.segments[1][0], len(m.image)

class OodleHost:
    """The game's own OodleLZ_Decompress in the Mac host's tool mode (DM_OODLE_SERVE, dm/host/hle_oodle.c: served before the SDK starts, so no boot), called as decode(compressed, raw length).
    host = the Mac host built for the game, modules = its rewritten modules, env = the host's environment (default: this process's)"""
    def __init__(self, host, modules, env=None):
        import subprocess, tempfile
        self.err = tempfile.TemporaryFile()
        self.p = subprocess.Popen([str(host), str(modules)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.err, env=dict(env or os.environ, DM_OODLE_SERVE='1'))
        self.n = 0
    def __call__(self, comp, n):
        try:
            self.p.stdin.write(struct.pack('<QQ', len(comp), n)); self.p.stdin.write(comp); self.p.stdin.flush()
            got = struct.unpack('<Q', self.p.stdout.read(8))[0]
        except (BrokenPipeError, struct.error): got = None
        if got != n:
            self.err.seek(0)
            raise ValueError(f'the game\'s Oodle in the Mac host failed on a {len(comp)} → {n} byte stream; ---- host output ----\n' + self.err.read().decode(errors='replace')[-3000:])
        self.n += 1
        return self.p.stdout.read(n)
    def close(self):
        if self.p.poll() is None:
            self.p.stdin.close()
            try: self.p.wait(10)
            except Exception: self.p.kill()

class R:
    """A reader over a table from the game files (what = its name in the errors): a read past its end is the ValueError of a damaged file, not a struct.error or a short slice"""
    def __init__(self, b, o=0, what='table'): self.b, self.o, self.what = b, o, what
    def need(self, n):
        if n < 0 or not 0 <= self.o <= len(self.b) - n: raise ValueError(f'{self.what}: {n:#x} bytes at {self.o:#x} do not fit in its {len(self.b):#x}')
    def take(self, fmt):
        self.need(struct.calcsize(fmt))
        v = struct.unpack_from(fmt, self.b, self.o); self.o += struct.calcsize(fmt); return v if len(v) > 1 else v[0]
    def raw(self, n): self.need(n); v = self.b[self.o:self.o + n]; self.o += n; return v
    def array(self, c, n): return struct.unpack(f'<{n}{c}', self.raw(struct.calcsize(c) * n))   # n elements of struct code c, checked before unpacking
    def count(self): return self.array('i', 1)[0]   # a TArray's length
    def fstr(self):
        n = self.take('<i')
        if n < 0: return self.raw(-2 * n).decode('utf-16-le')[:-1]
        return self.raw(n)[:-1].decode('utf-8', 'replace') if n else ''

LEGACY = (4, 5, 6, 7, 8, 9)   # legacy pak versions read (the per-file index); 11 has the encoded one. Version 8 (DRAGON BALL Z: KAKAROT, UE 4.2x) keeps version 4's index with the FPakEntry
#   compression method as an index (from 1) into the footer's method names, and version 11's footer: key GUID, encrypted flag, magic 0xcc from the end, five 32-byte names after the SHA-1
LEGACY_METHODS = {1: 'Zlib', 2: 'Gzip', 3: 'LZ5', 4: 'Custom'}   # compression flags of a legacy pak (3: DRAGON QUEST XI S's engine, see the header)
DELETED = -0x80000000   # v11 directory location for a path removed by the patch

class NotContainer(ValueError): pass   # format probe missed the magic
class UnknownPakFooter(NotContainer): pass

def magic_back(f):
    """(how far from the end the footer's magic is, the pak version): a legacy footer is the last 0x2d bytes (magic 0x2c from the end); version 11's magic is 0xc8 from the end in
    Octopath Traveler 0 (UE5) and 0xcc in Unreal Engine 4.27 (DRAGON QUEST VII Reimagined: five whole 32-byte compression method names after the SHA-1)"""
    size = f.seek(0, 2)
    start = max(0, size - 0x100)
    f.seek(start)
    tail = f.read()
    for back, foot in ((0x2c, 0x2d), (0xc8, 0xc8 + 21), (0xcc, 0xcc + 21), (0xcd, 0xcd + 21)):
        if size < foot: continue   # shorter than this footer
        m, ver = struct.unpack_from('<II', tail, len(tail) - back)
        if m == PAK_MAGIC: return back, ver
    # Other archive formats also use .pak. A misplaced magic needs the rest
    # of the footer and a plausible index extent to warrant a diagnostic.
    at = tail.find(struct.pack('<I', PAK_MAGIC))
    if 0 <= at <= len(tail) - 44:
        version, off, length = struct.unpack_from('<IQQ', tail, at + 4)
        if version and length and off + length <= start + at:
            raise UnknownPakFooter(f'version {version} footer at an unknown position')
    raise NotContainer('no pak footer')

def pak_version(f):
    return magic_back(f)[1]

def footer(f):
    """(encrypted index, index offset, index size, compression method names by number from 1, version); ValueError when the index does not lie inside the file"""
    back, ver = magic_back(f)
    short = ver < 8
    if ver not in (*LEGACY, 11): raise ValueError(f'pak version {ver}, only {", ".join(map(str, LEGACY))} and 11 are read')
    if short != (back == 0x2c) or (ver == 9) != (back == 0xcd): raise ValueError(f'a version {ver} pak footer with its magic {back:#x} bytes from the end, where that version has none')
    if short:
        f.seek(-0x2d, 2); ft = f.read(0x2d); ioff, isz = struct.unpack_from('<QQ', ft, 9)
        enc, methods = ft[0], [LEGACY_METHODS.get(i, f'flags {i}') for i in range(1, 8)]
    else:
        f.seek(-(back + 21), 2); ft = f.read(back + 21); k = 21
        ioff, isz = struct.unpack_from('<QQ', ft, k + 8)
        names = k + 44 + (ver == 9)   # v9 adds the frozen index flag before the method names
        enc, methods = ft[k - 1], [ft[names + 32 * i:names + 32 * (i + 1)].rstrip(b'\0').decode('latin1') for i in range(5)]
    if ioff + isz > f.seek(0, 2): raise ValueError(f'the index ({isz:#x} bytes at {ioff:#x}) runs past the end of the pak')
    return enc, ioff, isz, methods, ver

# A v9 frozen index is a memory image. Its root holds the mount point,
# entries array and nested directory map, in that order.
# The relative pointers, array counts and sparse map slots are serialized as follows:
#   An array or string field is {u64 pointer, i32 num, i32 max}: the pointer packed with bit 0 = frozen and the data's offset from the field itself in the bits above (UE4: >> 1).
#   A string is TCHAR, UTF-16 on the Switch, num counting its NUL. A frozen FPakEntry is 80 bytes: offset, stored size, raw size (i64), SHA-1 (20) and 4 of padding, its blocks as an
#   array of {i64 start, i64 end} (relative to the entry since version 5), u32 block size, i32 method (0 none, else the footer's names from 1), u8 flags (1 encrypted, 2 deleted), padding.
#   A TMap is a TSet: a TSparseArray (data array 16, allocation TBitArray 16, i32 first free, i32 free count) then the hash (pointer 8, i32 size) = 52, 56 with padding; each element of the
#   data array is the pair padded to 8 plus i32 HashNextId and i32 HashIndex (outer pair 16 + 56 = 72 -> 80 bytes; inner 16 + 4 -> 24 -> 32), live where its allocation bit is set.
def frozen(f):
    """Whether a version 9 pak's index is frozen (its bIndexIsFrozen byte, right after the SHA-1); False for every other version"""
    back, ver = magic_back(f)
    if ver != 9: return False
    f.seek(44 - back, 2); return f.read(1) != b'\0'

FROZEN_ENTRY = 80
def frozen_index(b, methods, what='frozen index'):
    """The mount point, live entries and deleted paths from a frozen index."""
    def ptr(o):
        v = struct.unpack_from('<Q', b, o)[0]
        if not v & 1: raise ValueError(f'{what}: the pointer at {o:#x} is not a frozen one ({v:#x})')
        return o + (v >> 1)
    def arr(o, elem):   # (num, data offset); elem = element size, or 'bits' for a TBitArray (num = bits)
        if not 0 <= o <= len(b) - 16: raise ValueError(f'{what}: an array header at {o:#x} runs past its end')
        n, m = struct.unpack_from('<ii', b, o + 8)
        if n < 0 or m < n or (n != m and elem != 'bits'): raise ValueError(f'{what}: an array at {o:#x} has num {n}, max {m}')
        if not n: return 0, o
        at = ptr(o); size = (n + 31) // 32 * 4 if elem == 'bits' else n * elem
        if not 0 <= at <= len(b) - size: raise ValueError(f'{what}: the data of an array at {o:#x} ({size:#x} bytes at {at:#x}) is not inside it')
        return n, at
    def fstr(o):
        n, at = arr(o, 2)
        if n <= 1: return ''
        s = b[at:at + 2 * n]
        if s[-2:] != b'\0\0': raise ValueError(f'{what}: the string at {o:#x} has no NUL')
        return s[:-2].decode('utf-16-le')
    def tmap(o, elem, value):   # [(key, value)] of the live elements
        n, at = arr(o, elem); nb, bits = arr(o + 16, 'bits')
        return [(fstr(at + i * elem), value(at + i * elem + 16)) for i in range(n) if i < nb and b[bits + i // 8] >> (i % 8) & 1]
    mount = fstr(0)
    n, at = arr(16, FROZEN_ENTRY)
    entries = []
    for i in range(n):
        e = at + i * FROZEN_ENTRY
        off, size, raw = struct.unpack_from('<qqq', b, e)
        nblk, bat = arr(e + 48, 16)
        bsz, meth, flags = struct.unpack_from('<IiB', b, e + 64)
        if meth < 0 or meth > len(methods) or meth and not methods[meth - 1]: raise ValueError(f'{what}: entry {i} names compression method {meth}, which the footer does not')
        head = 53 + (4 + 16 * nblk if meth else 0)   # the FPakEntry in front of the data is the serialized one (version 8's), as with an unfrozen index
        blocks = [(s, t - s) for s, t in (struct.unpack_from('<qq', b, bat + 16 * k) for k in range(nblk))]
        entries.append(dict(off=off, raw=raw, size=size, method=methods[meth - 1] if meth else '', encrypted=flags & 1, block_size=bsz,
                            blocks=blocks if meth else [(head, size)], deleted=flags >> 1 & 1))
    files, deleted = {}, set()
    for dn, d in tmap(32, 80, lambda o: tmap(o, 32, lambda v: struct.unpack_from('<i', b, v)[0])):
        for fn, idx in d:
            if not 0 <= idx < len(entries): raise ValueError(f'{what}: {dn}{fn} names entry {idx} of {len(entries)}')
            name = (dn + fn).lstrip('/')
            if entries[idx]['deleted']: deleted.add(name)
            else: files[name] = entries[idx]
    return mount, files, deleted


def code_keys(img, lo):
    """32-byte keys that main's code stores from two 16-byte literals: stp qA, qB, [x0] after ldr qA / qB, each from an adrp page plus its offset, within 8 instructions before it.
    UE_REGISTER_ENCRYPTION_KEY's callback copies a 32-byte array into its argument, and clang may split the array into two 16-byte constants that do not lie side by side
    (DRAGON QUEST III HD-2D Remake: main+0xa3fd24 is adrp, adrp, ldr q0, ldr q1, stp q0, q1, [x0], ret), so no window of main holds the key"""
    w = struct.unpack_from(f'<{lo // 4}I', img)
    out = []
    for i, x in enumerate(w):
        if x & 0xFFFF83E0 != 0xAD000000: continue   # stp qA, qB, [x0, #0] (signed offset)
        page, half = {}, {}
        for j in range(max(0, i - 8), i):
            y = w[j]
            if y & 0x9F000000 == 0x90000000:   # adrp: the page of pc + the 21-bit immediate pages
                imm = (y >> 29 & 3) | (y >> 5 & 0x7FFFF) << 2
                page[y & 31] = (j * 4 & ~0xFFF) + ((imm - (1 << 21) if imm & 1 << 20 else imm) << 12)
            elif y & 0xFFC00000 == 0x3DC00000 and (y >> 5 & 31) in page:   # ldr qT, [xN, #imm12 * 16] on an adrp base
                half[y & 31] = page[y >> 5 & 31] + (y >> 10 & 0xFFF) * 16
            else: page.pop(y & 31, None); half.pop(y & 31, None)   # anything else that may write the register ends what it held
        a, b = half.get(x & 31), half.get(x >> 10 & 31)
        if a is not None and b is not None and a + 16 <= len(img) and b + 16 <= len(img): out.append(img[a:a + 16] + img[b:b + 16])
    return out

def find_key(img, lo, hi, pak, first=()):
    """The AES key that decrypts the index start to a short mount point: one of first (a key another pak of the game opened with), one main's code stores from two 16-byte literals
    (code_keys), else one of main's 32-byte windows (read-only and data segments, 4-aligned, at least 20 distinct bytes)"""
    with open(pak, 'rb') as f:
        _, ioff, isz, _, version = footer(f)
        frozen_mount = version == 9 and frozen(f)
        f.seek(ioff); blk = f.read(16)
    def opens(k):   # the index starts with its mount point, an FString: length with the NUL (< 512), then a path from "." or "/": "../../../", or "/" in the empty paks beside
        d = aes_decrypt(k, blk)   # IoStore containers (DRAGON BALL Sparking! ZERO's pakchunk1-17); the 12 bytes the block holds are printable up to the NUL
        if frozen_mount:
            pointer, num, capacity = struct.unpack('<Qii', d)
            return bool(pointer & 1 and 1 < num == capacity < 512 and 88 <= pointer >> 1 <= isz - 2 * num)
        n = struct.unpack_from('<i', d)[0]
        if not 1 < n < 512 or d[4] not in b'./': return False
        s = d[4:min(4 + n, 16)]
        return all(0x20 <= c < 0x7F for c in s[:n - 1]) and (len(s) < n or s[n - 1] == 0)
    for k in first:   # before code_keys, which reads all of main's code
        if opens(k): return k
    for k in code_keys(img, lo):
        if opens(k): return k
    for a in range(lo, hi - 32, 4):
        w = img[a:a + 32]
        if len(set(w)) >= 20 and opens(w): return w
    return None

class Keys:
    """The AES keys of a game's paks, from its mains (the ExeFS main of each version, base game first): keys(pak) → None for a pak whose index is not encrypted, else the key find_key finds,
    trying each main in turn; ValueError when none opens it. Each main is loaded once, at the first encrypted pak, and a key found is tried first on the next pak, so a game's
    second pak or version does not search main again (the shader code archives, job; the paks with the shaders inline, shader_split.py ue_legacy_jobs)"""
    def __init__(self, mains):
        self.mains, self.imgs, self.found, self.by_guid = list(mains), {}, [], {}
    def __call__(self, pak):
        with open(pak, 'rb') as f:
            enc, _, _, _, ver = footer(f)
            if not enc: return None
            guid = None
            if ver in (8, 9, 11):
                back, _ = magic_back(f)
                f.seek(-back - 17, 2)
                guid = f.read(16)
        for m in self.mains:
            if m not in self.imgs: self.imgs[m] = nso_image(m)
            img, lo, hi = self.imgs[m]
            k = find_key(img, lo, hi, pak, first=self.found)
            if k:
                if k not in self.found: self.found.append(k)
                if guid is not None: self.by_guid.setdefault(guid, set()).add(k)
                return k
        toc = os.path.splitext(pak)[0] + '.utoc'
        where = f'{pak} (companion to {toc})' if os.path.isfile(toc) else pak
        raise ValueError(f'{where}: the index is encrypted and no key in main (a 32-byte window or two 16-byte literals its code stores together) decrypts it')

def directory_count(reader):
    count = reader.take('<i')
    if count < 0: raise ValueError(f'{reader.what}: negative directory count')
    return count


class Pak:
    def __init__(self, path, key=None):
        self.path, self.key = path, key; self.f = open(path, 'rb')
        enc, ioff, isz, self.methods, self.version = footer(self.f)
        # Seeking to EOF on each block discards the reader's next bytes. On a streamed
        # NUP extent seeking back into them starts the outer zstd frame from scratch.
        self.length = self.f.seek(0, 2)
        self.stage_on_rewind = False
        self.boundaries = [ioff]
        self.data_end = ioff
        self.deleted = set()
        self.header_size = 18 if self.version == 6 else 53
        if enc and not key: raise ValueError(f'{path}: the index is encrypted and no key was given')
        r = R(self.read_at(ioff, isz, enc), what=f'{path}: the index')
        if self.version == 9 and frozen(self.f):
            self.mount, self.files, self.deleted = frozen_index(r.b, self.methods, f'{path}: the frozen index')
            self.count = len(self.files) + len(self.deleted)
            self.boundaries = sorted([ioff, *(e['off'] for e in self.files.values())])
            return
        self.mount = r.fstr(); self.count = r.take('<i')
        if self.count < 0: raise ValueError(f'{path}: negative pak entry count')
        if self.version in LEGACY:   # one FPakEntry per file, kept as parsed
            self.files = {}
            for _ in range(self.count):
                name = r.fstr()
                if self.version == 6:   # compact entry omits its hash and uses fixed 64 KiB blocks
                    off, size, raw, meth = r.take('<QIIB')
                    blocks = [r.take('<QQ') for _ in range(r.take('<I'))] if meth else []
                    e, bsz = r.take('<B'), 0x10000
                else:
                    off, size, raw, meth = r.take('<qqqi'); r.raw(20)
                    blocks = [r.take('<qq') for _ in range(r.take('<i'))] if meth else []
                    e, bsz = r.take('<BI')
                if self.version >= 6 and e & 2:
                    self.deleted.add(name)
                    continue
                e &= 1
                if self.version < 5: blocks = [(s - off, t - s) for s, t in blocks]
                else: blocks = [(s, t - s) for s, t in blocks]
                self.files[name] = dict(off=off, raw=raw, size=size, method=(LEGACY_METHODS.get(meth, f'flags {meth}') if self.version < 8 else self.methods[meth - 1] if 0 < meth <= len(self.methods) else f'method {meth}') if meth else '', encrypted=e, block_size=bsz, blocks=blocks if meth else [(self.header_size, size)])
                self.boundaries.append(off)
            self.boundaries.sort()
            return
        r.take('<Q')
        if r.take('<i'): self.boundaries.append(r.take('<QQ')[0]); r.raw(20)   # path hash index
        has_directory = r.take('<i')
        if has_directory: doff, dsz = r.take('<QQ'); r.raw(20); self.boundaries.append(doff)
        self.data_end = min(self.boundaries)
        self.enc = r.raw(r.take('<i'))
        if r.take('<i'): raise ValueError(f'{path}: unencoded entries are not read')
        self.files = {}
        if not has_directory:
            if self.count or self.enc: raise ValueError(f'{path}: no full directory index')
            return
        d = R(self.read_at(doff, dsz, enc), what=f'{path}: the directory index')
        for _ in range(directory_count(d)):
            dn = d.fstr()
            for _ in range(directory_count(d)):
                name = (dn + d.fstr()).lstrip('/')
                if name in self.files or name in self.deleted: raise ValueError(f'{path}: duplicate full directory entry {name}')
                at = d.take('<i')
                if at == DELETED: self.deleted.add(name)
                else: self.files[name] = at
        # Encrypted indexes can include AES block padding in the serialized size.
        tail = d.b[d.o:]
        padding = enc and len(tail) == -d.o % 16 and (tail == bytes(len(tail)) or tail == d.b[:len(tail)])
        count = len(self.files) + len(self.deleted)
        if (tail and not padding) or count != self.count or len(set(self.files.values())) != len(self.files):
            raise ValueError(f'{path}: incomplete full directory index ({count} of {self.count} entries, {len(tail)} trailing bytes)')
        offset = 0
        for name in sorted(self.files, key=self.files.get):
            if self.files[name] != offset: raise ValueError(f'{path}: directory does not cover the encoded entries')
            entry, offset = self._encoded_entry(name)
            self.boundaries.append(entry['off'])
        self.boundaries.sort()
        if offset != len(self.enc): raise ValueError(f'{path}: unconsumed encoded pak entries')
    def read_at(self, off, n, enc):
        if enc and not self.key: raise ValueError(f'{self.path}: {n:#x} encrypted bytes at {off:#x} and no key was given')
        size = (n + 15) & ~15 if enc else n
        if off < 0 or n < 0 or off + size > self.length:
            raise ValueError(f'{self.path}: {size:#x} bytes at {off:#x} do not lie inside the file')
        # The first read after the index must rewind. Only a later backwards
        # data read requires random access. Keep streaming if the file won't fit.
        if self.stage_on_rewind and off < self.f.tell() <= self.data_end:
            self.stage_on_rewind = False
            if self.length <= shutil.disk_usage(os.environ.get('DM_TEMP') or tempfile.gettempdir()).free:
                try: self.f.fileno()
                except OSError as e:
                    if e.errno != errno.ENOSPC: raise
        self.f.seek(off)
        b = self.f.read(size)
        if len(b) != size: raise ValueError(f'{self.path}: short read at {off:#x}')
        return aes_decrypt(self.key, b)[:n] if enc else b
    def entry(self, path):
        e = self.files[path] if self.version in LEGACY else self._encoded_entry(path)[0]
        if e['method']:
            head = self.header_size + 4 + 16 * len(e['blocks'])
            end, packed = head, 0
            for start, size in e['blocks']:
                if start != end or size <= 0:
                    raise ValueError(f'{self.path}: {path}: invalid compressed block at {start:#x} in member')
                packed += size
                end += (size + 15) & ~15 if e['encrypted'] else size
            # Some indexes count the compressed bytes, others the AES-padded storage.
            next_member = bisect.bisect_right(self.boundaries, e['off'])
            if (e['size'] not in (packed, end - head) or e['off'] < 0 or e['off'] + end > self.data_end
                    or e['off'] + end > self.boundaries[next_member]):
                raise ValueError(f'{self.path}: {path}: compressed blocks exceed or disagree with the member extent')
        return e
    def _encoded_entry(self, path):
        r = R(self.enc, self.files[path], what=f'{self.path}: the entry of {path}'); v = r.take('<I')
        bsz = (v & 0x3f) << 11
        if v & 0x3f == 0x3f: bsz = r.take('<I')
        nblk, enc, meth = v >> 6 & 0xffff, v >> 22 & 1, v >> 23 & 0x3f
        off = r.take('<I' if v >> 31 & 1 else '<Q'); raw = r.take('<I' if v >> 30 & 1 else '<Q')
        size = r.take('<I' if v >> 29 & 1 else '<Q') if meth else raw
        cur, blocks = 53 + (4 + 16 * nblk if meth else 0), []
        if nblk == 1 and not bsz: bsz = raw   # FINAL FANTASY RESONANCE's pak (UE 5.6) stores block size 0 for a file of one block
        if nblk == 1 and not enc: blocks = [(cur, size)]
        else:
            for _ in range(nblk): s = r.take('<I'); blocks.append((cur, s)); cur += (s + 15) & ~15 if enc else s
        if meth > len(self.methods) or meth and not self.methods[meth - 1]: raise ValueError(f'{self.path}: {path} names compression method {meth}, which the footer does not')
        return dict(off=off, raw=raw, size=size, method=self.methods[meth - 1] if meth else '', encrypted=enc, block_size=bsz, blocks=blocks), r.o
    def read(self, path, decode=None, *, progress=None):
        """A file's bytes, block by block (each block holds block_size raw bytes, the last one the rest). Zlib and LZ4 blocks are decoded here (OCTOPATH TRAVELER II: Zlib); any other
        method needs decode(block bytes, raw length) → bytes: the game's own decoder in the Mac host (shader_split.py oodle); Octopath Traveler 0's archives go through the Oodle job instead"""
        return b''.join(self._chunks(path, decode, progress))
    def copy_to(self, path, out, decode=None):
        """Copy a member with bounded reads, including when the pak stores it uncompressed."""
        for chunk in self._chunks(path, decode, stored_chunk=ARCHIVE_CHUNK):
            out.write(chunk)
    def _chunks(self, path, decode=None, progress=None, stored_chunk=None):
        e = self.entry(path)
        if not e['method']:
            size = e['size']
            step = stored_chunk or max(1, size)
            for offset in range(0, max(1, size), step):
                data = self.read_at(e['off'] + self.header_size + offset, min(step, size - offset), e['encrypted'])
                if progress: progress(len(data))
                yield data
            return
        import zlib
        bad = (zlib.error,)   # a block its decoder refuses
        if e['method'] == 'Zlib': decode = zlib_block
        elif e['method'] == 'LZ4': import lz4.block; decode = lambda b, k: lz4.block.decompress(b, uncompressed_size=lz4_raw(b, k, path)); bad = (lz4.block.LZ4BlockError,)
        elif not decode: raise ValueError(f'{path} is {e["method"]}-compressed in the pak')
        left = e['raw']
        if not left and not e['size'] and not e['blocks']: return
        block = e['block_size']
        if block <= 0 or left < 0 or len(e['blocks']) != (left + block - 1) // block:
            raise ValueError(f'{self.path}: {path}: compressed blocks do not cover the declared member')
        for i, (s, n) in enumerate(e['blocks']):
            k = min(left, block)
            try: b = decode(self.read_at(e['off'] + s, n, e['encrypted']), k)
            except bad as x: raise ValueError(f'{self.path}: {path} block {i} does not decode ({x})') from None
            if len(b) != k: raise ValueError(f'{self.path}: {path} block {i} decodes to {len(b):#x} bytes, not {k:#x}')
            left -= k
            if progress: progress(k)
            yield b

def zlib_block(b, k):
    """A Zlib block of k raw bytes: inflated no further than k (a damaged stream could inflate about 1,000 times its size), short when the stream ends early"""
    import zlib
    z = zlib.decompressobj(); out = z.decompress(b, max(k, 1))   # (a max_length of 0 means no limit)
    if not z.eof: raise zlib.error(f'the stream does not end within its {k:#x} raw bytes')
    return out

def archive_layout(b, what):
    """Checked byte ranges for the six version 2 tables and the start of the payload."""
    r = R(b, what=what)
    if r.take('<I') != ARCHIVE_VERSION: raise ValueError('not a version 2 shader code archive')
    tables = []
    for stride in (20, 20, 16, 17, 16, 4):
        size = stride * r.take('<I')
        r.need(size)
        tables.append(range(r.o, r.o + size, stride))
        r.o += size
    return tables, r.o

def archive(b, what='shader code archive') -> dict:
    """The shader maps, shader entries, shader indices and start of the code."""
    tables, code = archive_layout(b, what)
    return dict(maps=[struct.unpack_from('<II', b, at) for at in tables[2]],
                shaders=[struct.unpack_from('<QIIB', b, at) for at in tables[3]],
                indices=list(struct.unpack_from(f'<{len(tables[5])}I', b, tables[5].start)), code=code)

def decoded_archive(b, raws):
    """The archive with every shader replaced by its decoded bytes (raws, in entry order): the same tables, each entry's size = its raw size, the code laid out again
    (the preload entries keep their old file ranges; only the shader tools read these copies)"""
    a = archive(b); r = R(b, what='shader code archive'); r.take('<I')
    for elem in (20, 20, 16): r.raw(elem * r.take('<I'))
    head, ents_at = b[:r.o + 4], r.o + 4; n = len(a['shaders']); tail_at = ents_at + 17 * n
    ents, off = bytearray(), 0
    for (_, _, raw, fr), d in zip(a['shaders'], raws):
        if len(d) != raw: raise ValueError(f'decoded shader of {len(d)} bytes, the archive says {raw}')
        ents += struct.pack('<QIIB', off, raw, raw, fr); off += raw
    return head + bytes(ents) + b[tail_at:a['code']] + b''.join(raws)

LZ4_RATIO = 255   # the most an LZ4 block expands: a match-length byte of 255 adds 255 output bytes for one input byte, every other part of a sequence less
def lz4_raw(b, k, where):
    """The raw size of an LZ4 block, checked before lz4.block.decompress allocates it: a size from a damaged file can be up to 2^64"""
    if k > LZ4_RATIO * len(b): raise ValueError(f'{where}: an LZ4 block of {len(b):#x} bytes cannot hold {k:#x}')
    return k

def lz4_refused(data):
    """Whether the block's first sequence already rules it out: a match before any literal, or one that reaches in front of the output. A blind scan asks for millions of
    rows of ordinary data, and the decoder makes an output buffer of the row's supposed size (up to 256 MiB) before it looks at them"""
    n = data[0] >> 4 if len(data) else 15
    return n < 4 and len(data) >= n + 3 and int.from_bytes(data[n + 1:n + 3], 'little') > n

def lz4_shader(data, raw, *, nvn2):
    """A size-checked block holding a supported Unreal shader record."""
    import lz4.block
    if raw > LZ4_RATIO * len(data) or lz4_refused(data): return None
    try: record = lz4.block.decompress(data, uncompressed_size=raw)
    except (lz4.block.LZ4BlockError, OverflowError): return None
    if len(record) == raw and (record.startswith(b'LSLG') or nvn2 and sage_record(record)): return record
    return None

def lz4_shaders(b, a):
    """Every shader of an archive decoded as an LZ4 block (Unreal Engine 4.26 and later compress shaders with LZ4 unless the project picks another format: DRAGON QUEST VII Reimagined's
    64,949), or None when one of the compressed ones is no LZ4 block that decodes to its raw size as an LSLG record (Octopath Traveler 0's Oodle: the game's own decoder is needed)"""
    out = []
    for off, size, raw, _ in a['shaders']:
        c = b[a['code'] + off:a['code'] + off + size]
        if size == raw: out.append(c); continue
        d = lz4_shader(c, raw, nvn2=False)   # preserve the desktop job's codec selection
        if d is None: return None
        out.append(d)
    return out

TOC_MAGIC, IO_SHADER_LIBRARY, IO_SHADER_CODE = b'-==--==--==--==-', 8, 9   # EIoChunkType in Unreal Engine 5 (TOC version 4 and later; 4.27 numbers its chunk types otherwise)
IO_EXPORT_BUNDLE, IO_EXPORT_BUNDLE_427 = 1, 2   # a cooked package's exports: EIoChunkType in Unreal Engine 5 (TOC version 4 and later), in Unreal Engine 4.27 (TOC version 3)

class Toc:
    """An IoStore container: the .utoc's chunk table and compression blocks, the data in the .ucas beside it (<name>_s<n>.ucas for partitions after the first). A chunk is a range of the
    container's uncompressed stream, which is cut into blocks of one size, each stored or compressed on its own (method index 0 = stored, else the TOC's method names from 1).
    Header (FIoStoreTocHeader, 144 bytes): magic, u8 version, u8, u16, u32 header size, entry count, block count, block entry size (12), method count, method name length, block size,
    directory index size, partition count, u64 container ID, encryption key GUID (16), u8 flags (1 compressed, 2 encrypted, 4 signed, 8 indexed), u8, u16, u32 perfect hash seed count,
    u64 partition size, u32 count of chunks without a perfect hash, then reserved words. After it: chunk IDs (12 bytes: u64 hash, u16 index, u8, u8 type), offsets and lengths
    (5 + 5 bytes, big-endian), the perfect hash seeds and overflow list (u32 each), the blocks (5-byte offset, 3-byte stored size, 3-byte raw size, u8 method; little-endian), the method names"""
    def __init__(self, path, key=None):
        b = open(path, 'rb').read()
        if b[:16] != TOC_MAGIC: raise NotContainer(f'{path}: not an IoStore TOC')
        self.path, self.key, self.version = path, key, b[16]
        hsz, n, nblk, bsz, nmeth, mlen, self.block_size, dsz, nparts = struct.unpack_from('<9I', b, 20)
        if bsz != 12: raise ValueError(f'{path}: compression block entries of {bsz} bytes')
        self.encrypted, self.parts, self.guid = b[80] >> 1 & 1, nparts, b[64:80]
        nseeds = struct.unpack_from('<I', b, 84)[0] if self.version >= 4 else 0
        self.part_size = struct.unpack_from('<Q', b, 88)[0] if self.version >= 3 and nparts > 1 else 1 << 64
        nover = struct.unpack_from('<I', b, 96)[0] if self.version >= 5 else 0
        end = hsz + 22 * n + 4 * (nseeds + nover) + 12 * nblk + nmeth * mlen
        if hsz < 100 or end > len(b) or (dsz and not b[80] & 4 and end + dsz > len(b)):
            raise ValueError(f'{path}: truncated IoStore tables')
        o = hsz; self.ids = [b[o + 12 * i:o + 12 * i + 12] for i in range(n)]; o += 12 * n
        self.ranges = [(int.from_bytes(b[o + 10 * i:o + 10 * i + 5], 'big'), int.from_bytes(b[o + 10 * i + 5:o + 10 * i + 10], 'big')) for i in range(n)]; o += 10 * n + 4 * nseeds + 4 * nover
        self.blocks = []
        for i in range(nblk):
            e = b[o + 12 * i:o + 12 * i + 12]
            self.blocks.append((int.from_bytes(e[:5], 'little'), int.from_bytes(e[5:8], 'little'), int.from_bytes(e[8:11], 'little'), e[11]))
        o += 12 * nblk
        self.methods = [b[o + mlen * i:o + mlen * (i + 1)].rstrip(b'\0').decode('latin1') for i in range(nmeth)]
        o += mlen * nmeth
        # the directory index follows unless a signature comes first (flag 4); an encrypted container's (flag 2) is encrypted with the data's key (DRAGON BALL Sparking! ZERO), b'' without it
        d = b[o:o + dsz] if b[80] & 8 and not b[80] & 4 else b''
        self.dir_index = (aes_decrypt(key, d + bytes(-len(d) % 16))[:len(d)] if key else b'') if d and self.encrypted else d
        self.index = {c: i for i, c in enumerate(self.ids)}; self.files = {}
        self.last_block = (None, None)   # adjacent inline exports can share a physical block
    def of_type(self, t):
        """Indices of the chunks of one EIoChunkType (Unreal Engine 5 numbering: TOC version 4 and later)"""
        return [i for i, c in enumerate(self.ids) if c[11] == t] if self.version >= 4 else []
    def export_bundles(self):
        """Indices of the cooked packages' export chunks: chunk type 2 in Unreal Engine 4.27's numbering (TOC version 3 and before), 1 in Unreal Engine 5's"""
        t = IO_EXPORT_BUNDLE if self.version >= 4 else IO_EXPORT_BUNDLE_427
        return [i for i, c in enumerate(self.ids) if c[11] == t]
    def ucas_paths(self):
        return [self.path[:-5] + ('.ucas' if not k else f'_s{k}.ucas') for k in range(max(self.parts, 1))]
    def names(self):
        """{chunk index: file path} from the directory index (FIoDirectoryIndexResource: mount point, directories {name, first child, next sibling, first file}, files {name, next file,
        chunk index}, string table; 0xffffffff ends a list), joined to the mount point with its leading ../ removed, as shader_split.py labels a pak's files (DRAGON BALL Sparking! ZERO's
        pakchunk2-17 mount at ../../../SparkingZERO/Content/L10N/<language>/…, the others at ../../../); {} when the container has none"""
        if not self.dir_index: return {}
        r = R(self.dir_index, what=f'{self.path}: the directory index'); mount = r.fstr()
        dirs = [r.take('<4I') for _ in range(r.count())]; files = [r.take('<3I') for _ in range(r.count())]
        strs = [r.fstr() for _ in range(r.count())]
        out, none = {}, 0xffffffff; todo = [(0, '')] if dirs else []
        while todo:
            d, at = todo.pop(); name, child, sib, f = dirs[d]
            here = at + strs[name] + '/' if name != none else at
            if sib != none: todo.append((sib, at))
            if child != none: todo.append((child, here))
            while f != none: nm, f, chunk = files[f]; out[chunk] = here + strs[nm]
        return {c: re.sub(r'^(\.\./)+', '', os.path.normpath(mount + v)) for c, v in out.items()}
    def ucas(self, part):
        if part not in self.files: self.files[part] = open(self.path[:-5] + ('.ucas' if not part else f'_s{part}.ucas'), 'rb')
        return self.files[part]
    def stored_block(self, k):
        at, size, _, _ = self.blocks[k]
        f = self.ucas(at // self.part_size)
        f.seek(at % self.part_size)
        physical = (size + 15) & ~15 if self.encrypted else size
        data = f.read(physical)
        if len(data) != physical: raise ValueError(f'{self.path}: short stored block {k} ({len(data)} of {physical} bytes)')
        return data

    def chunk_blocks(self, i):
        off, size = self.ranges[i]
        if not size: return range(0)
        return range(off // self.block_size, (off + size - 1) // self.block_size + 1)

    def read_range(self, i, start, length, decode, *, reuse=False, progress=None):
        off, size = self.ranges[i]
        if not 0 <= start <= start + length <= size: raise ValueError(f'{self.path}: invalid range in chunk {i}')
        if self.encrypted and not self.key: raise ValueError(f'{self.path}: the container is encrypted and no key was given')
        off += start
        out = []
        if not length: return b''
        for k in range(off // self.block_size, (off + length - 1) // self.block_size + 1):
            _, stored, raw, m = self.blocks[k]
            if reuse and k == self.last_block[0]:
                d = self.last_block[1]
            else:
                d = self.stored_block(k)
                if self.encrypted: d = aes_decrypt(self.key, d)[:stored]
                meth = self.methods[m - 1] if m else ''
                if meth == 'Oodle':
                    if not decode: raise ValueError(f'{self.path}: chunk {i} is Oodle-compressed and no decoder was given')
                    d = decode(d, raw)
                elif meth == 'Zlib': d = zlib_block(d, raw)
                elif meth == 'LZ4':
                    import lz4.block
                    d = lz4.block.decompress(d, uncompressed_size=lz4_raw(d, raw, self.path))
                elif meth: raise ValueError(f'{self.path}: compression method {meth} is not read')
                if reuse and len(d) == raw: self.last_block = k, d
            a = max(0, off - k * self.block_size)
            end = min(self.block_size, off + length - k * self.block_size)
            if len(d) != raw or not end <= raw <= self.block_size:
                raise ValueError(f'{self.path}: block {k} produced {len(d)} bytes, expected {raw}, chunk {i} needs {end}')
            out.append(d[a:end])
            if progress: progress(start + k * self.block_size + end - off)
        return b''.join(out)

    def read(self, i, decode=None):
        return self.read_range(i, 0, self.ranges[i][1], decode)


# FPackageObjectIndex script imports hash the lowercase UTF-16 object path,
# with '/' as its separator. These native classes do not serialize shader maps.
_NO_SHADER_CLASSES = frozenset((city64(('/script/engine/' + name).encode('utf-16-le')) & ((1 << 62) - 1)) | (1 << 62)
                               for name in ('animsequence', 'animmontage', 'animcomposite', 'blendspace', 'skeleton',
                                            'skeletalmesh', 'staticmesh', 'texture2d', 'texturecube', 'soundwave',
                                            'soundcue', 'stringtable', 'curvefloat', 'curvelinearcolor'))

def inline_exports(toc, i, decode, *, progress=None):
    """(Package offset, payload) for shader-capable exports. In UE5.1 Zen packages,
    serialize commands give the data order, independently of export-map order."""
    size = toc.ranges[i][1]
    def read(at, n): return toc.read_range(i, at, n, decode, reuse=True, progress=progress)
    if toc.version >= 4 and size >= 44:
        prefix = read(0, 44)
        versioned, header = struct.unpack_from('<II', prefix)
        hashes, imports, exports, bundles, graph = struct.unpack_from('<5I', prefix, 24)
        if (versioned <= 1 and 44 <= hashes <= imports <= exports <= bundles <= header <= size
                and (imports - hashes) % 8 == 0 and (exports - imports) % 8 == 0 and (bundles - exports) % 72 == 0):
            count = (bundles - exports) // 72
            if graph == bundles + 16 * count and graph <= header:
                table = read(exports, graph - exports)
                entries = [(struct.unpack_from('<Q', table, at + 8)[0], struct.unpack_from('<Q', table, at + 32)[0])
                           for at in range(0, bundles - exports, 72)]
                created, order = set(), []
                for index, command in struct.iter_unpack('<II', table[bundles - exports:]):
                    if index >= count: break
                    if command == 0 and index not in created: created.add(index)
                    elif command == 1 and index in created: order.append(index)
                    else: break
                else:
                    if len(set(order)) == count and sum(n for n, _ in entries) == size - header:
                        at = header
                        for index in order:
                            n, cls = entries[index]
                            if n and cls not in _NO_SHADER_CLASSES: yield at, read(at, n)
                            at += n
                        return
    # Unknown layout, commands or leftover bytes: any part of this chunk may contain a record.
    yield 0, read(0, size)


def io_library_name(toc, i, names):
    """A shader library chunk's archive name: Unreal makes its chunk ID from CityHash64 of "<library>-<format>" lowercased, in UTF-16 (FINAL FANTASY RESONANCE: global-sf_glsl_switch-sp_glsl_switch
    → be76feab0415c156, the hash's bytes in memory order), names = the candidate "ShaderArchive-<library>-<format>" names (the RomFS manifests list them); a chunk none matches is named by its ID"""
    h = toc.ids[i][:8]
    for n in names:
        if city64(n[len('ShaderArchive-'):].lower().encode('utf-16-le')).to_bytes(8, 'little') == h: return n
    return f'ShaderArchive-IoStore-{h.hex()}'

def io_tables(toc, i, data):
    """The tables of an IoStore shader library (Unreal Engine 5, FIoStoreShaderCodeArchive), shared by the group reader and the desktop archive writer.
    The library chunk: u32 version (1), shader map hashes (20 bytes each), shader hashes (20 each), the shader groups' chunk IDs (12 each), shader map entries {u32 first index, u32 shader count},
    shader entries (u64: frequency in bits 0-3, group in 4-33, offset in the group's decoded bytes from bit 34), group entries {u32 first index, u32 shader count, u32 raw size, u32 stored size},
    shader indices (u32): each a u32 count and its elements. Each group is one ShaderCode chunk holding its shaders end to end, Oodle-compressed as a whole when its stored size is below its raw
    size (FINAL FANTASY RESONANCE: 5,919 groups of 74,244 shaders); a shader runs to the next shader's offset in its group, or to the group's end. chunk(chunk ID) → (container, index) looks a
    group up in every container under the RomFS: a patch container's library lists the groups it did not change from the base container's"""
    r = R(data, what=f'{toc.path}: shader library chunk {i}')
    if r.take('<I') != 1: raise ValueError(f'{toc.path}: shader library chunk {i} is not version 1')
    maph = r.raw(20 * r.take('<I')); nsh = r.take('<I'); shh = r.raw(20 * nsh)
    gids = [r.raw(12) for _ in range(r.take('<I'))]
    maps = [r.take('<II') for _ in range(r.take('<I'))]
    n = r.take('<I'); ents = r.array('Q', n)
    groups = [r.take('<IIII') for _ in range(r.take('<I'))]
    idx = r.array('I', r.take('<I'))
    if r.o != len(r.b) or n != nsh or len(gids) != len(groups): raise ValueError(f'{toc.path}: shader library chunk {i} does not parse')
    return maph, shh, maps, ents, idx, list(zip(gids, groups))

def io_group(toc, g, group, ents, idx, decode, chunk):
    gid, (first, count, raw, stored) = group
    owner = chunk(gid) if chunk else (toc, toc.index.get(gid))
    if not owner or owner[1] is None: raise ValueError(f'{toc.path}: shader group {g} ({gid.hex()}) is in no container under the RomFS')
    data = owner[0].read(owner[1], decode)
    if len(data) != stored: raise ValueError(f'{toc.path}: shader group {g} is {len(data)} bytes, its entry says {stored}')
    if first + count > len(idx): raise ValueError(f'{toc.path}: invalid shader group {g}')
    offsets = sorted((ents[s] >> 34, s) for s in idx[first:first + count])
    ranges = [(at, end, s) for (at, s), (end, _) in zip(offsets, offsets[1:] + [(raw, None)])]
    for at, end, s in ranges:
        if (ents[s] >> 4) & 0x3fffffff != g or not at < end <= raw:
            raise ValueError(f'{toc.path}: shader {s} has an invalid range or group')
    if stored < raw:
        import lz4.block
        candidate = None
        if raw <= min(LZ4_RATIO * stored, 1 << 28):
            try: candidate = lz4.block.decompress(data, uncompressed_size=raw)
            except lz4.block.LZ4BlockError: pass
        if candidate is not None and len(candidate) == raw and ranges and ranges[0][0] == 0 and all(
                lslg(record) or sage_record(record) for at, end, _ in ranges for record in [candidate[at:end]]):
            data = candidate
        else: data = decode(data, raw)
    if len(data) != raw: raise ValueError(f'{toc.path}: invalid shader group {g} size')
    for at, end, s in ranges: yield s, ents[s] & 15, data[at:end]

def io_archive(toc, i, decode, chunk=None):
    maph, shh, maps, ents, idx, groups = io_tables(toc, i, toc.read(i, decode))
    n = len(ents)
    code = [None] * n
    for g, group in enumerate(groups):
        for s, _, record in io_group(toc, g, group, ents, idx, decode, chunk): code[s] = record
    if any(c is None for c in code): raise ValueError(f'{toc.path}: {sum(c is None for c in code)} shaders in no group')
    out, off = bytearray(struct.pack('<II', ARCHIVE_VERSION, len(maph) // 20) + maph + struct.pack('<I', n) + shh + struct.pack('<I', len(maps))), 0
    for a, c in maps: out += struct.pack('<IIII', a, c, 0, 0)
    out += struct.pack('<I', n)
    for e, c in zip(ents, code): out += struct.pack('<QIIB', off, len(c), len(c), e & 0xF); off += len(c)
    out += struct.pack('<I', 0) + struct.pack(f'<I{len(idx)}I', len(idx), *idx)
    return bytes(out) + b''.join(code)

def mount_order(path):
    """A container's place in the mount stack: the game's container first, then the numbered patch chunks in order. A chunk ID that two containers both have resolves to the later container, as in
    the engine: the update's Glow-Switch_0_P.utoc (LEGO Horizon Adventures) carries the shader libraries' full tables with the base container's Glow-Switch.utoc, and lists the groups it did not
    change with that container's chunk IDs"""
    m = re.search(r'(?:_(\d+))?_P\.(?:utoc|pak)$', os.path.basename(path), re.IGNORECASE)
    return (1, int(m.group(1) or 0), path) if m else (0, 0, path)

def read_tocs(paths, *, strict):
    """Mount the listed containers, distinguishing an unrelated file from an unreadable container."""
    out = []
    for path in paths:
        try: out.append(Toc(path))
        except NotContainer: continue
        except (OSError, ValueError, IndexError, struct.error) as e:
            if strict: raise ValueError(f'{path}: {e}') from e
    return sorted(out, key=lambda t: mount_order(t.path))

def io_tocs(romfs):
    paths = (os.path.join(dp, f) for dp, _, fs in os.walk(romfs) for f in fs if f.endswith('.utoc'))
    return read_tocs(paths, strict=False)

def io_shader_tocs(romfs):
    """The IoStore containers under the RomFS that hold Unreal Engine 5 shader libraries"""
    return [t.path for t in io_tocs(romfs) if t.of_type(IO_SHADER_LIBRARY)]

def archive_names(romfs):
    """The shader code archive names ("ShaderArchive-<library>-<format>") the RomFS's manifests list (Unreal's Manifest_UFSFiles_<platform>.txt)"""
    import re
    names = set()
    for f in os.listdir(romfs):
        if f.startswith('Manifest_') and f.endswith('.txt'):
            names |= set(re.findall(r'(ShaderArchive-[\w-]+?)\.ushaderbytecode', open(os.path.join(romfs, f), encoding='utf-8', errors='replace').read()))
    return sorted(names)

def paks(romfs):
    """Every pak under the RomFS"""
    return sorted(os.path.join(dp, f) for dp, _, fs in os.walk(romfs) for f in fs if f.endswith('.pak'))

def inline_in_containers(path):
    """Whether the containers in a pak's folder hold its cooked packages with their shaders inline: export bundles, the only part shader_split.py ue_legacy_jobs reads and only from this folder, and
    no shader libraries, which every Unreal Engine 5 container with shared shader code has beside its export bundles (FINAL FANTASY RESONANCE)"""
    folder = os.path.dirname(os.path.abspath(path))
    tocs = [t for t in io_tocs(folder) if os.path.dirname(t.path) == folder]
    return any(t.export_bundles() for t in tocs) and not any(t.of_type(IO_SHADER_LIBRARY) for t in tocs)

def inline_shaders(path, key=None, *, hidden=None):
    """Whether a pak keeps its shaders inline in its cooked packages rather than in shader code archives: versions 4, 7 and 8 default to inline. Versions 5, 6 and 9 also check for
    shared archives, and version 9 needs cooked packages to count as inline. A version 11 pak whose directory index
    names no .ushaderbytecode and either cooked packages (.uexp; OCTOPATH TRAVELER II: bShareMaterialShaderCode off) or the global shader cache with the cooked packages in the containers beside the pak
    (inline_in_containers; Mario & Luigi: Brothership and Yoshi and the Mysterious Book: the same setting with IoStore on). FINAL FANTASY RESONANCE's pak names the global shader cache too, but its
    shaders are in its container's shader libraries (neither counts). An encrypted index is read with key, main's (Keys; Octopath Traveler 0's holds the archives, DRAGON BALL Sparking! ZERO's
    pakchunk0-Switch.pak the global shader cache, its cooked packages in the encrypted containers beside it); without a key it counts as one with archives, as before keys were tried here.
    None: the pak names no file, so it holds neither (the empty pakchunk1-17-Switch.pak beside Sparking! ZERO's containers, mount point "/")"""
    with open(path, 'rb') as f:
        enc, _, _, _, ver = footer(f)
        if ver in (4, 7, 8): return True
        if enc and not key: return ver in (5, 6)
    pak = Pak(path, key)
    with pak.f:
        names = pak.files
        if hidden is not None:
            if hidden:
                names = [n for n in names if posixpath.normpath(pak.mount + n) not in hidden]
            hidden.update(posixpath.normpath(pak.mount + n) for n in pak.deleted)
        if any(n.lower().endswith('.ushaderbytecode') for n in names): return False
        if ver in (5, 6) or any(n.lower().endswith('.uexp') for n in names): return True
        if ver == 9 or not pak.files: return None
        if any('GlobalShaderCache-' in n for n in names) and inline_in_containers(path): return True
        if len(names) < len(pak.files) and not io_shader_tocs(os.path.dirname(path)): return None
        return False

def unreal_paks(romfs, inline=None, mains=()):
    """The paks under the RomFS that Unreal wrote (its magic in the footer; inline None = any, True = those whose shaders are inline in the cooked packages, False = those with shader code
    archives, inline_shaders; a pak that names no file is neither): the NSP script decodes the shader code archives (decode_ue_shaders); shader_split.py reads the inline ones file by file
    (ue_legacy_jobs). mains: the ExeFS mains whose key opens an encrypted index (Keys); a pak no key opens is read as inline_shaders reads one without a key"""
    return sorted(pak_paths(paks(romfs), inline, Keys(mains) if mains else None, strict=False))

def pak_paths(paths, inline, keys, *, strict):
    """Classify paks for profile discovery and the desktop predecode check."""
    hidden = set()
    for p in sorted(paths, key=mount_order, reverse=True):
        try:
            try: k = keys(p) if keys else None
            except NotContainer: raise
            except (OSError, ValueError, struct.error):
                if strict: raise
                k = None
            inl = inline_shaders(p, k, hidden=hidden)
        except UnknownPakFooter as e:
            print(f'[RED] {p}: the Unreal pak cannot be read ({e}); its shaders are left out', flush=True)
            continue
        except NotContainer: continue
        except (OSError, ValueError, IndexError, struct.error) as e:
            if strict: raise ValueError(f'{p}: {e}') from e
            if not isinstance(e, OSError): print(f'[RED] {p}: the Unreal pak cannot be read ({e}); its shaders are left out', flush=True)
            continue
        if inline is None or inl == inline: yield p

def io_libraries(tocs):
    """Winning library chunks and the lookup for their groups, including groups supplied by a different patch."""
    if not any(t.of_type(IO_SHADER_LIBRARY) for t in tocs): return
    # Chunk ID → (container, index), newest container first: a patch container's library lists the shader groups it did not change with the base container's chunk IDs
    chunk = {}
    for t in reversed(tocs):
        for k, c in enumerate(t.ids): chunk.setdefault(c, (t, k))
    seen = set()
    for t in reversed(tocs):
        for i in t.of_type(IO_SHADER_LIBRARY):
            if t.ids[i] in seen: continue   # a library the patch container replaces: its chunk ID is the same, and its tables are the current ones
            seen.add(t.ids[i])
            yield t, i, chunk.get

def pak_libraries(paths, keys, taken, *, strict):
    """Resolve shared members by mounted path before either reader opens their data."""
    winners = {}
    for path in sorted(paths, key=mount_order):
        try: pak = Pak(path, keys(path))
        except NotContainer: continue
        except (OSError, ValueError, IndexError, struct.error) as e:
            if strict: raise ValueError(f'{path}: {e}') from e
            continue
        for member in pak.files:
            if member.lower().endswith('.ushaderbytecode'):
                winners[posixpath.normpath(pak.mount + member)] = (pak, member)
        for member in pak.deleted:
            winners.pop(posixpath.normpath(pak.mount + member), None)
        if pak.files and not pak.deleted and all(member.lower().endswith('.ushaderbytecode') for member in pak.files):
            taken.add(path)   # mixed paks still need the ordinary scanner at the original physical offsets
    # Keep the desktop job's order for distinct members.
    return sorted(winners.values(), key=lambda v: (v[0].path, v[1]))

def mounted_libraries(romfs, tocs, paths, keys, taken, *, strict):
    names = archive_names(romfs) if tocs else []
    entries = [(io_library_name(t, i, names) + '.ushaderbytecode', t.ids[i].hex(), (t, i, lookup))
               for t, i, lookup in io_libraries(tocs)]
    for pak, member in pak_libraries(paths, keys, taken, strict=strict):
        entries.append((os.path.basename(member), posixpath.normpath(pak.mount + member), (pak, member)))
    counts = collections.Counter(name.casefold() for name, _, _ in entries)
    result, used = {}, set()
    for name, identity, source in entries:
        if counts[name.casefold()] > 1:
            name = 'ShaderArchive-' + hashlib.sha256(identity.encode()).hexdigest() + '.ushaderbytecode'
        if name.casefold() in used: raise ValueError(f'{romfs}: ambiguous shader archive {name}')
        used.add(name.casefold())
        result[name] = source
    return result


def source_digest(romfs, source, groups):
    """Fingerprint the selected physical shader bytes without decrypting or decoding them."""
    h = hashlib.sha256()
    def field(*v): h.update(json.dumps(v, separators=(',', ':')).encode() + b'\0')
    owner, index = source[:2]
    if len(source) == 2:
        e = owner.entry(index)
        field(os.path.relpath(owner.path, romfs).replace(os.sep, '/'), posixpath.normpath(owner.mount + index), e)
        for off, size in e['blocks'] if e['method'] else [(owner.header_size, e['size'])]:
            owner.f.seek(e['off'] + off)
            left = (size + 15) & ~15 if e['encrypted'] else size
            while left:
                data = owner.f.read(min(left, 1 << 20))
                if not data: raise ValueError(f'{owner.path}: truncated {index}')
                h.update(data)
                left -= len(data)
    else:
        def add(t, i):
            field(os.path.relpath(t.path, romfs).replace(os.sep, '/'), t.ids[i].hex(), t.ranges[i], t.encrypted, t.guid.hex(), t.block_size, t.methods)
            for k in t.chunk_blocks(i):
                field(t.blocks[k])
                h.update(t.stored_block(k))
        add(owner, index)
        for gid in groups:
            pair = source[2](bytes.fromhex(gid))
            if pair is None: return None   # a former supplier left the mount
            add(*pair)
    return h.hexdigest()


ARCHIVE_CHUNK = 1 << 20  # also a multiple of the AES block size for stored pak members

# The 74,244 records of the 707 MB decoded libraries average about 10 KB.
MAX_SHADER_RECORD = 8 << 20

def shader_entry(b, at, what, i):
    off, size, raw, fr = struct.unpack_from('<QIIB', b, at)
    if max(size, raw) > MAX_SHADER_RECORD:
        raise ValueError(f'{what}: shader {i} exceeds the {MAX_SHADER_RECORD}-byte record limit (stored {size}, decoded {raw})')
    return off, size, raw, fr

def _write_archive(src, b, entries, code, out, what, decode):
    """Write rows in entry order, including repeated extents, then rewrite their offsets."""
    out.seek(code)
    for i, at in enumerate(entries):
        off, size, raw, _ = shader_entry(b, at, what, i)
        if size and off + size > len(b) - code: raise ValueError(f'{what}: shader {i} ends early')
        if size: src.seek(code + off)
        record = src.read(size)
        if size != raw:
            record = decode(i, record, raw)
            if record is None: return False
        out.write(record)

    out.seek(0)
    src.seek(0)
    for at in range(0, code, ARCHIVE_CHUNK):
        out.write(src.read(min(ARCHIVE_CHUNK, code - at)))
    out.seek(entries.start)
    offset = 0
    for at in entries:
        _, _, raw, fr = struct.unpack_from('<QIIB', b, at)
        out.write(struct.pack('<QIIB', offset, raw, raw, fr))
        offset += raw
    return True

def _pak_archive(pak, path, target, recs, requests, decode):
    """Spool the member in the work directory. Only the tables use the mapping;
    payload reads use the file so a scan need not keep all its pages resident."""
    what = f'{pak.path}: {path}'
    with tempfile.TemporaryDirectory(dir=os.path.dirname(target)) as tmp:
        original = os.path.join(tmp, 'original')
        decoded = os.path.join(tmp, 'decoded')
        with open(original, 'wb') as out:
            pak.copy_to(path, out, decode=decode)
        chosen, how, compressed = original, '', 0
        with open(original, 'rb') as src, mapped_bytes(src) as b:
            tables, code = archive_layout(b, what)
            entries = tables[3]
            for i, at in enumerate(entries):
                off, size, raw, _ = shader_entry(b, at, what, i)
                if size and off + size > len(b) - code: raise ValueError(f'{what}: shader {i} ends early')
                compressed += size != raw
            if compressed:
                with open(decoded, 'wb') as out:
                    if _write_archive(src, b, entries, code, out, what, lambda i, data, raw: lz4_shader(data, raw, nvn2=False)):
                        chosen, how, compressed = decoded, 'LZ4', 0
                if compressed:
                    how = 'Oodle'
                    for i, at in enumerate(entries):
                        off, size, raw, _ = struct.unpack_from('<QIIB', b, at)
                        if size != raw:
                            if size: src.seek(code + off)
                            requests.write(struct.pack('<II', size, raw))
                            requests.write(src.read(size))
                            recs.append((os.path.basename(target), i))
        os.replace(chosen, target)
    return len(entries), compressed, how


def job(romfs, main_nso, work, decode=None, pak_decode=None):
    """The shader code archives of every pak under the RomFS into <work>/archives, and one Oodle job (<work>/oodle.job) of every compressed shader in them; <work>/job.json lists them.
    The shader libraries of IoStore containers (Unreal Engine 5.6, FINAL FANTASY RESONANCE: no archive in the pak) go there already decoded: their container blocks and shader groups are
    Oodle-compressed, two layers, so they need decode (OodleHost: the game's decoder over a pipe) rather than the job"""
    os.makedirs(os.path.join(work, 'archives'), exist_ok=True)
    keys = Keys([main_nso]); listing, recs = [], []
    tocs = io_tocs(romfs)
    libs = [t for t in tocs if t.of_type(IO_SHADER_LIBRARY)]
    if libs and not decode: raise ValueError(f'{libs[0].path}: IoStore shader libraries need the game\'s decoder (decode)')
    sources = mounted_libraries(romfs, tocs, paks(romfs), keys, set(), strict=True)
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        job_path = os.path.join(tmp, 'oodle.job')
        with open(job_path, 'wb') as requests:
            requests.write(struct.pack('<II', JOB_MAGIC, 0))
            for name, source in sources.items():
                p, path = source[:2]
                if len(source) == 3:
                    groups = []
                    def lookup(gid):
                        groups.append(gid.hex())   # noqa: B023  # called within this iteration
                        return source[2](gid)   # noqa: B023  # called within this iteration
                    b = io_archive(p, path, decode, lookup)
                    open(os.path.join(work, 'archives', name), 'wb').write(b)
                    listing.append(dict(name=name, pak=os.path.relpath(p.path, romfs), path=f'chunk {p.ids[path].hex()}', shaders=len(archive(b)['shaders']),
                                        compressed=0, compression='IoStore, decoded', groups=groups, source=source_digest(romfs, source, groups)))
                    continue
                n, compressed, how = _pak_archive(p, path, os.path.join(work, 'archives', name), recs, requests, pak_decode)
                listing.append(dict(name=name, pak=os.path.relpath(p.path, romfs), path=path, shaders=n, compressed=compressed, compression=how, groups=[], source=source_digest(romfs, source, [])))
            requests.seek(4)
            requests.write(struct.pack('<I', len(recs)))
        os.replace(job_path, os.path.join(work, 'oodle.job'))
    with open(os.path.join(work, 'job.json'), 'w') as f:
        json.dump(dict(archives=listing, records=recs), f, indent=1)
    return listing, len(recs)

def _finish_lz4(path, target, shaders):
    """Verify the job's packed sequence of decoded rows and hash it as it is copied."""
    digest = hashlib.sha256()
    with open(path, 'rb') as src, mapped_bytes(src) as b:
        tables, code = archive_layout(b, path)
        if len(tables[3]) != shaders: raise ValueError(f'{path}: shader count differs from the job')
        end = code
        for i, at in enumerate(tables[3]):
            off, size, raw, _ = shader_entry(b, at, path, i)
            if code + off != end or size != raw: raise ValueError(f'{path}: invalid decoded shader entry')
            end += size
        if end != len(b): raise ValueError(f'{path}: decoded archive length differs from its entries')
        with open(target, 'xb') as f:
            while chunk := src.read(ARCHIVE_CHUNK):
                digest.update(chunk)
                f.write(chunk)
    return digest.hexdigest()

def _finish_archives(work, stage, meta, results):
    records = iter(meta['records'])
    if results and results.read(8) != struct.pack('<II', OUT_MAGIC, len(meta['records'])):
        raise ValueError('the job output does not match the job')
    stamps = {}
    for x in meta['archives']:
        name = x['name']
        if os.path.basename(name) != name or not name.lower().endswith('.ushaderbytecode') or name in stamps:
            raise ValueError(f'invalid archive name in job: {name}')
        path = os.path.join(work, 'archives', name)
        target = os.path.join(stage, name)
        if x.get('compression') == 'LZ4':
            decoded = _finish_lz4(path, target, x['shaders'])
        else:
            def result(i, _stored, raw, name=name):   # name bound now (ruff B023); called within this archive's _write_archive
                if not results or next(records, None) != [name, i] or results.read(4) != struct.pack('<I', raw) or not raw:
                    raise ValueError(f'{name}: shader {i} was not decoded to its declared size')
                record = results.read(raw)
                if len(record) != raw: raise ValueError(f'{name}: decoded shader {i} ends early')
                return record
            with open(path, 'rb') as src, mapped_bytes(src) as b, open(target, 'x+b') as f:
                tables, code = archive_layout(b, name)
                if len(tables[3]) != x['shaders']: raise ValueError(f'{name}: shader count differs from the job')
                _write_archive(src, b, tables[3], code, f, name, result)
                f.seek(0)
                decoded = hashlib.file_digest(f, 'sha256').hexdigest()
        stamps[name] = dict(source=x['source'], groups=x['groups'], decoded=decoded)
    if next(records, None) is not None or results and results.read(1):
        raise ValueError('the job output has unconsumed records')
    with open(os.path.join(stage, 'sources.json'), 'w') as f:
        json.dump(stamps, f)
    return list(stamps)

def _publish_archives(stage, out, names):
    # Readers also open archives by their flat names. Switch the directory containing
    # those names and sources.json in a single rename.
    if not os.listdir(out):
        if os.name == 'nt': os.rmdir(out)   # Windows cannot rename a directory over an empty one.
        os.replace(stage, out)
        return
    managed = set(names)
    previous = os.path.join(out, 'sources.json')
    if os.path.isfile(previous):
        with open(previous) as f:
            managed.update(name for name in json.load(f) if name.lower().endswith('.ushaderbytecode'))
    managed.add('sources.json')
    managed.update(name + '.partial' for name in tuple(managed))
    managed.add('stamp')
    with os.scandir(out) as entries:
        for entry in entries:
            if not entry.is_file() or entry.name not in managed:
                raise ValueError(f'{out}: cannot replace archive directory containing {entry.name}')
    if os.name != 'posix': raise OSError('atomic archive directory exchange is unavailable on this platform')
    libc = ctypes.CDLL(None, use_errno=True)
    paths = os.fsencode(stage), os.fsencode(out)
    if hasattr(libc, 'renamex_np'):
        rc = libc.renamex_np(*paths, 2)   # RENAME_SWAP
    elif hasattr(libc, 'renameat2'):
        rc = libc.renameat2(-100, paths[0], -100, paths[1], 2)   # AT_FDCWD, RENAME_EXCHANGE
    else:
        raise OSError('atomic replacement of an existing archive directory is unavailable')
    if rc:
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err), out)

def finish(work, out):
    """Stage and validate all archives and their manifest before publishing the directory."""
    with open(os.path.join(work, 'job.json')) as f: meta = json.load(f)
    out = os.path.realpath(out)
    os.makedirs(out, exist_ok=True)
    parent = os.path.dirname(out)
    prefix = '.uepak-' + hashlib.sha256(os.fsencode(out)).hexdigest()[:16] + '-'
    with ExitStack() as stack:
        if os.name == 'posix':
            import fcntl
            # A process death releases this lock. Only reap staging owned by this
            # destination, including an old generation left just after the swap.
            fd = os.open(parent, os.O_RDONLY)
            stack.callback(os.close, fd)
            fcntl.flock(fd, fcntl.LOCK_EX)
            with os.scandir(parent) as entries:
                for entry in entries:
                    if (entry.name.startswith(prefix) and entry.is_dir(follow_symlinks=False)
                            and os.path.isfile(os.path.join(entry.path, '.uepak-stage'))):
                        shutil.rmtree(entry.path)
        tmp = stack.enter_context(tempfile.TemporaryDirectory(prefix=prefix, dir=parent))
        with open(os.path.join(tmp, '.uepak-stage'), 'xb'): pass
        stage = os.path.join(tmp, 'archives')
        os.mkdir(stage)
        results = stack.enter_context(open(os.path.join(work, 'oodle.job.out'), 'rb')) if meta['records'] else None
        names = _finish_archives(work, stage, meta, results)
        _publish_archives(stage, out, names)
    return names

def lslg(s):
    """A decoded Switch shader (LSLG): 'LSLG', a stage tag (SV vertex, SP pixel, SC compute, ...), a header with the shader's source name, then u32 code length, the code area,
    u32 control length and the control section (0x880 bytes), and a short tail (24 or 29 bytes). → (tag, control section, code area), or None if the layout differs"""
    if s[:4] != b'LSLG': return None
    k = s.find(b'\x34\x12\x76\x98')
    if k < 8 or k + 0x708 > len(s): return None
    nctl, ncode = struct.unpack_from('<I', s, k - 4)[0], struct.unpack_from('<I', s, k + 0x704)[0]
    c = k - 4 - ncode
    if c < 4 or struct.unpack_from('<I', s, c - 4)[0] != ncode or k + nctl > len(s): return None
    return s[4:6].decode('latin1'), s[k:k + nctl], s[c:c + ncode]

CTL_NVN2 = b'\x34\x12\x76\x98\xc9\0\0\0'
def sage_record(s):
    """A decoded Switch 2 shader (Unreal Engine 5.4's SP_GLSL_SAGE, Yoshi and the Mysterious Book): a 0x3e-byte header with no magic, u32 name length, the name ("Global/<type>/0:/Engine/Private/<file>.usf|<entry>"),
    u32 code length, the code area (Ampere), u32 control length, the control section (an NVN2 one, version 0xc9) and a tail of 12 bytes. → (name, control section, code area), or None if the layout differs"""
    k = s.find(CTL_NVN2)
    if k < 12 or k + 0x48 > len(s): return None
    nctl, ncode = struct.unpack_from('<I', s, k - 4)[0], struct.unpack_from('<I', s, k + 0x44)[0]
    c = k - 4 - ncode
    if c < 4 or struct.unpack_from('<I', s, c - 4)[0] != ncode or k + nctl > len(s): return None
    return bytes(s[:c - 4]).rstrip(b'\0').rsplit(b'\0', 1)[-1].decode('latin1'), s[k:k + nctl], s[c:c + ncode]

OODLE_BLOCK = re.compile(b'\x8c[\x06\x0a\x0b\x0c]')   # the first bytes of a stream: Kraken, Mermaid, Selkie, Leviathan
# Positive little-endian int32 up to 2**20. Search in C, including unaligned
# counts. Jump over the code bytes once a complete table has been recognized.
SHADER_COUNT = re.compile(rb'(?!\0{4})..[\x00-\x10]\x00', re.DOTALL)

def shader_counts(d, pos, anchored):
    """The places of d from pos where a table's second count can stand, in order. Ordinary export data is full of small numbers (1.5 million candidates in 12 MB), and each one
    cost a search and a comparison in Python: most of a Prepare of Stellar Blade (issue 13). Unless the table may be the anchored one, whose damage is reported, the first row's
    length must follow the count, not 0 and inside d: its high bytes are 0. A match takes no bytes, so places one byte apart are all seen"""
    top = min(4, (len(d).bit_length() + 7) // 8)
    row = b'' if anchored else rb'(?!\0{4})' + b'.' * top + rb'\0' * (4 - top)
    for m in re.compile(rb'(?=(?!\0{4})(..[\x00-\x10]\x00)' + row + b')', re.DOTALL).finditer(d, pos): yield m.start(), m[1]

def shader_map_entries(d, proved=None, start=0, *, declared=None):
    """FShaderMapResourceCode: two equal counts around the hashes, then
    {length, code, raw size, frequency} rows. proved(rows) checks the readable prefix.
    A rejected candidate may contain a real table."""
    out, pos = [], start + 24
    for at, word in shader_counts(d, pos, declared in ('shader', 'global')):
        if at < pos: continue   # inside a table taken already
        count = int.from_bytes(word, 'little')
        first = at - 20 * count - 4
        if first < start or count > 1 << 20 or d[first:first + 4] != word: continue
        pos = at + 1
        rows, p = [], at + 4
        for _ in range(count):
            if p + 4 > len(d): break
            n = int.from_bytes(d[p:p + 4], 'little'); q = p + 4 + n
            if not 1 <= n or q + 5 > len(d): break
            raw, f = int.from_bytes(d[q:q + 4], 'little'), d[q + 4]
            if not n <= raw <= 1 << 28 or f > 15: break
            rows.append((p + 4, n, raw, f)); p = q + 5
        anchored = first == start and declared in ('shader', 'global')
        # Counts and a codec signature can coincide inside ordinary export data.
        # A rejected candidate must leave even its own payload open to the scan.
        if len(rows) == count:
            if proved is None or proved(rows):
                out.extend(rows)
                pos = p
            elif anchored and p == len(d) and rows[0][1] < rows[0][2]:
                code, stored, raw, _ = rows[0]
                raise ValueError(f'unreadable compressed shader row at {code:#x} ({stored} stored bytes, {raw} expected)')
        elif anchored or proved and proved(rows):
            raise ValueError(f'incomplete shader table at {first:#x} ({len(rows)} of {count} rows)')
    return out

if __name__ == '__main__':
    try:
        cmd = sys.argv[1] if len(sys.argv) > 1 else ''
        if cmd == 'list':
            p = Pak(sys.argv[2], Keys([sys.argv[3]])(sys.argv[2]))
            with open(sys.argv[4], 'w') as f:
                f.write('path\traw\tstored\tmethod\tencrypted\tblocks\n')
                for path in sorted(p.files):
                    e = p.entry(path); f.write(f"{path}\t{e['raw']}\t{e['size']}\t{e['method'] or 'none'}\t{e['encrypted']}\t{len(e['blocks'])}\n")
            used = sorted({p.entry(x)['method'] for x in p.files} - {''})
            print(f'pak version {p.version}, mount {p.mount}, {len(p.files)} files, compression {used}')
        elif cmd == 'job':
            dec = OodleHost(*sys.argv[5:7]) if len(sys.argv) > 6 else None
            try: listing, n = job(*sys.argv[2:5], decode=dec, pak_decode=dec)
            finally:
                if dec: dec.close()
            for x in listing: print(f"{x['name']}: {x['shaders']} shaders, {x['compressed']} compressed")
            print(f'{n} records in {os.path.join(sys.argv[4], "oodle.job")}')
        elif cmd == 'finish':
            print('decoded:', ', '.join(finish(*sys.argv[2:4])))
        else: sys.exit(__doc__ or 'usage: uepak.py list | job | finish (see the header)')
    except ValueError as e: sys.exit(f'[RED] {e}')   # a damaged main (nso.Error), pak or archive
