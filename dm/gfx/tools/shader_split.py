#!/usr/bin/env python3
# All of Mario's shaders → the "package directory" dmsh_build.py understands + the shader map + the translation query answer table (thread group / shared memory of compute shaders).
# Sources (a full scan, not relying on file names): every file under RomFS (a zstd file is decompressed first, whatever its name: Mario's .zs, Paper Mario: The Thousand-Year Door's .zst; Yaz0 is decompressed, SARC is expanded member by member) and ExeFS main (NSO, lz4-decompressed), looking for
#   · BNSH ('BNSH\0\0\0\0', carried by bfsha / particle effect esetb / UI layout blarc / embedded in main):
#       +0x60 grsc block; +0x7c variation count u32; +0x80 variation table pointer (pointers are relative to the BNSH start). A variation is 0x40 bytes; the binary program is at +0x10;
#       the binary program has 6 stage pointers from +0x08: vertex, hull, domain, geometry, pixel, compute; the stage code descriptor has +0x08 control pointer, +0x10 code area pointer, +0x18 code area length, +0x1c control length.
#   · BAHS (agl's sharcb: the agl / gsys resource packs, GameAglShader in the Secred pack): file header +0x1c code region start, +0x18 code region length;
#       each binary entry in the table area is 16 bytes {code offset (relative to the code region, 0x100-aligned), 0, control length 0x880 / 0x88c (3D World 0x848), signed offset of the control relative to this entry's address}.
#       Control sections are shared between programs, so pairing goes by entry, never by finding code from a control; entries are recognized by a triple check of "control magic + code magic + consistent lengths".
#   · Unity (UnityFS bundles and the serialized files under Data, read by unityfs.py): the Switch subprograms of each Shader object; the program code = a 0x60 header + one block per stage.
#       The header is 4 i32 ×6 arrays indexed by NVN stage (0 vertex 1 pixel 2 geometry 3 hull 4 domain 5 compute): [0] unused (0 or a scratch size), [1] block offset (from +0x60, -1 = no such stage), [2] control length, [3] code length;
#       block = control section + code area. A program's vertex / pixel stages form a pair. The game's own serialized files (data.unity3d, unity default resources) carry no type trees and borrow the bundles' Shader type tree of the same hash (second pass),
#       or take the layout unityfs.py has for that hash (KNOWN_TREES) when no bundle has one (Brain Memory Training Academy, Unity 2022.3: no bundles at all)
#       Before 2019.3 (Cuphead, Unity 2017.4; found by armyja, GitHub pull request #2) a subprogram holds one stage: program code = a 0x10 header {?, ?, control length, code length} + control section
#       + code area, and the stage is not in the code but in the Shader's m_ParsedForm (unity_stages). Its pass's pixel-input cover supplies the vertex padding pairs (unity_pass_pairs)
#       Unity 2022 (Ace Attorney Investigations Collection, 2022.3) keeps the 0x60 header in the program code, but the blob also holds parameter entries, which unity_code_blobs leaves out
#       A game's own GLSLC outputs in a TextAsset are read too (FINAL FANTASY CRYSTAL CHRONICLES Remastered Edition, Unity 2018.4: shader.switch.vfxsb, unity_text_glslc)
#   · MSHD (MercurySteam, Metroid Dread system/shd/*.bshdat): each stage = a control section (+0x20 = control length; sometimes a small compiler option table follows) + the code area starting at the next code header;
#       NV assembly text follows the first 0x880 bytes of the control section, and SASS disassembly text follows the code area. All 478 files hold "vertex, pixel" in pairs (1, 2 or 4 pairs), paired two by two in order
#   · G2S (Koei Tecmo's KTGL, Hyrule Warriors: Age of Calamity): GLSLC compiler outputs inside the IDRK entries of the RDB data files (zlib in chunks), see idrk_shaders;
#       ROMANCE OF THE THREE KINGDOMS 8 REMAKE's newer RDB keeps them in .fdata files (a PDRK header, then IDRK entries of zlib or LZ4 chunks)
#   · SPKG (the older KTGL of Fire Emblem: Three Houses): shader packages of G2S containers, loose and inside the LINKDATA archive DATA0.bin / DATA1.bin, see kt_shaders and linkdata_jobs
#   · SDF (Capcom's RE Engine, Monster Hunter Rise): shader definitions inside the PAK archives (KPKA, entries zstd / deflate compressed), only the newest copy of each path, see kpka_jobs and sdf_shaders
#   · Trinity packs (Game Freak, Pokémon Legends: Z-A): BNSH inside the files of arc/data.trpfs (Oodle Mermaid, decoded by the game's own decoder in the Mac host), see trpfs_jobs and trinity_shaders
#   · SPK (Capcom's MT Framework, The Great Ace Attorney Chronicles): the shader package inside an ARC archive (zlib entries), code area + control section per shader, see mtarc_members and mtspk_shaders
#   · BEA (NintendoWare Bezel Engine archives, Big Brain Academy: Brain vs. Brain): BNSH in the .bfsha entries of the archives (zstd entries), see bea_members
#   · MGFX (MonoGame effects, Celeste, Bastion): the effects in its XNB files and SpriteBatch's in main, each shader a control section and a code area (version 5: a whole GLSLC output), see mgfx_effect
#   · dvdbnd (FromSoftware, Dark Souls Remastered): GLSLC outputs in the BND3 archives (DCX zlib entries) of the .bdt files, indexed by the .bhd5 beside each, see bhd5_entries and bdt_shaders
#   · data.arc (Super Smash Bros. Ultimate, smash_arc.py): GLSLC outputs in its SSBH shader databases and BNSH in its effects and UI layouts, each of its current files (zstd) scanned, see smash_arc_jobs
#   · PKZ (PlatinumGames, Bayonetta 3): shader objects (VSO / PSO / CSO / HSO / DSO, a control section and a code area each) in the DAT archives of the PKZ entries (Oodle Kraken, decoded by the
#       game's own decoder in the Mac host), see pkz_entries, pgdat_members and pg_shader
#   · CRA (Camelot, Mario Tennis Fever): BNSH in the FSHA, VFXB and SARC members of the NARC containers in rom:/42, its files scrambled and listed only in the NRO the game decodes at run time, see cra.py and cra_jobs
#   · CPK (CRI's file system, Bayonetta 2): BNSH files ('.vso' / '.pso') in the PlatinumGames DAT archives of the CPK entries (CRILAYLA entries, cpk.py), see cpk_jobs
#       NieR:Automata's DAT members instead prefix length-delimited NVN code and control sections with a binding table (pg_sized_shader)
#   · HNSHV002 (Needle, Persona 5 Royal): NVN section descriptors in the shader containers embedded in main and the GSC files of its CPK archives, see needle_shaders
#   · GFPAK (Game Freak, Pokémon Sword, Pokémon Legends: Arceus): BNSH entries of the archives under bin/archive (Sword's LZ4; Arceus's Oodle Kraken, decoded by the game's own decoder in the Mac host), see gfpak_members
#   · DRPF (New Pokémon Snap): the entries of its 1,034 .drp files, each decrypted in one XorShift stream under a seed the entry carries (drp.py), its Oodle payload decoded by the game's own
#       decoder (oodle) and checked against its seed, then scanned like a loose file (the shaders are GLSLC outputs in the SSBH shader databases of its .nushdb entries), see the DRPF branch of scan_file_in
#   · TT Games' DAT archives (LEGO CITY UNDERCOVER): BNSH files in the .nnx_shaders resources of its RFPK-compressed files, found by the archive's index (ttdat.py), see ttdat_jobs
#   · MVGL (Media.Vision, Digimon Story Time Stranger, The Hundred Line -Last Defense Academy-): NXVS / NXFS containers in the LZ4 'shad' entries of the 64-bit archives, see mvgl_jobs and
#       nxsh_shader; the same containers inside main, see nxsh_in. The 32-bit layout (mvgl.py, Digimon Story Cyber Sleuth, an OpenGL game) is scanned as any file
#   · VFS3 (Level-5, Ni no Kuni II): GLSLC outputs in the zstd members (.vfxo / .pfxo / .gfxo / .cfxo) of its archives, see vfs3_members; NNDXDHSC (Level-5, Inazuma Eleven: Victory Road): one
#       stage per object, in its CPK members under data/nx/shader/, see nndx_shader
#   · .tfxo (Silicon Studio's YEBIS post effects, Pokémon Sword): control sections each followed by its code area, in a zlib stream in main, see tfxo_streams and tfxo_shaders
#   · control sections loose in main, in no GLSLC output or BNSH file (Advance Wars 1+2: Re-Boot Camp's Bink 2 shaders): paired with their code areas by data records or adjacency, see raw_shaders
#   · SNVN (Retro Studios, Donkey Kong Country: Tropical Freeze, Metroid Prime Remastered): zlib program records in the SNVN chunks of MaterialArchive.arc, of the MTRL resources in its
#       .pak archives and of the startup material archive LZSS-compressed in main, see rfrm_shaders and retro_main_forms
#   · BERG (Snowdrop, Mario + Rabbids Sparks of Hope): shader objects in the individually zstd-compressed records of its SDF data slices, see snowdrop_shaders
#   · bnd2 (Criterion's Bundle 2, Need for Speed: Hot Pursuit Remastered): whole GLSLC outputs in the zlib resources of SHADERS.BNDL, see bnd2_resources and bnd2_shaders
#   · Heaps (Dead Cells): whole GLSLC outputs in base64 after the GLSL of the engine's shader cache (shaders.cache.nx), inside its PAK archive, see heaps_pak_files and heaps_shaders
#   · igArchive (Vicarious Visions' Alchemy, Crash Team Racing Nitro-Fueled): whole GLSLC outputs in the shader .igz files of its .pak archives (LZMA in 0x8000-byte blocks), see iga_entries and iga_shaders
#   · Frostbite (EA SPORTS FC 27): the CompiledBytecode resources of the bundles its superbundle tables (.toc) list, in its cas files (Oodle Leviathan, decoded by the game's own decoder in the
#       Mac host), each a VNVN record with one code area and control section (frostbite.py), see frostbite_jobs and frostbite_shaders
#   · PDAT (the engine with the namespace phx, Kirby Air Riders): flatbuffer records tagged PMAP, zstd frames in the .dat archives, each holding a program's control sections and code areas, see pdat_jobs and pdat_shaders
#   · Unreal Engine 3 (Batman: Arkham Knight): shader records in its global shader cache (BMSG) and in the packages (the combined shader cache), whose compressed chunks are Oodle blocks decoded by the game's own decoder in the Mac host, see ue3_body and ue3_shaders
#   · any other container, on a provisional profile (no curated reader yet, Metroid Prime 4: Beyond's zstd SNVN records): control sections, code areas and BNSH found anywhere
#       in a file and in its zstd, LZ4, zlib and gzip streams, bounded by size, time and nesting, and a file whose reader stops read that way instead, see generic_programs
# Code area: 0x30 header + (graphics) 0x50 SPH + instructions; header magic 0x12345678 for graphics, 0x12345679 for compute. The control section starts with 0x98761234, +0x704 = code area length,
#   +0x700 = start of the c1 constant segment within the code area; for compute +0x748 thread group xyz (u32 ×3), +0x754 shared memory bytes (checked one by one against PC reflection on D2R's 22 compute shaders).
# Stage: BNSH uses the stage slot; BAHS uses bits 10..13 of SPH word 0 (1 vertex 2 hull 3 domain 4 geometry 5 pixel), and a compute header means compute.
# Key = sha256(first 0x880 bytes of the control section (its own length when control +0x20 says it is shorter, see ctl_len) + code area)[:16], the same as the host's prog_get: in this game many shaders share a control section but differ in code
#   (SecredUber's 16600 stage shaders have only 3079 distinct control sections, with 6367 cases of same control, different code), so hashing the control alone picks the wrong library.
# Output: <package dir>/<stage>_<source group>.bin, each record = 'BTCDBTCD' + header (+0x28 control length, +0x2c code length) padded to 0x38 + code area + control section, one copy per key;
#   map rows have the same columns as D2R's shader_map.tsv (column 5 records where the key first appeared); the answer table has one row per compute shader {"local", "shared"} (shared memory rounded up to 16 bytes, as D2R did).
# Usage: shader_split.py <RomFS dir> <ExeFS main> <output package dir> <output map> <output answer table> [<output pair table> [<output pipeline pair table (pso_pairs.tsv)> [<DLC RomFS dirs, comma-separated> [<capture.glslc> ...]]]]   Environment J=concurrency (default 8)
#   With an update: give RomFS and main as comma-separated lists (base game first, e.g. data/v0/RomFS,data/v327680/RomFS); the output is the union of both versions (see main())
#   Unity type trees need Unity's common string table, which is taken from the first main
#   A RomFS or main may be in a NUP file (android/NUP.md): `game.nup:update/458752/romfs` and `game.nup:update/458752/exefs/main`, read in place through romfs.py; a RomFS given
#   as `game.nup` or `game.nup:<selector>` is that package's romfs (the highest update's, else the base's, for a bare file)
#   Environment DM_SPLIT_RESUME=<dir>: the scan resumes by file (ScanCache): a split stopped part way (the phone's thermal or battery pauses, a kill, a reboot) scans again only the files it had not finished
#   Environment DM_SPLIT_TARGETED=1 (the phone's split, PackService; pack_android.py's): when each main's build is one of the profile's build rows, only the RomFS files its
#   shader_map.tsv names (a member's source: the RomFS file it is in) and its shader_files.tsv lists are scanned, and that result is kept only when its tables are the profile's
#   byte for byte; otherwise, or when the profile has no map, every file is scanned, with a 'targeted split: not taken, <why>' line (profile_files, profile_differs). The
#   outputs are the full scan's either way. With DM_SPLIT_RESUME the two scans keep their results apart (<dir>/targeted, <dir>/full), and a targeted scan that differed is
#   not tried again on the same inputs (<dir>/targeted.failed)
#   Environment DM_SPLIT_FILES=<file>: also write the RomFS files any shader was found in, first appearances or not (a profile's shader_files.tsv, from a full split)
#   Environment DM_SPLIT_SELECTED=1 (the phone's split of a profile with a selected set, PackService): the package keeps the code of only the profile's shader_seen.tsv keys and the pixel
#   shaders paired with them (what vk_android_build.py builds from a key list); every other shader's record is empty (KEEP, Shaders). The tables (shader_map.tsv ...) are those of a full split
# Memory: the shaders are deduplicated by key as they are found (Shaders), and a large compressed container is inflated into a temporary file rather than memory (idrk_shaders); a file of
#   RomFS over LARGE bytes prints 'progress: <done>/<total> <n>%' as it is read, when the scan runs in this process (J=1)
# Pair table: (vertex key, pixel key) of every BNSH variation (every Unity program); dmsh_build uses it to give vertex shaders the outputs their pixel shaders read but they do not write (see dmsh_build.py vs_pad)
import base64, collections, concurrent.futures as cf, ctypes, functools, glob, hashlib, heapq, io, itertools, json, os, pickle, posixpath, re, struct, subprocess, sys, threading, time, zlib
sys.path.insert(0, os.path.join(os.path.dirname(__file__), '../../tools'))
from typing import NoReturn
from romfs import os, open, is_image, file_identity, refresh_mounts, sequential_archive
import nup
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../games')); import game as _game
from profile_guess import glsl_sources
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import uepak
GAME = _game.load()   # the current game profile (DM_GAME, required): source group rules and the table header note
GROUPS, NOTE = GAME.pairs('shader_groups'), GAME.get('shader_note')
KEY_SKIP = tuple(int(x, 0) for x in GAME.get('shader_key_skip', '0+0').split('+'))   # control bytes the keys hash as zeros (key_ctl); dm/games/game.py checks the form
# The sources are what the game files hold, with no profile switch: GLSLC outputs in main (glslc_shaders), the outputs the game compiles at run time when a capture is there (DM_GLSLC_CAPTURE,
# hle_glslc.c), the shader code archives of Unreal paks once decoded on the Mac (uepak.py, DM_OODLE_JOB, hle_oodle.c), the NSP script deciding from the files which of these two to make; and shaders the
# host saved when the map did not have them (DM_NVN_SHDUMP, read from <version dir>/nvn_shdump or DM_NVN_SHDUMP_DIR: nvn_dumps)

CTL_MAGIC, GFX_MAGIC, CS_MAGIC = bytes.fromhex('34127698'), bytes.fromhex('78563412'), bytes.fromhex('79563412')
STAGES = ['vs', 'hs', 'ds', 'gs', 'ps', 'cs']
# An NVN2 BNSH program has stage slots past those six: 7 holds the task shader and 8 the mesh shader (The Legend of Zelda: Ocarina of Time's Model and Foliage .bfsha,
# 1,699 task and 1,739 mesh shaders; read from the six slots alone, every mesh-shaded draw was missing from the map and dropped). Slot 6 holds Nintendo Switch 2 Welcome Tour's ray tracing shader, which is left out (bnsh_shaders)
NVN2_SLOTS = [None, None, None]
SPH_STAGE = {1: 'vs', 2: 'hs', 3: 'ds', 4: 'gs', 5: 'ps'}
def sph_stage(code):
    """A graphics code area's stage from its SPH word 0: shader type in bits 10..13. Catherine: Full Body's GLSLC (SDK 8.2.1, GPU code version 1.15) writes 0 there in every vertex shader
    (word 0 = 0x0061: SPH type 1 VTG, version 3), in its shaders_binary files and in what it compiles at run time, where every other game's vertex shaders have 1 (0x0461); Ryujinx's ShaderHeader
    reads a graphics header's 0 as a vertex shader as well, so it is one here"""
    if len(code) < 0x34: return None   # shorter than the header and SPH word 0
    w = struct.unpack_from('<I', code, 0x30)[0]
    return 'vs' if (w >> 10) & 0xf == 0 and w & 0x1f == 1 else SPH_STAGE.get((w >> 10) & 0xf)
STAGE_NAME = {'vs': 'vertex', 'hs': 'hull', 'ds': 'domain', 'gs': 'geometry', 'ps': 'pixel', 'cs': 'compute', 'ts': 'task', 'ms': 'mesh'}   # shader_map.tsv column 3 (task / mesh: NVN2 only)

def red(msg) -> NoReturn: sys.exit('[RED] ' + msg)


def stage(text):
    """'stage: <text>': the phase the split is in, which Prepare's card shows after "Finding the shaders" (PackService, Job.stepNote); its progress lines then count it"""
    if _archive_progress is not None and text.startswith('reading compressed game files ('): return
    print(f'stage: {text}', flush=True)

def field(d, fmt, at, where):
    """struct.unpack_from(fmt, d, at) of a field a header or table points at: red() naming where and the offset when it is not inside d (a damaged or cut file)"""
    if not 0 <= at <= len(d) - struct.calcsize(fmt): red(f'{where}: {struct.calcsize(fmt):#x} bytes at {at:#x} lie outside the {len(d):#x} bytes there are')
    return struct.unpack_from(fmt, d, at)

def span(d, at, n, where):
    """d[at:at + n], or red() naming where when the range is not inside d (a slice would silently come out short)"""
    if not (0 <= at and 0 <= n <= len(d) - at): red(f'{where}: {n:#x} bytes at {at:#x} lie outside the {len(d):#x} bytes there are')
    return d[at:at + n]

def zstd_mod():
    """The zstd module: compression.zstd from Python 3.14, its backport before (pip install backports.zstd), the same API"""
    try: from compression import zstd
    except ImportError:
        try: from backports import zstd
        except ImportError: red(f'Python {sys.version_info[0]}.{sys.version_info[1]} has no compression.zstd (3.14+): pip install backports.zstd')
    return zstd

NVN2_KEY_CTL = 0x48
def nvn2_ctl(ctl):
    """An NVN2 (Switch 2) control section: version 0xc9 at +4, the code area's length at +0x44 (dmsh_ampere.py). +0x30 holds the section's length in BNSH files (0xd8; 0xd0 in
    effects, 0x930 / 0x338 in sead's primitive drawer) and 0 in agl's BAHS files and in memory, so the key takes the first 0x48 bytes with +0x30 as zero (the host's keys_hash)"""
    return len(ctl) >= NVN2_KEY_CTL and ctl[:4] == CTL_MAGIC and ctl[4:8] == b'\xc9\0\0\0'

def ctl_len(ctl):
    """Number of control bytes in the key: an NVN2 section's own length (+0x30; the host's keys_hash takes the same); else control +0x20 holds the section's own length. Every control section of Mario, Fire Emblem Engage, Metroid Dread and 13 Sentinels is at least 0x880 bytes, so the first 0x880 are used;
    SDK 10's Super Mario 3D World + Bowser's Fury has 2,888 that are only 0x850 bytes (the bfsha in ShaderData, 6 layouts), with other data right after them, so only their own length is used (the same as the host's keys_hash)"""
    if nvn2_ctl(ctl): return NVN2_KEY_CTL
    n = struct.unpack_from('<I', ctl, 0x20)[0]
    return n if 0x760 <= n < 0x880 else 0x880

def key_ctl(ctl):
    """The control bytes in the key: ctl_len of them, with the profile's shader_key_skip range as zeros (the host's keys_hash does the same). Batman: Arkham Knight's engine shares one control section
    among shaders whose sections differ only in GLSLC's compile information (+0x778..+0x791, +0x7d0..+0x7e7; its shader_key_skip 0x770+0x78): masked, its 24,721 sections are 5,615"""
    c = ctl[:ctl_len(ctl)]
    if nvn2_ctl(ctl): return c[:0x30] + bytes(4) + c[0x34:]
    return c[:KEY_SKIP[0]] + bytes(KEY_SKIP[1]) + c[KEY_SKIP[0] + KEY_SKIP[1]:] if KEY_SKIP[1] and KEY_SKIP[0] + KEY_SKIP[1] <= len(c) else c

def skey(ctl, code):
    return hashlib.sha256(key_ctl(ctl) + code).hexdigest()[:16]

def same_shader(a, b):
    """Two copies of one key hold the same shader: the code areas are equal, and so are the control sections up to their own length (control +0x20). Pokémon Legends: Z-A's UI layout archives
    (__ArchiveShader.bnsh inside the .truiv packs) give 104 KB control sections whose stage descriptor length runs 456 bytes past their own length, and those trailing bytes differ between copies"""
    (ca, ka), (cb, kb) = a, b
    n = struct.unpack_from('<I', ca, 0x20)[0] if len(ca) >= 0x24 else len(ca)
    n = n if 0x760 <= n <= min(len(ca), len(cb)) else max(len(ca), len(cb))
    if nvn2_ctl(ca): return ka == kb and key_ctl(ca) == key_ctl(cb)
    o, ln = KEY_SKIP
    if ln and o + ln <= n: ca, cb = ca[:o] + ca[o + ln:n], cb[:o] + cb[o + ln:n]; n = n - ln   # shader_key_skip: the bytes the key leaves out may differ
    return ka == kb and ca[:n] == cb[:n]

def shader_sig(ctl, code):
    """same_shader as a digest: two copies of one key are the same shader when their digests are equal, so a copy whose bytes are no longer kept (an empty record's, KEEP)
    can still be compared. The code area, and the control section up to its own length (with shader_key_skip's bytes left out; an NVN2 one as its key takes it)"""
    if nvn2_ctl(ctl): c = b'N' + key_ctl(ctl)
    else:
        n = struct.unpack_from('<I', ctl, 0x20)[0] if len(ctl) >= 0x24 else len(ctl)
        n = n if 0x760 <= n <= len(ctl) else len(ctl)
        o, ln = KEY_SKIP
        c = b'C' + (ctl[:o] + ctl[o + ln:n] if ln and o + ln <= n else ctl[:n])
    return hashlib.sha256(struct.pack('<QQ', len(code), len(c)) + code + c).digest()

def package_record(ctl, code):
    """A shader's record in the package: 'BTCDBTCD', +0x28 control length, +0x2c code length, padded to 0x38, then the code area and the control section"""
    rec = bytearray(b'BTCDBTCD' + bytes(0x30)); struct.pack_into('<2I', rec, 0x28, len(ctl), len(code)); rec += code + ctl
    return rec

EMPTY_RECORD = b'BTCDBTCD' + bytes(0x30)   # a shader whose code the package does not keep (DM_SPLIT_SELECTED): no code area, no control section; it keeps the map's numbering

def record_problem(ctl, code):
    """Why the shader's record would not read back as one record (dmsh_build.py cuts the package at each 'BTCDBTCD' and the record at the control magic), or None"""
    body = code + ctl   # what follows the record's header, which ends in eight zeros: neither pattern can start in it
    if body.find(CTL_MAGIC) != len(code): return 'the control magic appears in the code area, dmsh_build would split the record wrongly'
    if b'BTCDBTCD' in body: return 'the record separator appears inside the record'
    return None

def keep_set():
    """DM_SPLIT_SELECTED=1: the keys whose code the package keeps, the profile's shader_seen.tsv (android/SHADERS.md, Selected shaders) and the pixel shaders its shader_pairs.tsv and
    pso_pairs.tsv pair them with (dmsh_build.py build_keys, as vk_android_build.py takes a key list); None (every shader) without it or without a selected set.
    Pokémon Pokopia's 2.38 GiB .fdata holds 203,120 GLSLC outputs (5.9 GiB of control sections and code areas, 125,950 keys); kept whole, the phone's split ran out of memory there"""
    if os.environ.get('DM_SPLIT_SELECTED') != '1' or not os.path.isfile(GAME.table('shader_seen.tsv')): return None
    keys = {m[0] for ln in open(GAME.table('shader_seen.tsv')) if (m := re.match(r'[0-9a-f]{16}\b', ln))}
    pairs = collections.defaultdict(set)
    for t in ('shader_pairs.tsv', 'pso_pairs.tsv'):
        if os.path.isfile(GAME.table(t)):
            for ln in open(GAME.table(t)):
                if ln.strip() and not ln.startswith('#'): v, ps = ln.split()[:2]; pairs[v].add(ps)
    return keys | {ps for v in keys for ps in pairs.get(v, ())}

KEEP = keep_set()

def entry(where, st, ctl, code, key):
    """One key's value in a scan's results: (where, stage, control section, code area, (shader_sig, record_problem, kept)). A shader whose code the package does not keep
    (KEEP) keeps only what the tables need of it: the first 0x80 bytes of its code area (a pixel shader's SPH input map: ps_inputs, mesh_facts) and of its control section
    (0x760 of a compute shader's: its thread group and shared memory). Task and mesh programs are kept whole (mesh_facts reads their code)"""
    meta = (shader_sig(ctl, code), record_problem(ctl, code))
    if KEEP is not None and key not in KEEP and st not in ('ts', 'ms'): return (where, st, ctl[:0x760 if st == 'cs' else 0x80], code[:0x80], meta + (False,))
    return (where, st, bytes(ctl), bytes(code), meta + (True,))

class Shaders:
    """The shaders a scan finds, one entry per key as they come (entry): the readers append (where, stage, control, code) here as to a list, and a copy of a key already
    found is compared and dropped at once instead of kept until the file ends (Pokopia's .fdata: 203,120 outputs, 125,950 keys). len() counts what was appended,
    as a list's would. A key found twice with other bytes ends the split (as uniq_keys did). .uniq: {key: entry}; .seen: (where, stage, key) of every one, for var_pairs"""
    def __init__(self): self.uniq, self.seen = {}, []
    def append(self, item):
        if STOPPED and STOPPED(): raise KeyboardInterrupt
        where, st, ctl, code = item
        key = skey(ctl, code); self.seen.append((where, st, key))
        old = self.uniq.get(key)
        if old is None: self.uniq[key] = entry(where, st, ctl, code, key)
        elif old[4][0] != shader_sig(ctl, code): red(f'key {key} is the same but the control section or code area differs ({where})')
    def extend(self, items):
        for x in items: self.append(x)
    def __iadd__(self, items): self.extend(items); return self
    def __len__(self): return len(self.seen)

def check(where, st, ctl, code):
    """control section and code area consistent; returns the reason if not"""
    if ctl[:4] != CTL_MAGIC or len(ctl) < 0x24 or len(ctl) < ctl_len(ctl): return 'bad control section'
    if nvn2_ctl(ctl):   # NVN2: Ampere code, a 0x80-byte SPH and no code header; the control section names the code area's length at +0x44 (dmsh_ampere.py)
        return None if struct.unpack_from('<I', ctl, 0x44)[0] == len(code) else 'control +0x44 does not match the code area length'
    # a compute code area may have no header (SDK 10's Super Mario 3D World + Bowser's Fury and D2R: instructions start at +0; dmsh_build strips only a 0x12345679 header)
    if st == 'cs' and code[:4] in (CS_MAGIC, GFX_MAGIC) and code[:4] != CS_MAGIC or st != 'cs' and code[:4] != GFX_MAGIC: return 'code area header magic does not match the stage'
    if struct.unpack_from('<I', ctl, 0x704)[0] != len(code): return 'control +0x704 does not match the code area length'
    return None

def bnsh_shaders(d, base, label):
    where = f'{label} BNSH @{base:#x}'
    if d[base + 0x60:base + 0x64] != b'grsc': red(f'{where} has no grsc block')
    nvar, pvar = field(d, '<IQ', base + 0x7c, f'{where} grsc')
    out = []
    for v in range(nvar):
        prog = field(d, '<Q', base + pvar + 0x40 * v + 0x10, f'{where} variation {v}')[0]
        if not prog: continue
        for si in range(len(STAGES) + len(NVN2_SLOTS)):
            st = STAGES[si] if si < len(STAGES) else NVN2_SLOTS[si - len(STAGES)]
            sc = field(d, '<Q', base + prog + 8 + 8 * si, f'{where} variation {v} program')[0]
            if not sc: continue
            if st is not None:
                pctl, pcode, ncode, nctl = field(d, '<QQII', base + sc + 8, f'{where} variation {v} {st}')
            else:   # past the six NVN stages: a slot only an NVN2 program has, taken when it holds an NVN2 control section (an NVN program's words there are not stage records)
                if base + sc + 0x20 > len(d): continue
                pctl, pcode, ncode, nctl = struct.unpack_from('<QQII', d, base + sc + 8)
                if not (0x48 <= nctl < 0x10000 and base + pctl + nctl <= len(d) and base + pcode + ncode <= len(d)) or not nvn2_ctl(d[base + pctl:base + pctl + nctl]): continue
                st = nvn2_stage(d[base + pctl:base + pctl + nctl], d[base + pcode:base + pcode + ncode])
                # Another kind of NVN2 shader in these slots (Nintendo Switch 2 Welcome Tour: slot 6 of libexgfx_resident.ounce.bea's gfxshaderrt/multi_bounce_opaque.bnsh,
                # a ray tracing shader by its folder; the host has no ray tracing, nvnProgramBuilderSetRayTracingModules is unimplemented) is left out with this shader alone.
                # red() here stopped the whole file: the archive's other 1,006 shaders were left out of the split with it, as upstream's split, which reads only the task and mesh slots, never did
                if st not in ('ts', 'ms'):
                    ctl6 = d[base + pctl:base + pctl + nctl]
                    print(f'[RED] {where} variation {v}: NVN2 stage slot {si} holds a shader of stage byte {ctl6[0x56] if len(ctl6) > 0x56 else None} ({st}), not a task or mesh shader; left out', flush=True)
                    continue
            ctl, code = span(d, base + pctl, nctl, f'{where} variation {v} {st} control section'), span(d, base + pcode, ncode, f'{where} variation {v} {st} code area')
            why = check(label, st, ctl, code)
            if why: red(f'{label} BNSH @{base:#x} variation {v} {st}: {why}')
            if nvn2_ctl(ctl) and len(ctl) > 0x56 and NVN2_CTL_STAGE.get(ctl[0x56]) in ('ts', 'ms'): st = NVN2_CTL_STAGE[ctl[0x56]]   # filed in a graphics slot
            out.append((f'{label}#BNSH@{base:#x}#var{v}', st, ctl, code))
    return out

NVN2_CTL_STAGE = {5: 'cs', 6: 'ts', 7: 'ms'}   # NVN2 control +0x56: 0 vertex, 1 pixel, 5 compute, 6 task, 7 mesh
def nvn2_stage(ctl, code):
    """An NVN2 shader's stage: compute, task and mesh by the control section's stage byte (+0x56), else the SPH at the code area's start (no code header). A task or mesh
    code area carries an SPH that says vertex or domain (Mario Kart World 1.8.0: 7 task programs as vertex, 19 mesh programs as vertex or domain), so the SPH alone files
    them under the wrong stage (docs/reference/shaders.md "NVN2 task and mesh programs filed under their SPH's stage")"""
    if len(ctl) > 0x56 and ctl[0x56] in NVN2_CTL_STAGE: return NVN2_CTL_STAGE[ctl[0x56]]
    return sph_stage(bytes(0x30) + code[:4]) if len(code) >= 4 else None

def shn_shaders(d, label):
    """Shin'en's SHN! resources: three {offset, stored length, length} triples at +4, +0x18 and +0x24 name metadata, relocations and GPU data, raw or LZ4 blocks when lengths differ.
    SHDROUNC objects in the metadata (loose shaders and SCENOUNC models) have a variant count at +0xc and an absolute metadata offset at +0x30 to nine 0x50-byte stage records per
    variant: {u64 GPU offset, u64 control offset}, then code/control lengths at +0x40. Relocations are for the game's CPU pointers; these offsets are read before relocation.
    Verified against Fast Fusion's loose shaders, embedded scene programs and the control keys and GPU bytes captured at startup (see the game's note).
    Decode GPU data only after finding shader objects: texture resources use the same wrapper but their large pixel payloads hold no shaders."""
    import lz4.block
    span(d, 0, 0x44, f'{label} SHN! header')
    def block(at):
        off, stored, size = field(d, '<III', at, f'{label} SHN! block')
        if stored and off < 0x44: red(f'{label} SHN! block at {at:#x}: data overlaps the header')
        raw = span(d, off, stored, f'{label} SHN! block at {at:#x}')
        if stored == size: return raw
        # LZ4's match-length extensions add at most 255 decoded bytes per stored byte. Reject a damaged length before the decoder allocates it.
        if not stored or size > 255 * stored: red(f'{label} SHN! block at {at:#x}: impossible LZ4 length {size:#x} for {stored:#x} bytes')
        try: raw = lz4.block.decompress(raw, uncompressed_size=size)
        except lz4.block.LZ4BlockError as e: red(f'{label} SHN! block at {at:#x}: invalid LZ4 data: {e}')
        if len(raw) != size: red(f'{label} SHN! block at {at:#x}: decoded {len(raw):#x} bytes, expected {size:#x}')
        return raw
    meta = block(4)
    objects = [m.start() for m in re.finditer(b'SHDROUNC', meta)]
    if not objects: return []
    data, out = block(0x24), []
    for h in objects:
        count = field(meta, '<I', h + 0xc, f'{label} SHDROUNC header')[0]
        table = field(meta, '<Q', h + 0x30, f'{label} SHDROUNC header')[0]
        span(meta, table, count * 9 * 0x50, f'{label} SHDROUNC stage table')
        for v in range(count):
            for slot in range(9):
                r = table + (v * 9 + slot) * 0x50
                k, c = struct.unpack_from('<QQ', meta, r)
                if not c: continue
                nk, nc = struct.unpack_from('<II', meta, r + 0x40)
                ctl = span(meta, c, nc, f'{label} SHDROUNC control section')
                code = span(data, k, nk, f'{label} SHDROUNC code area')
                if not nvn2_ctl(ctl): red(f'{label} SHDROUNC: invalid NVN2 control section at {c:#x}')
                st = nvn2_stage(ctl, code)
                why = check(label, st, ctl, code) if st else 'unknown shader stage'
                if why: red(f'{label} SHDROUNC variant {v} slot {slot}: {why}')
                out.append((f'{label}#SHN@{h:#x}#var{v}', st, ctl, code))
    return out

def bahs_shaders(d, label):
    rsz, region = field(d, '<II', 0x18, f'{label} BAHS header')
    if region + rsz > len(d): red(f'{label} BAHS code region out of bounds')
    found = []
    for a in range(0, region - 15, 4):   # up to the last 16 bytes before the code region (region - 16 stopped one entry short of it)
        off, z, csz, rel = struct.unpack_from('<IIIi', d, a)
        nvn2 = 0x48 <= csz < 0x10000 and 0 <= a + rel and a + rel + csz <= region and nvn2_ctl(d[a + rel:a + rel + csz])
        # control length: Mario 0x880 / 0x88c, 3D World's BAHS version 9 0x848; NVN2 (Donkey Kong Bananza's agl resources) 0xd8
        if z or not (nvn2 or csz in (0x880, 0x88c) or 0x760 <= csz < 0x880) or off % 0x100: continue
        c = a + rel
        if c < 0 or c + csz > region or d[c:c + 4] != CTL_MAGIC: continue
        n = struct.unpack_from('<I', d, c + (0x44 if nvn2 else 0x704))[0]
        if off + n > rsz: continue
        code, ctl = d[region + off:region + off + n], d[c:c + csz]
        st = nvn2_stage(ctl, code) if nvn2 else 'cs' if code[:4] == CS_MAGIC else sph_stage(code) if code[:4] == GFX_MAGIC else None
        if not st or check(label, st, ctl, code): continue
        found.append((a, c, (f'{label}#BAHS@{a:#x}', st, ctl, code)))
    # A program entry never lies inside a control section. An NVN2 section's +0x38..+0x47 (instruction length, c1 start and end, code length: 0x1100, 0, 0x1100, 0x1100) reads as
    # an entry whose offset, control length and control distance are all that length: Ocarina of Time's agl_common.sharcb@0x357f0 paired compute shader 30's control with a vertex
    # shader's code, a shader the game never loads, and its SPH came to the translator as an instruction ("Ampere instruction 481 at 0x0"). Each section counts with its own
    # length (ctl_len), not the length an entry gives it, which for such a false entry covers real entries after it (from upstream seedds/nxnative 04df08d4)
    spans = {(c, c + ctl_len(s[2])) for _, c, s in found}
    out = [s for a, _, s in found if not any(lo <= a < hi for lo, hi in spans)]
    bahs_variations(d, label, [o[0] for o in out])
    return out

def sead_prim_shaders(d, label):
    """sead's primitive drawer for NVN2 (Lib/sead/primitive_renderer/primitive_drawer_nvn2_shader.bin, Donkey Kong Bananza): four u32 offsets (vertex control section,
    pixel control section, vertex code area, pixel code area); each control section names its own length (+0x30) and its code area's (+0x44)"""
    if len(d) < 0x10: return []
    offs = struct.unpack_from('<4I', d)
    out = []
    for st, c, k in (('vs', offs[0], offs[2]), ('ps', offs[1], offs[3])):
        if not (0x10 <= c and c + 0x48 <= len(d) and nvn2_ctl(d[c:c + 0x48])): return []
        own = struct.unpack_from('<I', d, c + 0x30)[0]
        ctl = d[c:c + max(own, 0x48)]
        n = struct.unpack_from('<I', ctl, 0x44)[0]
        code = d[k:k + n]
        if len(code) != n or nvn2_stage(ctl, code) != st or check(label, st, ctl, code): return []
        out.append((f'{label}#SEADPRIM@{c:#x}', st, ctl, code))
    return out

def ndsr_shaders(d, label):
    """agl's NDSR pack (Lib/agl/agl_resource.*.sarc.zs agl_ndsr.pck, Donkey Kong Bananza: the dynamic super-resolution upscaler that writes the frame's output): 'NDSR', then from +0x10
    8-byte entries up to a zero one: u32 offset, u32 (length << 4 | type). A shader is an entry that points at an NVN2 control section (types 0 / 3 graphics, 6 compute; a vertex
    shader is followed by its pixel shader) followed by its code area's entry (code length / 16 << 8 | type); the others (types 9-0xe) hold constant data. Data entries come
    alone as well as in pairs: Ocarina of Time's agl_ndsr_vr*.pck have one between two compute shaders, so a walk in 16-byte records lost the shader after it (d17eefaff4f0bc23).
    The control section's stage byte (+0x56) and its code length (+0x44) decide the stage and the code area, as for BNSH.
    The records start at +0x14 in Splatoon Raiders' pack, whose header has another word and other values (+4 0x40100, against 0x300 in Bananza's), so the start is the one whose first
    records point at control sections. Read from +0x10 the same pack gave no shader, the upscaler's draws were skipped and every 3D frame reached the window black"""
    if d[:4] != b'NDSR' or len(d) < 0x20: return []
    def records_from(o):   # how many of the first records point at an NVN2 control section
        count = min(16, (len(d) - o) // 16)   # complete records only: the two starts leave different remainders in a short pack (from upstream seedds/nxnative ff33639c)
        return sum(1 for c, _, _, _ in struct.iter_unpack('<4I', d[o:o + 16 * count]) if c + 0x48 <= len(d) and nvn2_ctl(d[c:c + 0x48]))
    out = []; o = max((0x10, 0x14), key=records_from); prog = None
    while o + 8 <= len(d):
        c, cl = struct.unpack_from('<2I', d, o)
        if not c and not cl: break
        o += 8
        if not (c + 0x48 <= len(d) and nvn2_ctl(d[c:c + 0x48])) or o + 8 > len(d): continue
        k = struct.unpack_from('<I', d, o)[0]; o += 8   # the code area's entry
        ctl = d[c:c + max(cl >> 4, 0x48)]
        code = d[k:k + struct.unpack_from('<I', ctl, 0x44)[0]]
        st = nvn2_stage(ctl, code)
        if st is None or check(label, st, ctl, code): continue
        where = f'{label}#NDSR@{c:#x}'
        out.append((where, st, ctl, code))
        if st == 'vs': prog = where
        elif st == 'ps' and prog: BAHS_VAR[prog] = BAHS_VAR[where] = f'{label}#NDSR#{prog.rsplit("@", 1)[1]}'; prog = None
    return out

def roulibr_networks(d, label, tag, version=None):
    """Compute shaders of a Rouleau pack (roulibr_nvn.dat: Tears of the Kingdom's Switch 2 Edition movie upscaler): control sections that point at their code right after
    them (+0x30 its length, +0x44 the code's); version: the control's +8 word when the caller knows it (Banana Native 6d6cfc24, MIT)"""
    out = []
    for m in re.finditer(re.escape(CTL_MAGIC), d):
        c = m.start()
        if c + NVN2_KEY_CTL > len(d) or not nvn2_ctl(d[c:c + NVN2_KEY_CTL]): continue
        if version is not None and struct.unpack_from('<I', d, c + 8)[0] != version: continue
        rel, n = struct.unpack_from('<Q', d, c + 0x30)[0], struct.unpack_from('<I', d, c + 0x44)[0]
        if not rel or not n or c + rel + n > len(d) or rel < 0x68: continue   # (the section must reach its thread group and shared memory)
        ctl, code = d[c:c + rel], d[c + rel:c + rel + n]
        st = nvn2_stage(ctl, code)
        if st is None or check(label, st, ctl, code): continue
        out.append((f'{label}#{tag}@{c:#x}', st, ctl, code))
    return out


def roulibr_table(d):
    """A bare Rouleau pack: a {count, 1, table size, 0} header and count {offset, control size, code size, 0} entries, each naming a control section whose own +0x30 / +0x44
    lengths agree with the entry"""
    if len(d) < 0x20: return False
    count, one, table_size, _ = struct.unpack_from('<4I', d)
    if one != 1 or not 0 < count <= 64 or table_size != 16 + 16 * count or table_size > len(d): return False
    for offset, ctl_size, code_size, reserved in struct.iter_unpack('<4I', d[16:table_size]):
        if (reserved or offset & 3 or offset < table_size or ctl_size < 0x68 or not code_size or offset + ctl_size + code_size > len(d)
                or not nvn2_ctl(d[offset:offset + NVN2_KEY_CTL]) or struct.unpack_from('<Q', d, offset + 0x30)[0] != ctl_size
                or struct.unpack_from('<I', d, offset + 0x44)[0] != code_size):
            return False
    return True


def ndve_shaders(d, label):
    """The movie library's video engine pack (Movie/Ndve/Ndve-Nvn2-vid_seq5.dat.zs, The Legend of Zelda: Ocarina of Time, SDK 22: 'NDVE'): NVN2 programs laid out raw, each a 0x48-byte
    control section (version 0x14 at +8; the key takes its first 0x48 bytes) whose code area lies at the section plus +0x30 and is +0x44 bytes long; sections with 0x11 at +8 have no
    code area of their own (+0x30 0). The section runs up to its code area and has the NVN2 layout: stage byte +0x56 (5: compute), thread group +0x58, shared memory +0x64. All 20 are
    compute shaders, the decoder's colour conversion among them (the title movie's dispatch found no shader, and the title screen stood on black behind its logo).
    The sections are found by their magic and checked like any NVN2 section. Two more programs (0x11 at +8, compute, one dispatched at the title) are named only by the 'NDSR' record
    table in the header (at +0x28): records as in agl's pack (ndsr_shaders: control offset, control length << 4 | type, code offset, code length / 16 << 8 | type; offsets from the 'NDSR'),
    but among other records of other sizes, so the table is read word by word for records that point at an NVN2 control section and whose code length matches the section's +0x44"""
    if d[:4] != b'NDVE': return []
    out = []
    t = d.find(b'NDSR', 0, 0x100)
    for o in range(t + 4 if t >= 0 else len(d), min(len(d) - 16, t + 0x1000) if t >= 0 else 0, 4):
        c, cl, k, kl = struct.unpack_from('<4I', d, o)
        if cl & 0xf not in (0, 3, 6) or kl & 0xff != 7 or not 0x48 <= cl >> 4 < 0x10000: continue
        c, k, n = t + c, t + k, (kl >> 8) * 16
        if c + (cl >> 4) > len(d) or k + n > len(d) or not nvn2_ctl(d[c:c + NVN2_KEY_CTL]) or struct.unpack_from('<I', d, c + 0x44)[0] != n: continue
        ctl, code = d[c:c + (cl >> 4)], d[k:k + n]
        st = nvn2_stage(ctl, code)
        if st is None or check(label, st, ctl, code): continue
        out.append((f'{label}#NDVE#NDSR@{c:#x}', st, ctl, code))
    return out + movie_networks(d, 0, label, 'NDVE')

def rouleau_shaders(d, label):
    """ROUL v1 contains a length-delimited NDSR table followed by the same raw compute programs as NDVE."""
    if len(d) < 16 or d[:6] != b'ROUL\x01\x00' or d[12:16] != b'NDSR': return []
    end = 12 + struct.unpack_from('<I', d, 8)[0]
    if not 12 + 0x20 <= end <= len(d): return []
    return ndsr_shaders(d[12:end], label + '#ROUL') + movie_networks(d, end, label, 'ROUL')

def movie_networks(d, start, label, tag):
    out = []
    for m in re.compile(re.escape(CTL_MAGIC)).finditer(d, start):
        c = m.start()
        if c + NVN2_KEY_CTL > len(d) or not nvn2_ctl(d[c:c + NVN2_KEY_CTL]) or struct.unpack_from('<I', d, c + 8)[0] != 0x14: continue
        rel, n = struct.unpack_from('<Q', d, c + 0x30)[0], struct.unpack_from('<I', d, c + 0x44)[0]
        if not rel or c + rel + n > len(d) or not n: continue
        if rel < 0x68: continue   # the section must reach its thread group and shared memory
        ctl, code = d[c:c + rel], d[c + rel:c + rel + n]
        st = nvn2_stage(ctl, code)
        if st is None or check(label, st, ctl, code): continue
        out.append((f'{label}#{tag}@{c:#x}', st, ctl, code))
    return out

BAHS_VAR = {}   # BAHS entry label → the program variation it belongs to (bahs_variations; var_pairs pairs by it)
def bahs_variations(d, label, entries):
    """The variations of an agl BAHS file's programs, for var_pairs. The table area holds a binary array (u32 byte size, u32 count, then per binary a record: u32 record size, u32 kind
    (0 vertex, 1 fragment, 3 compute), two u32, the 16-byte entry bahs_shaders reads) and right after it a program array (u32 byte size, u32 count, then per program: u32 record size,
    u32 name length, u32 stage mask, u32 index of its first binary, its name, its macros). A program's binaries run from its first index to the next program's; the n-th vertex binary
    and the n-th fragment binary in that range are one variation. Breath of the Wild: 109 of the 543 pairs drawn on a cold start in Zora's Domain came from these files, and none was in
    shader_pairs.tsv, which paired only BNSH variations. A file whose arrays do not read back (another layout, or an entry bahs_shaders took that no record holds) gives no pairs"""
    if not entries: return
    taken = {int(e.rsplit('@', 1)[1], 16) for e in entries}
    arr = min(taken) - 0x18
    if arr < 0x20: return
    asz, acnt = struct.unpack_from('<II', d, arr)
    if arr + asz + 8 > len(d) or acnt < len(taken) - max(1, len(taken) // 100): return
    o, recs = arr + 8, []
    for _ in range(acnt):
        if o + 0x20 > arr + asz: return
        rs, kind = struct.unpack_from('<II', d, o)
        if rs < 0x20: return
        recs.append((o + 0x10, kind)); o += rs
    # every entry bahs_shaders took is a record's, but for a stray match of its scan (Donkey Kong Bananza's agl_common: 1,556 taken, 1,555 records): up to 1 % may lie
    # outside the array; only the records' entries are paired
    if o != arr + asz or len(taken - {a for a, _ in recs}) > max(1, len(taken) // 100): return
    psz, pcnt = struct.unpack_from('<II', d, o)
    if o + psz > len(d) or not pcnt: return
    q, bases = o + 8, []
    for _ in range(pcnt):
        if q + 16 > o + psz: return
        rs, _nl, _mask, base = struct.unpack_from('<IIII', d, q)
        if rs < 16 or base > acnt or (bases and base < bases[-1]): return
        bases.append(base); q += rs
    if q != o + psz: return
    bases.append(acnt)
    # NVN2 kinds 4 (task) and 5 (mesh) pair the same way: Mario Kart World 1.8.0's DrivePassShaderDefault.sharcb holds its programs as (fragment, task, mesh) or
    # (fragment, mesh) per variation, which var_pairs turns into task -> mesh and mesh -> fragment pairs (the mesh's per-primitive outputs, mesh_facts)
    for p in range(pcnt):
        seen = collections.Counter()
        for i in range(bases[p], bases[p + 1]):
            a, k = recs[i]
            if k not in (0, 1, 4, 5): continue   # compute and the other kinds pair with nothing
            if a in taken: BAHS_VAR[f'{label}#BAHS@{a:#x}'] = f'{label}#BAHS#prog{p}#var{seen[k]}'
            seen[k] += 1

def mshd_shaders(d, label):
    out, c = [], d.find(CTL_MAGIC)
    while c >= 0:
        nctl = field(d, '<I', c + 0x20, f'{label} MSHD control section @{c:#x}')[0]
        g = d.find(GFX_MAGIC, c + nctl)
        if nctl < 0x880 or g < 0 or g - c - nctl > 0x400: red(f'{label} MSHD control section @{c:#x}: length {nctl:#x}, no code area header after it')
        ncode = struct.unpack_from('<I', d, c + 0x704)[0]
        ctl, code = d[c:c + nctl], span(d, g, ncode, f'{label} MSHD @{c:#x} code area')
        if ncode < 0x34: red(f'{label} MSHD @{c:#x}: a code area of {ncode:#x} bytes, shorter than its header')
        st = sph_stage(code)
        if st != ('vs', 'ps')[len(out) % 2]: red(f'{label} MSHD @{c:#x}: stage {len(out)} is {st}, not alternating vertex / pixel')
        why = check(label, st, ctl, code)
        if why: red(f'{label} MSHD @{c:#x} {st}: {why}')
        out.append((f'{label}#MSHD#var{len(out) // 2}', st, ctl, code))
        c = d.find(CTL_MAGIC, g + ncode)
    if len(out) % 2: red(f'{label} MSHD: {len(out)} stages, not in pairs')
    return out

def nvn_dumps(d, label='/nvn_shdump'):
    """Shaders the host saved because the shader map did not have them (DM_NVN_SHDUMP=<dir>, nvn_mtl.m): <key>.ctl (the control section) + <key>.code (the code area), in folder d.
    For a shader whose parts no reader here pairs: a game may assemble one at run time (switch2mac, MIT, azmasm/switch2mac: Mario Kart World's 321 "run-time" shaders, which turned out to be
    agl BAHS programs bahs_shaders reads; runtime_shaders.py reports the NVN2 control sections no reader pairs, none on Mario Kart World 1.8.0). A saved shader whose bytes do not hash to its
    file name was changed after the game bound it, and an NVN2 control section shorter than 0xd8 bytes (a host from before it saved the whole section) has no stage byte or thread group: both
    are left out with a red line. The stage is the one the game files' copies get (nvn2_stage, sph_stage)"""
    names = sorted(f[:-5] for f in os.listdir(d) if f.endswith('.code') and os.path.isfile(os.path.join(d, f[:-5] + '.ctl'))) if os.path.isdir(d) else []
    out, bad = [], collections.Counter()
    for k in names:
        try:
            with open(os.path.join(d, k + '.ctl'), 'rb') as f: ctl = f.read()
            with open(os.path.join(d, k + '.code'), 'rb') as f: code = f.read()
        except OSError: bad['a file that could not be read'] += 1; continue
        nvn2 = nvn2_ctl(ctl)
        if nvn2: ctl = ctl[:0xd8]
        st = glslc_stage(ctl, code) if len(ctl) >= 0x24 else None   # NVN2's stage byte, or Maxwell's SPH, the compute magic or a headerless compute's thread group
        why = ('an NVN2 control section of less than 0xd8 bytes' if nvn2 and len(ctl) < 0xd8 else 'no stage' if not st else check(label, st, ctl, code)
               or ('bytes that do not hash to the file name' if skey(ctl, code) != k else None))
        if why: bad[why] += 1; continue
        out.append((f'{label}/{k}', st, ctl, code))
    if names: print(f'{label}: {len(out)} of {len(names)} saved shaders taken' + ''.join(f'\n[RED] {label}: {n} with {w}, left out' for w, n in bad.items()), flush=True)
    return out

def glslc_stage(ctl, code):
    """A GLSLC output's stage, from its code area's header (graphics: the SPH's stage bits), or compute when the code has no header and the control's thread group (+0x748) is filled"""
    if nvn2_ctl(ctl): return nvn2_stage(ctl, code)
    headerless_cs = code[:4] not in (CS_MAGIC, GFX_MAGIC) and len(ctl) >= 0x754 and all(struct.unpack_from('<3I', ctl, 0x748))
    return 'cs' if code[:4] == CS_MAGIC or headerless_cs else sph_stage(code) if code[:4] == GFX_MAGIC and len(code) >= 0x34 else None

def compute_facts(ctl):
    """The split and the run-time layer use the same workgroup dimensions and 16-byte shared memory alignment."""
    at = 0x58 if nvn2_ctl(ctl) else 0x748
    x, y, z, shared = struct.unpack_from('<4I', ctl, at)
    return {'local': [x, y, z], 'shared': (shared + 15) // 16 * 16}

def glslc_layout(d, h):
    """The header of the GLSLC output at h → (the whole output's length, section count, first section header, distance between section headers), all relative to the output.
    An NVN2 output (Pokemon Pokopia's G2S containers and main: GPU code version 0xc9 at +0x30, +0x44 zero) has the same section header fields as an NVN output, further along"""
    w = lambda o: struct.unpack_from('<I', d, h + o)[0]
    if h + 0x68 <= len(d) and w(0x30) == 0xc9 and not w(0x44): return w(0x5c), w(0x64), 0xa8, 0x98
    return (w(0x44), w(0x4c), 0x90, 0x90) if h + 0x50 <= len(d) else (0, 0, 0x90, 0x90)

def glslc_section(d, h, size):
    """The GPU code sections of the GLSLC output at h, from its section headers (glslc_layout): output +0x4c = section count, section i's header at +0x90 + 0x90 i = {u32 size, u32 data offset (from the
    output), u32 type (0 = GPU code)}; a GPU code header adds +0x30 control offset, +0x34 code offset (both from the section's data), +0x38 code length, +0x3c control length.
    → [(control, code)] of each GPU code section, or None"""
    _, n, first, stride = glslc_layout(d, h); secs = []
    if not 0 < n <= 16 or h + first + stride * n > len(d): return None
    for i in range(n):
        s = h + first + stride * i
        ssz, soff, typ = struct.unpack_from('<3I', d, s)
        if typ: continue
        co, ko, kn, cn = struct.unpack_from('<4I', d, s + 0x30)
        if soff + ssz > size or co + cn > ssz or ko + kn > ssz: return None
        secs.append((d[h + soff + co:h + soff + co + cn], d[h + soff + ko:h + soff + ko + kn]))
    return secs

def glslc_program(d, h, size, label):
    """A GLSLC output of several stages, compiled together as one program (Baba Is You: each of the 120 outputs in Assets.dat holds a pixel and a vertex shader, then a reflection section): every
    GPU code section by the section headers. Its stages pair with each other (var_pairs), not as single-stage programs (separable_pairs). [] when a section fails the triple check or two share a stage"""
    secs = glslc_section(d, h, size) or []
    sts = [glslc_stage(ctl, code) for ctl, code in secs]
    if len(secs) < 2 or len(set(sts)) < len(sts) or any(not st or check(label, st, ctl, code) for st, (ctl, code) in zip(sts, secs)): return []
    return [(f'{label}#GLSLC@{h:#x}#var', st, ctl, code) for st, (ctl, code) in zip(sts, secs)]

def glslc_shaders(d, label, need=True, skip=(), sink=None):
    """GLSLC compiler outputs (838 in 13 Sentinels' main read-only segment, one stage each): from the magic 0x19866891, +0x44 = the whole output's length; an output of one stage holds exactly one control section with the code area right after it (control +0x20 = control length),
    one of several stages is read by its section headers (glslc_program).
    The magic is only 4 bytes, so only outputs that pass the triple check are kept. Every game's main is searched: Unity's player has 11 of its own (Fire Emblem Engage, Ace Attorney Investigations
    Collection) beside the game's shaders in its bundles, KTGL and Vanillaware's engine compile theirs into main (13 Sentinels: 838), the others have none.
    need: stop when there is none (a capture file); a Koei Tecmo G2S container (idrk_shaders) or a main may hold none.
    SDK 6's GLSLC (output version 0x1d.2, Fire Emblem: Three Houses) writes 0x848- and 0x850-byte control sections (ctl_len's lower range) and compute code with no 0x12345679 header: the instructions
    start at code +0 (the first word is a scheduling word), and the stage then comes from the control's thread group (+0x748), which only compute sections fill. Its few version-0x1d.0 outputs keep
    something else at control +0x20 (odd values such as 0x136b), so a length that is not a multiple of 4 is not a control length.
    sink: append to it (a Shaders) instead of a new list, which is returned"""
    out = [] if sink is None else sink
    for m in re.finditer(b'\x91\x68\x86\x19', d):
        if any(a <= m.start() < b for a, b in skip): continue
        if m.start() + 0x48 > len(d): continue
        h = m.start(); size, _, first, _ = glslc_layout(d, h)
        if first == 0xa8:   # NVN2: its section headers say everything; its control sections are too short for the rule below
            if not 0 < size <= len(d) - h: continue
            secs = glslc_section(d, h, size) or []
            if len(secs) > 1: out += glslc_program(d, h, size, label)
            elif secs and (st := glslc_stage(*secs[0])) and not check(label, st, *secs[0]): out.append((f'{label}#GLSLC@{h:#x}', st, *secs[0]))
            continue
        c = d.find(CTL_MAGIC, h, h + size) if 0x760 < size <= len(d) - h else -1
        if c < 0: continue
        if d.find(CTL_MAGIC, c + 4, h + size) >= 0:
            out += glslc_program(d, h, size, label); continue
        nctl, ncode = (struct.unpack_from('<I', d, c + 0x20)[0], struct.unpack_from('<I', d, c + 0x704)[0]) if c + 0x708 <= h + size else (0, 0)   # 0: a control section the output does not hold
        ctl, code = d[c:c + nctl], d[c + nctl:c + nctl + ncode]
        st = glslc_stage(ctl, code) if nctl >= 0x760 and not nctl & 3 and c + nctl + ncode <= h + size else None
        if not st or check(label, st, ctl, code):
            # SDK 4's GLSLC (output version 0x20.4, Dark Souls Remastered: 44 of main's 72 outputs and the pixel shaders in its archives) writes control sections whose +0x20 is
            # 12 bytes short of their length, so the code area is not right after it; the output's own section header says where both are (glslc_section). Only outputs the rule
            # above rejects are read this way: on every output it keeps (1,073 in 13 Sentinels, Three Houses, FINAL FANTASY TACTICS, Engage and Age of Calamity) both give the same key
            sec = glslc_section(d, h, size)
            if not sec or len(sec) != 1: continue
            (ctl, code), = sec; st = glslc_stage(ctl, code)
            if not st or check(label, st, ctl, code): continue
        out.append((f'{label}#GLSLC@{h:#x}', st, ctl, code))
    if not out and need: red(f'{label}: no GLSLC output')
    return out

VFS3 = b'VFS3\x10\0\0\0\x01\0\0\0'   # Level-5's VFS3 archive, version 16, generation 1 (Ni no Kuni II's data/preload_zstd.vfs)
VFS3_STAGES = {'.vfxo': 'vs', '.pfxo': 'ps', '.gfxo': 'gs', '.cfxo': 'cs'}   # its shader members, one GLSLC output each, the stage by the extension

def vfs3_members(f, label):
    """(name, bytes) of each shader member (VFS3_STAGES) of a Level-5 VFS3 archive, using the file ID to look up each name. The index holds the
    12-byte header, u32 folder count and 28 bytes per folder, u32 file count and 40 bytes per file {u64 payload offset, u64 stored length, u64 length, u32, u32 file ID, u32 parent folder,
    i16 codec (3 = zstd), i16 dictionary (-1 none)}, then three u64 offsets: the chunk lists, the zstd dictionaries and the names. Payload offsets are relative to the end of the index aligned
    to 16. A compressed member is stored as zstd blocks without their frame (its chunk list: one i32 per block, the stored length, negative for a raw block), so its frame is rebuilt here around
    them, with the archive's dictionary when it names one. Every range, count and length is checked: a damaged archive is red, never a short read"""
    import io
    def take(stream, n):
        if n > 16 << 20: red(f'{label}: oversized VFS3 table or shader')
        b = stream.read(n)
        if len(b) != n: red(f'{label}: truncated VFS3 table or shader')
        return b
    def u32(stream): return int.from_bytes(take(stream, 4), 'little')
    def strings(stream, count):
        if u32(stream) != count: red(f'{label}: VFS3 string count mismatch')
        for _ in range(count): yield take(stream, u32(stream)).decode('utf-8')

    size = f.seek(0, 2); f.seek(0)
    if take(f, 12) != VFS3: red(f'{label}: unsupported VFS3 header')
    nd = u32(f); f.seek(16 + 28 * nd)
    nf = u32(f); records = take(f, 40 * nf)
    chunks, dictionaries, names = struct.unpack('<3Q', take(f, 24))
    base = (f.tell() + 15) & ~15
    if not base <= chunks <= dictionaries <= names <= size: red(f'{label}: invalid VFS3 index ranges')
    f.seek(names); strings_io = io.BytesIO(take(f, size - names))
    files = list(strings(strings_io, nf))
    for _ in strings(strings_io, nd): pass
    if strings_io.tell() != size - names: red(f'{label}: trailing VFS3 names')

    f.seek(chunks); table = io.BytesIO(take(f, dictionaries - chunks))
    if u32(table) != dictionaries - chunks - 4: red(f'{label}: invalid VFS3 chunk table size')
    blocks = []
    for _ in range(nf):
        n = u32(table)
        if n % 4: red(f'{label}: invalid VFS3 chunk list length')
        blocks.append(take(table, n))
    if table.tell() != dictionaries - chunks: red(f'{label}: trailing VFS3 chunk lists')
    table = io.BytesIO(take(f, names - dictionaries))
    count, n = struct.unpack('<II', take(table, 8))
    if n != names - dictionaries - 8: red(f'{label}: invalid VFS3 dictionary table size')
    z = zstd_mod()
    dicts = [z.ZstdDict(take(table, u32(table))) for _ in range(count)]
    if table.tell() != names - dictionaries: red(f'{label}: trailing VFS3 dictionaries')

    seen = set()
    for off, stored, raw, _, fid, parent, codec, did in struct.iter_unpack('<QQQIIIhh', records):
        if fid >= nf or fid in seen or parent >= nd or codec != 3 or not -1 <= did < count: red(f'{label}: invalid VFS3 member metadata')
        seen.add(fid)
        if base + off + stored > chunks: red(f'{label}: invalid VFS3 member range')
        name = files[fid]
        if os.path.splitext(name)[1].lower() not in VFS3_STAGES: continue
        if raw > 16 << 20: red(f'{label}/{name}: oversized VFS3 shader')
        f.seek(base + off); data = take(f, stored)
        if stored != raw:
            frame = bytearray(b'\x28\xb5\x2f\xfd\x00\x88'); pos = 0   # a zstd frame header: no content size, no checksum, a 128 MB window
            for (block,) in struct.iter_unpack('<i', blocks[fid]):
                n = abs(block)
                if not 0 < n <= 131072 or pos + n > stored: red(f'{label}/{name}: invalid VFS3 block range')
                frame.extend(((n << 3) | (4 if block > 0 else 0)).to_bytes(3, 'little')); frame.extend(data[pos:pos + n]); pos += n   # a block header: its length, compressed (2) or raw (0)
            if pos != stored: red(f'{label}/{name}: VFS3 block sizes do not cover member')
            frame.extend(b'\x01\0\0')   # the last block: raw, empty
            dec = z.ZstdDecompressor(zstd_dict=dicts[did] if did >= 0 else None)
            data = dec.decompress(frame, raw + 1)
            if not dec.eof or len(data) != raw: red(f'{label}/{name}: VFS3 decompressed size mismatch')
        yield name, data

SNOWDROP_RECORD = rb'[\xc5\xc6]\x00\xcd\xab'
def snowdrop_wrapped(d, label):
    """Shader cache records can themselves be SDF zstd chunks. Peek at the decoded header of each frame, and finish only frames starting with a cache record, not other assets.
    Incremental input keeps false frame magics and a large enclosing slice from causing an unbounded copy of all trailing bytes."""
    zstd = zstd_mod()
    for m in re.finditer(re.escape(ZSTD_MAGIC), d):
        h = pos = m.start(); dec = zstd.ZstdDecompressor(); head = b''
        try:
            while len(head) < 20 and not dec.eof:
                chunk = d[pos:pos + 0x20000] if dec.needs_input else b''
                if dec.needs_input and not chunk: break
                pos += len(chunk); head += dec.decompress(chunk, 20 - len(head))
        except zstd.ZstdError: continue   # a magic inside another compressed asset
        if len(head) != 20 or not re.match(SNOWDROP_RECORD, head): continue
        parts = [head]
        try:
            while not dec.eof:
                chunk = d[pos:pos + 0x20000] if dec.needs_input else b''
                if dec.needs_input and not chunk: red(f'{label} Snowdrop chunk @{h:#x}: truncated frame')
                pos += len(chunk); parts.append(dec.decompress(chunk))
        except zstd.ZstdError as e: red(f'{label} Snowdrop chunk @{h:#x}: {e}')
        yield h, pos - len(dec.unused_data), b''.join(parts)


def snowdrop_shaders(d, label, wrapped=True):
    """Snowdrop's BERG data slices (SDF version 22): compressed shader records have a 20-byte header {0xabcd00c5 / 0xabcd00c6, flags, 0, raw length, stored length}, then zlib / zstd data.
    Kingdom Battle uses c5 with zlib (0x838-byte controls, including headerless compute), sometimes inside another zstd chunk; Sparks of Hope uses c6 with zstd. Their shader section layout is the same.
    The shader object inside keeps each control section immediately before its code area; its own +0x20 and +0x704 give their lengths. Both sections are byte-packed, without alignment.
    Sparks of Hope's base shader slice has 17,931 records with 18,016 stages (85 hold a second stage), and its update slice adds 443 records. Other assets use bare zstd frames or
    uncompressed data without this header. Some cache records are wrapped in zstd chunks; only decoded frames starting with the cache header are shader assets. Shader programs hold one stage; pairs are selected at draw time.
    Scan by the record header and peek at decoded chunk headers, not by slice names: compressed bytes can contain a coincidental frame header, which is not another asset."""
    chunks = list(snowdrop_wrapped(d, label)) if wrapped else []
    out = []; ci = 0
    for m in re.finditer(SNOWDROP_RECORD, d):
        h = m.start()
        while ci < len(chunks) and h >= chunks[ci][1]: ci += 1
        if ci < len(chunks) and h >= chunks[ci][0]: continue   # literal bytes inside a zstd block are not a separately stored record
        if h + 24 > len(d): continue
        zstd = d[h] == 0xc6
        if zstd:
            if d[h + 20:h + 24] != ZSTD_MAGIC: continue
        elif d[h + 20] & 0xf != 8 or int.from_bytes(d[h + 20:h + 22], 'big') % 31: continue
        nraw, nstored = struct.unpack_from('<II', d, h + 12)
        if not nstored or h + 20 + nstored > len(d): red(f'{label} Snowdrop record @{h:#x}: stored bytes out of bounds')
        stored = d[h + 20:h + 20 + nstored]
        raw = zstd_mod().decompress(stored) if zstd else zlib.decompress(stored)
        if len(raw) != nraw: red(f'{label} Snowdrop record @{h:#x}: expected {nraw} raw bytes, got {len(raw)}')
        for cm in re.finditer(re.escape(CTL_MAGIC), raw):
            c = cm.start()
            if c + 0x708 > len(raw): continue
            nc, nk = struct.unpack_from('<I', raw, c + 0x20)[0], struct.unpack_from('<I', raw, c + 0x704)[0]
            if nc < 0x760 or nc & 3 or nk < 0x34 or c + nc + nk > len(raw): continue
            ctl, code = raw[c:c + nc], raw[c + nc:c + nc + nk]
            st = glslc_stage(ctl, code)
            if st and not check(label, st, ctl, code): out.append((f'{label}#SNOWDROP@{h:#x}:{c:#x}', st, ctl, code))
    for h, _, raw in chunks:
        out += snowdrop_shaders(raw, f'{label}#SDFZSTD@{h:#x}', wrapped=False)
    return out

NEEDLE = b'HNSHV002'
NEEDLE_RECORD = {False: (0x90, 0x760, 0x20), True: (0x98, NVN2_KEY_CTL, 0x30)}   # by nvn2_ctl: the descriptor's length (its control offset), the least control length, where the control holds its own
def needle_shaders(d, label):
    """Needle shader containers, embedded in main and in GFD's GSC files inside CRI CPKs (Persona 5 Royal). HNSHV002 +8 is the container's whole length, big-endian. Variant and reflection
    metadata varies; each NVN payload has a 0x90-byte little-endian section descriptor immediately before its control section: +0x30 control offset (0x90), +0x34 code offset, +0x38 code
    length, +0x3c control length, all relative to the descriptor. Both regions must fit this container, not merely the enclosing file. The 0x850-byte controls are followed by graphics
    code or headerless compute code. Each payload is a separate program, including the 121 post-effect variants in one main container; vertex/pixel pairs exist only at draw time.
    An NVN2 payload (Switch 2: Sonic Frontiers Definitive Edition's main and raw/NeedleShader.pac) has the same descriptor fields, but the descriptor is 0x98 bytes (its control offset)
    and the control section 0xd8, its own length at its +0x30 (nvn2_ctl), with the code right after it; the payload's kind follows from its control section (NEEDLE_RECORD)."""
    out = []
    for m in re.finditer(NEEDLE, d):
        h = m.start()
        if h + 12 > len(d): continue
        size = struct.unpack_from('>I', d, h + 8)[0]
        if size < min(a + b for a, b, _ in NEEDLE_RECORD.values()) or size > len(d) - h: continue   # a literal magic string in executable code is not a container
        end = h + size; c = d.find(CTL_MAGIC, h + 12, end)
        while c >= 0:
            desc, cmin, own = NEEDLE_RECORD[nvn2_ctl(d[c:min(c + NVN2_KEY_CTL, end)])]
            if size < desc + cmin: break   # too small for this kind of payload: not a container (as before NVN2 payloads were read)
            s = c - desc
            if s < h + 12 or c + cmin > end: red(f'{label} NEEDLE @{h:#x}: incomplete NVN section at {c:#x}')
            co, ko, kn, cn = struct.unpack_from('<4I', d, s + 0x30)
            if co != desc or cn < cmin or cn != struct.unpack_from('<I', d, c + own)[0]:
                red(f'{label} NEEDLE @{h:#x}: invalid control offset or control length at {s:#x}')
            if ko < co + cn or not kn or max(co + cn, ko + kn) > end - s:
                red(f'{label} NEEDLE @{h:#x}: NVN section at {s:#x} is outside its HNSHV002 container')
            ctl, code = d[c:c + cn], d[s + ko:s + ko + kn]
            st = glslc_stage(ctl, code)
            why = check(label, st, ctl, code) if st else 'unknown shader stage'
            if why: red(f'{label} NEEDLE @{h:#x}: NVN section at {s:#x}: {why}')
            out.append((f'{label}#NEEDLE@{s:#x}', st, ctl, code))
            c = d.find(CTL_MAGIC, s + ko + kn, end)
    return out

PACX4, PACX4_ROOT = b'PACx403L', b'PACx402L'
def pacx4_unchunk(d, at, chunks, n, where):
    """The bytes of a PACx 403 part: its chunks, (stored length, length) each, back to back in d from at; a chunk whose two lengths are equal is stored as it is, the others are LZ4 blocks"""
    import lz4.block
    out = bytearray()
    for c, u in chunks:
        raw = span(d, at, c, where)
        out += raw if c == u else lz4.block.decompress(raw, uncompressed_size=u)
        at += c
    if len(out) != n: red(f'{where}: its chunks give {len(out):#x} bytes, its length is {n:#x}')
    return bytes(out)

def pacx4_parts(d, label):
    """Hedgehog Engine 2's PACx 403 archives (Sonic Frontiers Definitive Edition: the 1,435 .pac files under raw/). Header: +0x10 the root's offset, stored length and length, +0x20 the
    length of the dependency table at +0x30 (archives this one needs; 1,068 of the game's have one), +0x24 that of the root's chunk table after it: a u32 count, then (stored length,
    length) u32 pairs. The root is a PACx 402 archive: +0x10 the length of its type and file trees (from +0x30), +0x14 that of the block table after them (0 when the root holds the
    resources itself): a u64 count and a pointer to 0x20-byte entries (name pointer; stored length, length, offset in this file, chunk count, all u32; pointer to the chunk pairs).
    Each block is a PACx 402 archive with its resources as they are (NeedleShader.pac: NeedleShader.pac.000 / .001, 30 MB each, 3,626 Needle payloads). Only an archive whose root
    names a shader type is opened: decompressed whole, the game's archives give 15.6 GB, and NeedleShader.pac is the only one with a Needle container or a control section in it.
    → (name, bytes) of the root and of each block"""
    roff, rstored, rlen, deps, ctab = struct.unpack_from('<III4xII', span(d, 0x10, 0x18, f'{label}: PACx 403 header'))
    n = struct.unpack_from('<I', span(d, 0x30 + deps, 4, f'{label}: PACx 403 root chunk table'))[0]
    if not n or 4 + 8 * n > ctab: red(f'{label}: PACx 403 root chunk count {n} in a table of {ctab:#x} bytes')
    chunks = list(struct.iter_unpack('<II', span(d, 0x34 + deps, 8 * n, f'{label}: PACx 403 root chunk table')))
    if sum(c for c, _ in chunks) != rstored: red(f'{label}: the PACx 403 root chunks do not add up to its stored length {rstored:#x}')
    root = pacx4_unchunk(d, roff, chunks, rlen, f'{label}: PACx 403 root')
    if root[:8] != PACX4_ROOT: red(f'{label}: the PACx 403 root is not a PACx 402 archive')
    if b'Shader' not in root: return []   # the type tree names no shader type (VertexShader, PixelShader, ComputeShader in NeedleShader.pac)
    trees, info = struct.unpack_from('<II', span(root, 0x10, 8, f'{label}: PACx 403 root header'))
    out = [('root', root)]
    if not info: return out
    nb, tab = struct.unpack_from('<QQ', span(root, 0x30 + trees, 16, f'{label}: PACx 403 block table'))
    blocks = [struct.unpack_from('<QIIIIQ', span(root, tab + 0x20 * i, 0x20, f'{label}: PACx 403 block {i}')) for i in range(nb)]
    if 0x10 + sum(0x20 + 8 * b[4] for b in blocks) != info: red(f'{label}: the PACx 403 block table is not {info:#x} bytes')
    for i, (name, stored, ln, off, nch, cptr) in enumerate(blocks):
        nm = root[name:root.find(b'\0', name)].decode('utf-8', 'replace') if 0 <= name < len(root) else str(i)
        cks = [struct.unpack_from('<II', span(root, cptr + 8 * k, 8, f'{label}/{nm}: chunk {k}')) for k in range(nch)]
        if sum(c for c, _ in cks) != stored: red(f'{label}/{nm}: the chunks do not add up to the block\'s stored length {stored:#x}')
        out.append((nm, pacx4_unchunk(d, off, cks, ln, f'{label}/{nm}')))
    return out

IDRK, PDRK = b'IDRK0000', b'PDRK0000'
def idrk_entries(d, o=0, end=None):
    """Koei Tecmo RDB data files (Hyrule Warriors: Age of Calamity: asset/*.rdb.bin*, asset/data/*.file) are a run of IDRK entries: 'IDRK0000', u64 entry length, u64 stored length, u64 length,
    u32 0, u32 file KTID, u32 type KTID, u32 flags, a few parameter words, and the stored data at the end of the entry. Entries follow each other directly, some after padding (to 64 KB).
    ROMANCE OF THE THREE KINGDOMS 8 REMAKE's RDB (0002/root.rdb and system.rdb, indexed by .rdx) keeps the entries in .fdata files named by KTID, each starting with 'PDRK0000' and u64 0x10
    (its length), and in data/*.file as before; its entries have u32 1 or 0 where Age of Calamity's have 0, and pad to 16 bytes.
    → (start of the stored data, its end, flags, its inflated length) for each entry that starts in o..end"""
    end = len(d) if end is None else end
    while o + 0x30 <= len(d):
        searched = d[o:o + 8] != IDRK
        if searched:
            o = d.find(IDRK, o)
            if o < 0 or o + 0x30 > len(d): return
        if o >= end: return
        esz, csz = struct.unpack_from('<QQ', d, o + 8)
        if searched and (esz < 0x30 or csz > esz - 0x30 or o + esz > len(d)): o += 8; continue   # the magic in other bytes, not an entry
        # the entry holds its 0x30-byte header and its stored data: a shorter length is a damaged file, and one of 0 would be read again without end
        if esz < 0x30 or csz > esz - 0x30: red(f'IDRK entry at {o:#x}: an entry of {esz:#x} bytes with {csz:#x} stored')
        yield o + esz - csz, o + esz, struct.unpack_from('<I', d, o + 0x2c)[0], struct.unpack_from('<Q', d, o + 0x18)[0]
        o += esz

INFLATE_BATCH = 32   # at most 512 KiB inflated per batch (16 KiB per chunk)
INFLATE_WINDOW = 8 << 20   # chunk_runs: stored bytes read at once
INFLATE_J = min(4, os.cpu_count() or 1)   # threads that inflate one large container (zlib and LZ4 release the GIL); past four the phone gains nothing

def chunk_runs(d, a, b, head):
    """The stored chunks of an IDRK entry (idrk_data) at d[a:b], in order, as lists of memoryviews: a chunk is some 10 KB, so INFLATE_WINDOW bytes are read at a time (Pokemon
    Pokopia's .fdata has 550,749 chunks; two reads each took a tenth of its split). head: the bytes before a chunk's stream, which start with its stored length (u16 with
    head 10, else u32); a zero length ends the entry"""
    fmt, need = '<H' if head == 10 else '<I', 0
    if b > len(d): raise zlib.error('truncated IDRK entry')
    while a + 4 <= b:
        buf = memoryview(d[a:min(b, a + max(INFLATE_WINDOW, need))])
        at, need, run = 0, 0, []
        while a + at + 4 <= b:
            if at + 4 > len(buf): need = 4; break
            n = struct.unpack_from(fmt, buf, at)[0]
            if not n:
                if run: yield run
                return
            if a + at + head + n > b: raise zlib.error('truncated IDRK chunk')
            if at + head + n > len(buf): need = head + n; break
            run.append(buf[at + head:at + head + n]); at += head + n
            if len(run) == INFLATE_BATCH:
                yield run
                run = []
        if run: yield run
        a += at

def idrk_data(d, a, b, flags, head=None, sink=None):
    """An entry's data. Flag 0x100000 alone = zlib in chunks (Age of Calamity): u32 stored length + a zlib stream each, a zero length ends; the chunks inflate to at most 16 KB.
    Flag 0x400000 = chunks of another form (ROMANCE OF THE THREE KINGDOMS 8 REMAKE): u16 stored length, 8 bytes that the reader does not need, the stream; a zero length ends, and each chunk
    inflates to at most 16 KB (0x4000, which LZ4 is given as the most). The streams are LZ4 blocks when 0x100000 is set too, zlib otherwise: of that game's 51,655 entries, 49,620 have flags
    0x500000, 2,026 have 0x400000 and 9 are stored (0); all of them inflate to the length in their header. Anything else is stored. head: only the first bytes.
    sink: a compressed entry's chunks are written to it (a file) as they inflate, and nothing is returned"""
    import zlib
    new, lz4b = flags & 0x400000, flags & 0x500000 == 0x500000
    if not flags & 0x500000: return d[a:min(b, a + head) if head else b]
    if lz4b:
        import lz4.block
        undo = lambda c: lz4.block.decompress(c, uncompressed_size=0x4000)
    else:
        def undo(c):
            dec = zlib.decompressobj()
            data = dec.decompress(c, 0x4001)
            if len(data) > 0x4000 or not dec.eof: raise zlib.error('oversized or truncated IDRK chunk')
            return data
    if head:
        if a + 4 > b: return b''
        cs = struct.unpack_from('<H' if new else '<I', d, a)[0]; a += 10 if new else 4
        if not cs: return b''
        if a + cs > b: raise zlib.error('truncated IDRK chunk')
        return undo(d[a:a + cs])[:head] if lz4b else zlib.decompressobj().decompress(d[a:a + min(cs, 1024)], head)
    out = []
    put = sink.write if sink is not None else out.append
    part = lambda run: b''.join(map(undo, run))
    runs = chunk_runs(d, a, b, 10 if new else 4)
    if b - a < 1 << 20 or INFLATE_J < 2:
        for run in runs: put(part(run))
    else:
        with cf.ThreadPoolExecutor(INFLATE_J) as ex:
            # A compressed window can expand to gigabytes. Limit both the write
            # size and the number of completed writes waiting for a slow sink.
            pending = collections.deque()
            for run in runs:
                pending.append(ex.submit(part, run))
                if len(pending) >= 2 * INFLATE_J: put(pending.popleft().result())
            while pending: put(pending.popleft().result())
    return None if sink is not None else b''.join(out)

IDRK_PART = 48 << 20   # idrk_jobs: stored bytes a range

def idrk_jobs(files):
    """files with each IDRK file larger than two IDRK_PART cut, at its place, into ranges of whole entries, one scan job each: (path, rel, ('IDRK', start, end)). Pokemon Pokopia keeps
    26,000 shader containers in one .fdata of 2.4 GB, which kept one core busy for most of its split while the others had nothing left. A file whose entries do not read
    stays one job, which says why"""
    from romfs import mmap
    out = []
    for f in files:
        jobs = []
        try:
            if os.path.getsize(f[0]) > 2 * IDRK_PART and not sequential_archive(f[0]):
                with open(f[0], 'rb') as fh:
                    if fh.read(8) in (IDRK, PDRK):
                        with mmap.mmap(fh.fileno(), 0, access=mmap.ACCESS_READ) as d:
                            lo = 0
                            for _, b, _, _ in idrk_entries(d):
                                if b - lo >= IDRK_PART: jobs.append((*f, ('IDRK', lo, b))); lo = b
                            if lo < len(d): jobs.append((*f, ('IDRK', lo, len(d))))
        except (OSError, ValueError, struct.error, SystemExit):
            jobs = []   # planning is optional: the whole file is one job, whose scan says what is wrong once
        out += jobs or [f]
    return out

def idrk_shaders(path, label, out, start=0, end=None):
    """Koei Tecmo's KTGL keeps its shaders in G2S containers ('_S2G3000', type KTID 0x7bcd279f in Age of Calamity: 23,108 entries in three RDB files, 2.3 GB inflated), each a material's variations
    as GLSLC compiler outputs (glslc_shaders). One '_DOK0000' container (type KTID 0x20a6a0bb, the engine's system resources; once in system.rdb.bin and once in the update's .bin1) holds 151 bare
    GLSLC outputs without a G2S wrapper, among them 21 shaders the first battle draws. No other entry type holds any. The RDB files are up to 3.8 GB, so they are mapped rather than read,
    and only entries whose data starts with one of those two magics are inflated. A container that inflates to more than SPOOL bytes (Pokémon Pokopia's 2.38 GiB .fdata) is
    inflated into a temporary file, read through a mapping, instead of joined in memory; its outputs go to out as they are found (a Shaders keeps one copy of each key)"""
    from romfs import mmap
    import tempfile
    with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as d:
        at = InFile(label, (len(d) if end is None else end) - start)
        for a, b, flags, n in idrk_entries(d, start, end):
            at.now(a - start)
            if idrk_data(d, a, b, flags, 4) not in (b'_S2G', b'_DOK'): continue
            where = f'{label}#IDRK@{a:#x}'
            if n > SPOOL and flags & 0x500000:
                with tempfile.TemporaryFile() as t:
                    idrk_data(d, a, b, flags, sink=t); t.flush()
                    if t.tell():
                        with mmap.mmap(t.fileno(), 0, access=mmap.ACCESS_READ) as c: glslc_shaders(c, where, need=False, sink=out)
            else: glslc_shaders(idrk_data(d, a, b, flags), where, need=False, sink=out)

SPOOL = 32 << 20   # idrk_shaders: a container larger than this inflates into a temporary file
LARGE = 256 << 20   # InFile: a file larger than this shows its progress as it is read
AT = None   # (files done, files in all) while pooled scans: InFile's count; (0, 0) in a worker interpreter, whose lines the parent completes (Interpreters)
STOPPED = None   # in a worker interpreter (serve): whether the parent asked it to stop

class InFile:
    """Progress inside one large file (the phone's card sat still for minutes on Pokopia's 2.38 GiB .fdata): 'progress: <done>/<total> <n>%' at most every 2 s, the files'
    count as pooled prints it and how far into this file; only for a file over LARGE bytes and in this process (AT)"""
    def __init__(self, label, size): self.size, self.t = size, time.monotonic()
    def now(self, pos):
        if AT and self.size > LARGE and time.monotonic() - self.t >= 2:
            print(f'progress: {AT[0]}/{AT[1]} {min(99, pos * 100 // self.size)}%', flush=True); self.t = time.monotonic()

G2S, SPKG = b'_S2G3000', b'SPKG'
def kt_gz(d):
    """Koei Tecmo's older chunked zlib (Fire Emblem: Three Houses: the compressed entries of DATA1.bin and the patch*/…/*.gz files): u32 chunk size (0x10000; Pokemon Pokopia's LD_C0_R.BIN also 0x20000 and 0x80000), u32 chunk count, u32 inflated length,
    u32 stored length of each chunk, then the chunks at 0x80 alignment, each a u32 length + one zlib stream, or the plain bytes when the stored length equals the chunk's inflated length (a short last
    chunk, or one that does not compress). → the inflated data, or None when d is not in that form"""
    import zlib
    if len(d) < 16: return None
    cs, n, tot = struct.unpack_from('<III', d)
    if cs < 0x10000 or cs & (cs - 1) or not n or n != (tot + cs - 1) // cs or 12 + 4 * n > len(d): return None
    sizes = struct.unpack_from(f'<{n}I', d, 12); o = (12 + 4 * n + 0x7f) & ~0x7f; out = []
    for i, s in enumerate(sizes):
        if o + s > len(d): return None
        if s == min(cs, tot - i * cs): out.append(bytes(d[o:o + s]))
        else:
            ln = struct.unpack_from('<I', d, o)[0]
            try: out.append(zlib.decompress(d[o + 4:o + 4 + ln]))
            except zlib.error: return None
        o = (o + s + 0x7f) & ~0x7f
    return b''.join(out)

def gust_gz(d):
    """Gust's chunked zlib (Atelier Ryza DX: 156 of its 4,112 *.elixir.gz files, among them PostEffect/pe_pack.elixir.gz with the post effects' 162 GLSLC outputs; the other 3,956 are plain
    'CRAE' archives): chunks of a u32 stored length and one zlib stream (16 KB inflated, the last shorter) until a zero length, which ends the file. → the inflated data, or None when d is
    not in that form"""
    import zlib
    o, out = 0, []
    while o + 4 <= len(d):
        n = struct.unpack_from('<I', d, o)[0]; o += 4
        if not n: return b''.join(out) if out and o == len(d) else None
        if o + n > len(d) or d[o] != 0x78: return None
        z = zlib.decompressobj()
        try: out.append(z.decompress(d[o:o + n]))
        except zlib.error: return None
        if not z.eof or z.unused_data: return None
        o += n
    return None

def kt_shaders(d, label, out):
    """Three Houses' KTGL keeps its shaders in SPKG packages (patch*/nx/shader/*.spkg, and 132 entries of DATA1.bin), each holding G2S containers ('_S2G3000', as in Age of Calamity) of GLSLC outputs,
    and in '_SPK4100' packages without G2S (DATA1.bin entry 549, the post effects: 27 outputs); map and model archives in DATA1.bin carry packages of their own. So every inflated file or entry is
    searched for GLSLC outputs, and its SARC archives (the Nintendo layouts, 2D UI) for BNSH, as everywhere else"""
    z = kt_gz(d)
    if z is not None: d = z
    if b'\x91\x68\x86\x19' in d: out.extend(glslc_shaders(d, label, need=False))
    if d[:4] == b'SARC' or b'BNSH\0\0\0\0' in d: scan_blob(d, label, out)

def linkdata_index(path):
    """The index beside a LINKDATA archive, or None: Three Houses' DATA0.bin beside DATA1.bin, Pokemon Pokopia's LI_C0_R.IDX beside LD_C0_R.BIN (247 MB, 12,298 records, 700 GLSLC outputs: the same records and chunks)"""
    name = os.path.basename(path)
    idx = 'DATA0.bin' if name == 'DATA1.bin' else 'LI_' + name[3:-4] + '.IDX' if name.startswith('LD_') and name.endswith('.BIN') else None
    idx = idx and os.path.join(os.path.dirname(path), idx)
    return idx if idx and os.path.exists(idx) else None

def linkdata_jobs(path, rel, parts=64):
    """A LINKDATA archive's index (linkdata_index; Three Houses' DATA1.bin is 6.9 GB) has 32-byte entries {u64 offset, u64 inflated length, u64 stored length, u64 compressed}. The entries are split into
    ranges of about equal stored size, one scan job each. → [(path, rel, (first entry, end entry)), …], or None when there is no index beside the file"""
    idx = linkdata_index(path)
    if not idx: return None
    n = os.path.getsize(idx) // 32; step = os.path.getsize(path) / parts; jobs, lo = [], 0
    with open(idx, 'rb') as f: ents = [struct.unpack('<QQQQ', f.read(32)) for _ in range(n)]
    for i in range(1, n + 1):
        if i == n or ents[i][0] >= (len(jobs) + 1) * step: jobs.append((path, rel, (lo, i))); lo = i
    return jobs

def linkdata_shaders(path, rel, rng, out):
    from romfs import mmap
    index = linkdata_index(path)
    if not index: return red(f'{path}: the LINKDATA index its scan jobs were planned from is gone')
    with open(index, 'rb') as f: idx = f.read()
    with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as d:
        for i in range(*rng):
            off, n, stored, comp = struct.unpack_from('<QQQQ', idx, i * 32)
            if n: kt_shaders(d[off:off + (stored if comp else n)], f'/{rel}#{i}', out)

KPKA = b'KPKA'
KPKA_BLOCKS = 0x20         # header feature: a block table follows the entries
KPKA_HASH_TABLE = 0x40     # header feature: {u32 count, u32 pad} + count * 16-byte hash pairs between the entries and the block table (Resident Evil Requiem patch PAKs; 350, from upstream nxnative)
KPKA_KNOWN_FEATURES = KPKA_BLOCKS | KPKA_HASH_TABLE
KPKA_IN_BLOCKS = 0x1000000   # entry attribute: the entry's data is in the block table's blocks
SDF_STAGES = ['vs', 'hs', 'ds', 'gs', 'ps', 'cs']   # an SDF entry's stage offsets, in BNSH order
def kpka_entries(path):
    """Capcom's RE Engine PAK (Monster Hunter Rise: re_chunk_000.pak plus 16 .patch_NNN.pak, 19.6 GB): 'KPKA', u8 version 4, u8 minor version, u16 features, u32 count, u32 fingerprint,
    then count 0x30-byte entries {u64 path hash, u64 offset, u64 stored length, u64 length, u64 attributes, u64 checksum}. Monster Hunter Rise's PAKs are minor version 0 with no feature
    (its path hash is two u32 murmur hashes, lower- then upper-case path); PRAGMATA's (Switch 2) are minor version 2 with feature KPKA_BLOCKS (kpka_blocks).
    Attribute bits 0-3: 0 stored, 1 raw deflate, 2 zstd. → [(path hash, offset, stored length, length, attributes)]"""
    with open(path, 'rb') as f:
        h = f.read(16)
        if h[:4] != KPKA: return None
        ver, feat, n = h[4], struct.unpack_from('<H', h, 6)[0], struct.unpack_from('<I', h, 8)[0]
        if ver != 4 or feat & ~KPKA_KNOWN_FEATURES: red(f'{path}: PAK version {ver}, features {feat:#x}: only version 4 with a plain entry table, a block table (0x20), or a 0x40 hash table, is known')
        t = f.read(0x30 * n)
    return [e[:5] for e in struct.iter_unpack('<Qqqqqq', t)]

@functools.lru_cache(maxsize=8)
def kpka_blocks(path):
    """The block table of a PAK with feature KPKA_BLOCKS (PRAGMATA's re_chunk_000.pak: 51,006 blocks, 3,288 of its 88,582 entries, the Wwise packs and movies), right after the entries:
    u32 block length (0x80000), u32 block count, then one u64 per block, its stored length in bits 42-63 and its offset in the file in bits 0-41. A block whose stored length is the block length
    is stored, any other is one zstd frame of a whole block (the last block of an entry is padded). An entry with attribute KPKA_IN_BLOCKS starts at the block its offset field names, and its
    stored length is the sum of its blocks' stored lengths. → (block length, [(offset, stored length)]), or None"""
    with open(path, 'rb') as f:
        h = f.read(16)
        if h[:4] != KPKA: return None
        feat, n = struct.unpack_from('<HI', h, 6)
        if not feat & KPKA_BLOCKS: return None
        f.seek(16 + 0x30 * n)
        if feat & KPKA_HASH_TABLE:   # Resident Evil Requiem: the 0x40 table sits between the entries and the block table
            cnt, _ = struct.unpack('<II', f.read(8))
            f.seek(cnt * 16, 1)
        bl, nb = struct.unpack('<II', f.read(8))
        return bl, [(b & (1 << 42) - 1, b >> 42) for b in struct.unpack(f'<{nb}Q', f.read(8 * nb))]

def kpka_block_data(d, e, blocks, head=None):
    """An entry with attribute KPKA_IN_BLOCKS: its (still compressed, attribute bits 0-3) bytes, joined from its blocks"""
    bl, bs = blocks; out = bytearray(); want = min(head or e[3], e[3]); i = e[1]
    while len(out) < want:
        if i >= len(bs): red(f'PAK entry {e[0]:016x}: block {i} is past the block table ({len(bs)} blocks)'); return bytes(out)
        off, n = bs[i]; raw = d[off:off + n]
        out += raw if n == bl else zstd_mod().decompress(raw); i += 1
    return bytes(out[:want])

def kpka_data(d, e, head=None, blocks=None):
    """An entry's data (head: only its first bytes); blocks: kpka_blocks of its PAK, for an entry with attribute KPKA_IN_BLOCKS"""
    import zlib
    _, off, csz, usz, attr = e
    if attr & KPKA_IN_BLOCKS:
        if not blocks: return red(f'PAK entry {e[0]:016x}: its data is in blocks, but its PAK has no block table')
        if attr & 0xf: return red(f'PAK entry {e[0]:016x}: compression {attr & 0xf} inside blocks is not known')
        return kpka_block_data(d, e, blocks, head)
    raw = d[off:off + csz]
    if attr & 0xf == 0: return raw[:head] if head else raw
    if attr & 0xf == 1: return zlib.decompressobj(-15).decompress(raw, head or 0)
    if attr & 0xf == 2:
        zstd = zstd_mod()
        if not head: return zstd.decompress(raw)
        return zstd.ZstdDecompressor().decompress(raw, max_length=head)
    red(f'PAK entry {e[0]:016x}: compression {attr & 0xf} is not known')

def kpka_jobs(files, parts=64):
    """The game reads its PAKs as one view: a path in a later patch PAK (re_chunk_000.pak.patch_NNN.pak, in name order after re_chunk_000.pak) replaces the same path hash in earlier ones.
    Only the newest copy of each path is scanned, so shaders of replaced files do not enter the tables. → ([(path, rel, entries), …] in about equal stored sizes, the PAK paths taken)"""
    paks = [(p, r) for p, r in files if p.endswith('.pak') and kpka_entries(p) is not None]
    if not paks: return [], set()
    view = {}
    for p, r in sorted(paks, key=lambda x: x[1]):
        for e in kpka_entries(p): view[e[0]] = (p, r, e)
    jobs, cur, size, step = [], collections.defaultdict(list), 0, sum(e[2] for _, _, e in view.values()) / parts
    for p, r, e in sorted(view.values(), key=lambda x: (x[1], x[2][1])):
        cur[(p, r)].append(e); size += e[2]
        if size >= step: jobs += [(p_, r_, tuple(es)) for (p_, r_), es in cur.items()]; cur, size = collections.defaultdict(list), 0
    jobs += [(p_, r_, tuple(es)) for (p_, r_), es in cur.items()]
    return jobs, {p for p, _ in paks}

SDF_LAYOUTS = ((0x10, 0x108, 0, 8), (0x10, 0x110, 8, 0x58), (0x18, 0x110, 8, 0x58), (0x18, 0x110, 8, 0x60), (0x10, 0x108, 8, 0x58))   # (first entry, entry length, the stage record's lengths at, its control section at), sdf_shaders
def _stage_matches(st, ctl, code):
    if nvn2_ctl(ctl):
        got = nvn2_stage(ctl, code)
        return got == st or (st, got) == ('hs', 'ms')
    return st == 'cs' or sph_stage(code) == st

def sdf_layout(d, n, label):
    """The one SDF_LAYOUTS entry under which every stage offset of every entry leads to a control section; every layout is SDF version 1"""
    def fits(lay, check_stage=False):
        base, size, lens, at = lay
        end = base + size * n
        if end > len(d): return False
        any_off = False
        for i in range(n):
            offs = struct.unpack_from('<6Q', d, base + size * i + 0x10)
            for st, o in zip(SDF_STAGES, offs):
                if not o: continue
                any_off = True
                if o < end or o + at + 4 > len(d) or d[o + at:o + at + 4] != CTL_MAGIC: return False
                if check_stage:
                    if o + lens + 8 > len(d): return False
                    nctl, ncode = struct.unpack_from('<II', d, o + lens)
                    if o + at + nctl + ncode > len(d): return False
                    ctl, code = d[o + at:o + at + nctl], d[o + at + nctl:o + at + nctl + ncode]
                    if not _stage_matches(st, ctl, code): return False
        return any_off
    lay = [x for x in SDF_LAYOUTS if fits(x)]
    if len(lay) > 1:
        narrowed = [x for x in lay if fits(x, check_stage=True)]
        if len(narrowed) == 1: return narrowed[0]
        if n == 1 and narrowed and len({(b, l, a) for b, _, l, a in narrowed}) == 1:
            return max(narrowed, key=lambda x: x[1])
    if len(lay) != 1: red(f'{label}: the SDF entries fit {len(lay)} of the {len(SDF_LAYOUTS)} known layouts')
    return lay[0]

def sdf_shaders(d, label):
    """RE Engine shader definition ('SDF\\0'): u16 version 1, u16 entry count, then one of five layouts (sdf_layout picks the one the file's offsets fit). Each entry has six u64 offsets at +0x10
    (vertex, hull, domain, geometry, pixel, compute; 0 = no stage), each to a stage record of {u32 control length, u32 code length} followed by the control section and the code area. Compute code has no header.
    · Monster Hunter Rise (2,685 SDF files in its PAKs, SDK 11) and Ghost Trick: a u64, then 0x108-byte entries from +0x10; the record is the two lengths, then the control section.
    · Street Fighter 6 (Switch 2, NVN2): a u64, then 0x108-byte entries from +0x10 with PRAGMATA's 0x58-byte stage record headers (lengths at +8).
    · Kunitsu-Gami: Path of the Goddess (Switch 2, NVN2): a u64, then PRAGMATA's 0x110-byte entries from +0x10 with 0x58-byte stage record headers.
    · PRAGMATA (759 files, Switch 2, NVN2): two u64s, then 0x110-byte entries from +0x18 (entry +0: the offset of its name); the record is a 0x58-byte header, the lengths at +8 after a u64 hash,
      then the control section.
    · Resident Evil 4 (Switch 2, NVN2; 23 of its 821 SDF files hold entries, 20,311 stage records): PRAGMATA's entries, with a 0x60-byte record header (the control section at +0x60).
    The stages of one entry form a program, so its vertex / pixel stages are a pair"""
    ver, n = field(d, '<HH', 4, f'{label} SDF header'); out = []
    if not ver and not n: return out   # an empty definition: 16 bytes, version 0, no entries
    if ver != 1: red(f'{label}: SDF version {ver}')
    if not n: return out
    base, size, lens, at = sdf_layout(d, n, label)
    for i in range(n):
        offs = field(d, '<6Q', base + size * i + 0x10, f'{label} SDF entry {i}')
        for st, o in zip(SDF_STAGES, offs):
            if not o: continue
            nctl, ncode = field(d, '<II', o + lens, f'{label} SDF entry {i} {st}'); b = span(d, o + at, nctl + ncode, f'{label} SDF entry {i} {st}'); ctl, code = b[:nctl], b[nctl:]
            why = check(label, st, ctl, code)
            if not why and nvn2_ctl(ctl):   # NVN2: the stage from the control section or the SPH (nvn2_stage); PRAGMATA keeps its 1,407 mesh shaders in the hull slot
                got = nvn2_stage(ctl, code)
                if got == st or (st, got) == ('hs', 'ms'): st = got
                else: why = f'the stage ({got}) does not match the entry slot'
            elif not why and st != 'cs' and sph_stage(code) != st: why = 'the SPH stage does not match the entry slot'
            if why: red(f'{label} SDF entry {i} {st}: {why}')
            out.append((f'{label}#SDF#var{i}', st, ctl, code))
    return out

def kpka_shaders(path, rel, ents, out):
    from romfs import mmap
    blocks = kpka_blocks(path)
    with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as d:
        for e in ents:
            if e[3] < 0x10: continue
            head = kpka_data(d, e, 4, blocks)
            if head == b'SDF\0': out.extend(sdf_shaders(kpka_data(d, e, blocks=blocks), f'/{rel}#{e[0]:016x}'))
            elif head == OCIO: out.extend(ocio_shaders(kpka_data(d, e, blocks=blocks), f'/{rel}#{e[0]:016x}'))

OCIO = b'OCIO'
def ocio_shaders(d, label):
    """RE Engine's OpenColorIO pipelines ('OCIO'): the colour transforms the frame's last passes draw with (PRAGMATA: its tonemap and display transform; the frame's final composite had no shaders
    without them, so the picture came out cyan-saturated with each new subtitle drawn over the old ones). Their shaders are stage records as in the game's SDF files (SDF_LAYOUTS): a header with the
    control section's and the code area's lengths at +8 (0x58 bytes in PRAGMATA, 0x60 in Resident Evil 4), the control section, the code area. Found by scanning for NVN2 control sections whose
    record header names their length and whose +0x44 names the code area's after them, since the file's own tables are not known. The records are packed: to 4 bytes in PRAGMATA's larger files
    (8ae6c7ee83bc0563: 63 of its 65 records; compute 2ceb3ec288321a37 at 0x3a9f3c), to 1 in Resident Evil 4's (3472b3eda9a8c309: control sections at 0x3712f3, 0x37173b, ...), so any offset is
    tried. Single stages: the program a pipeline pairs them into is in those tables"""
    out, other = [], 0
    for m in re.finditer(re.escape(CTL_MAGIC), d):
        c = m.start()
        for hl in (0x58, 0x60):   # the record header's length: its lengths are at c - hl + 8
            if c < hl: continue
            nctl, ncode = struct.unpack_from('<II', d, c - hl + 8)
            ctl, code = d[c:c + nctl], d[c + nctl:c + nctl + ncode]
            if len(code) == ncode and nctl and (not nvn2_ctl(ctl) or struct.unpack_from('<I', ctl, 0x44)[0] == ncode): break
        else: continue
        if not nvn2_ctl(ctl): other += 1; continue
        st = nvn2_stage(ctl, code)
        if (why := check(label, st, ctl, code)): red(f'{label} OCIO record @{c - hl:#x} {st}: {why}'); continue
        out.append((f'{label}#OCIO@{c - hl:x}', st, ctl, code))
    if other: print(f'[RED] {label}: {other} control sections of a GPU other than NVN2 in an OCIO file are left out (no such file has been read yet)', file=sys.stderr)
    return out

PKZL, PGDAT = b'pkzl', b'DAT\0'
PG_STAGES = {b'VSO\0': 'vs', b'HSO\0': 'hs', b'DSO\0': 'ds', b'GSO\0': 'gs', b'PSO\0': 'ps', b'CSO\0': 'cs'}
def pkz_entries(path):
    """A PlatinumGames PKZ archive (Bayonetta 3: 72 in the RomFS root, 14 GB): 'pkzl', u32 version 0x20000, u64 archive length, u32 file count, u32 entry table offset (0x20), u32 name table length,
    u32 alignment (0x1000); then one 0x20-byte entry per file {u32 name offset, u32 compression name offset (both into the name table right after the entries), u64 length, u64 offset,
    u64 stored length}. ASTRAL CHAIN's version 0x10000 uses the same layout (82 archives, 8,556 ZStandard entries); its last header word is zero instead of the v2 alignment.
    The compression is named per entry: 'OodleKraken' (main+0xcbdf80 maps it to 0xc9 and reads it through Oodle's streaming decoder), 'ZStandard' (0x65) or 'None'.
    → [(name, compression, offset, stored length, length)], or None when path is no PKZ"""
    with open(path, 'rb') as f:
        h = f.read(0x20)
        if h[:4] != PKZL: return None
        ver, _, n, eo, nl = struct.unpack_from('<IQIII', h, 4)
        if ver not in (0x10000, 0x20000): red(f'{path}: PKZ version {ver:#x}: only 0x10000 and 0x20000 are known')
        f.seek(eo); t = f.read(0x20 * n + nl)
    nm = lambda o: t[0x20 * n + o:t.index(b'\0', 0x20 * n + o)].decode()
    return [(nm(a), nm(c), off, csz, usz) for a, c, usz, off, csz in struct.iter_unpack('<IIQQQ', t[:0x20 * n])]

def pkz_jobs(files, parts=64):
    """Every entry of every PKZ in ranges of about equal stored length (all of Bayonetta 3's shaders are in root_000.pkz, but no file name is relied on). → ([(path, rel, entries), …], the PKZ paths)"""
    pk = [(p, r, pkz_entries(p)) for p, r in files if p.endswith('.pkz')]
    pk = [x for x in pk if x[2] is not None]
    jobs, step = [], sum(e[3] for _, _, es in pk for e in es) / parts
    for p, r, es in pk:
        cur, size = [], 0
        for e in es:
            cur.append(e); size += e[3]
            if size >= step: jobs.append((p, r, tuple(cur))); cur, size = [], 0
        if cur: jobs.append((p, r, tuple(cur)))
    return jobs, {p for p, _, _ in pk}

def pkz_shaders(path, rel, ents, out):
    """A range of PKZ entries (pkz_jobs), each decoded and scanned like a loose file: Oodle Kraken through the game's own decoder in the Mac host (oodle)"""
    with open(path, 'rb') as f:
        for name, comp, off, csz, usz in ents:
            f.seek(off); c = f.read(csz)
            if comp == 'None': d = c
            elif comp == 'OodleKraken': d = oodle(c, usz)
            elif comp == 'ZStandard': d = zstd_mod().decompress(c)
            else: red(f'/{rel}/{name}: compression {comp!r} is not known')
            if len(d) != usz: red(f'/{rel}/{name}: {len(d)} bytes decoded, the entry says {usz}')
            scan_blob(d, f'/{rel}/{name}', out)

CPK = b'CPK '
def cpk_jobs(files, parts=64, names=None):
    """Every entry of every CRI CPK archive in ranges of about equal length (Bayonetta 2: six in the RomFS root, 9.5 GB, 6,091 files, 12 GB of them CRILAYLA-compressed; its shaders are BNSH
    files in shader.dat, shader2.dat and shadereff.dat, but no file name is relied on). → ([(path, rel, entries), …], the CPK paths)
    names ({rel: entry names}, the targeted scan's, cpk_map_entries): only those entries of that CPK, when it has every one of them (Persona 5 Royal: its 30,646 shaders are in 10
    GSC files of ALL_USEU.CPK, which the scan otherwise reads whole in 63 ranges, about 30 min of the phone's split); else every entry. The targeted scan's tables are compared with
    the profile's afterwards (profile_differs), and a difference falls back to the full scan, so a shader outside these entries is never lost"""
    import cpk
    with_head = []
    for p, r in files:
        if p.lower().endswith('.cpk'):
            with open(p, 'rb') as f: h = f.read(4)
            if h != CPK: continue
            try:
                es = cpk.files(p)
                if names and names.get(r):
                    # a name is an entry, or a member path inside one ('<entry>/<member>': an archive in the CPK)
                    ent = {e[0] for e in es}
                    hit = {n: next((n[:i] for i in [len(n)] + [i for i in range(len(n) - 1, 0, -1) if n[i] == '/'] if n[:i] in ent), None) for n in names[r]}
                    if all(hit.values()):
                        want_e = set(hit.values()); keep = [e for e in es if e[0] in want_e]
                        print(f'targeted CPK: /{r}: {len(keep):,} of {len(es):,} entries hold the shaders of the profile\'s shader_map.tsv; only these are read', flush=True); es = keep
                    else: print(f'[RED] /{r}: {sum(1 for v in hit.values() if not v):,} of the map\'s entries are not in the CPK; every entry is read', flush=True)
                with_head.append((p, r, es))
            except (ValueError, struct.error, KeyError, UnicodeDecodeError) as e:   # a layout cpk.py does not read: scanned as a loose file, as before CPKs were read (13 Sentinels and Catherine: Full Body were not checked)
                print(f'[RED] /{r}: the CPK cannot be read ({e}); scanned as one file', flush=True)
    jobs, step = [], sum(e[3] for _, _, es in with_head for e in es) / parts
    for p, r, es in with_head:
        cur, size = [], 0
        for e in es:
            cur.append(e); size += e[3]
            if size >= step: jobs.append((p, r, tuple(cur))); cur, size = [], 0
        if cur: jobs.append((p, r, tuple(cur)))
    return jobs, {p for p, _, _ in with_head}

def cpk_shaders(path, rel, ents, out):
    """A range of CPK entries (cpk_jobs), each decoded (CRILAYLA or stored) and scanned like a loose file"""
    import cpk
    for e in ents:
        try: d = cpk.read(path, e)
        except (ValueError, IndexError) as x:   # a compression cpk.py does not decode: the entry is left out, and the split goes on
            print(f'[RED] /{rel}/{e[0]}: {x}; not scanned', flush=True); continue
        scan_blob(d, f'/{rel}/{e[0]}', out)

# Media.Vision's MVGL archives in their 64-bit layout (Digimon Story Time Stranger, 010062E01FE0C000: 176,835 entries in app_0.nx64.mvgl, 6.2 GB; The Hundred Line -Last Defense Academy-,
# 010093C0215B4000). Read whole, the 6.2 GB archive failed on macOS (one read() of more than 2 GB: OSError EINVAL) and gave no shader. Its shaders are the archive's 'shad' entries (the
# archive's own type field, not a file name): 28,354 vertex and 28,354 pixel shaders, each one LZ4 block holding an NX?S container (nxsh_shader). mvgl.py reads the 32-bit layout of Digimon
# Story Cyber Sleuth (an OpenGL game, its shader table empty), which mvgl_wide refuses, so those archives are scanned as before
MVGL = b'MDB1'

def mvgl_wide(h):
    """The data entry size (16 or 24) of a 64-bit MVGL archive from its first 0x20 bytes, 0 for any other file. Layout, little-endian: +0x00 'MDB1', u32 tree entries, u32 name entries,
    u32 data entries, u64 data start, u64 archive size; from +0x20 the tree entries (16 bytes: u32 compare bit, u32 data index, 0xffffffff for the root and inner nodes, u32 left, u32 right),
    the name entries by tree index (0x80 bytes: char[4] extension, char[0x7c] name), then the data entries: Digimon Story Time Stranger's 16 bytes (u64 offset from the data start, u32 length,
    u32 stored length), The Hundred Line's 24 (u64 each). The layout and the entry size are told by the tables ending exactly at the data start, 16 tried first, so Digimon's archives read
    as 16 whatever 24 would give; the 32-bit layout (u16 counts, u32 start) does not end its tables at a 64-bit start"""
    if len(h) < 0x20 or h[:4] != MVGL: return 0
    nt, nn, nd, start = struct.unpack_from('<IIIQ', h, 4)
    tables = 0x20 + nt * 16 + nn * 0x80
    return 16 if tables + nd * 16 == start else 24 if tables + nd * 24 == start else 0

def mvgl_index(f):
    """{'name.ext': (archive offset, length, stored length)} of the 64-bit MVGL archive open in f (mvgl_wide); ValueError for tables that do not fit the file. Names are '\\'-separated paths"""
    f.seek(0); h = f.read(0x20); de = mvgl_wide(h)
    if not de: raise ValueError('not a 64-bit MVGL archive')
    nt, nn, nd, start = struct.unpack_from('<IIIQ', h, 4)
    size = f.seek(0, 2)
    if start > size: raise ValueError(f'its tables take {start:#x} bytes, the file has {size:#x}')
    f.seek(0x20); t = f.read(start - 0x20)
    if len(t) != start - 0x20: raise ValueError(f'its tables take {start:#x} bytes, the file has {0x20 + len(t):#x}')
    at_names, at_data, files = nt * 16, nt * 16 + nn * 0x80, {}
    for k in range(nt):
        idx = struct.unpack_from('<I', t, k * 16 + 4)[0]
        if idx == 0xffffffff: continue
        if idx >= nd or k >= nn: raise ValueError(f'tree entry {k}: data entry {idx} of {nd}, name entry {k} of {nn}')
        nm = t[at_names + k * 0x80:at_names + (k + 1) * 0x80]
        off, n, cn = struct.unpack_from('<QII' if de == 16 else '<QQQ', t, at_data + idx * de)
        files[nm[4:].split(b'\0')[0].decode('latin1') + '.' + nm[:4].rstrip(b'\0 ').decode('latin1')] = (start + off, n, cn)
    return files

def mvgl_jobs(files, parts=64):
    """Every 'shad' entry of every 64-bit MVGL archive, in ranges of about equal stored length. → ([(path, rel, (MVGL, ((entry name, offset, length, stored length), …))), …], the archive
    paths): each range carries its entries' places, so a job does not read the tables again (Digimon Story Time Stranger's are 28 MB). An archive whose tables do not read is left out
    with a red line, as ue_legacy_jobs leaves out a pak, and is not scanned as a loose file either (a 6.2 GB read fails)"""
    arcs, bad = [], set()
    for p, r in files:
        if not p.lower().endswith('.mvgl'): continue
        with open(p, 'rb') as f:
            if not mvgl_wide(f.read(0x20)): continue   # the 32-bit layout, and Cyber Sleuth's CRI AFS2 sound banks under the same extension: scanned as before
            try: es = mvgl_index(f)
            except (OSError, ValueError, struct.error) as e:
                print(f'[RED] /{r}: the MVGL archive cannot be read ({e}); its shaders are left out', flush=True); bad.add(p); continue
        arcs.append((p, r, [(n, *es[n]) for n in sorted(es) if n.endswith('.shad')]))
    jobs, step = [], max(1, sum(e[3] for _, _, es in arcs for e in es) / parts)
    for p, r, es in arcs:
        cur, size = [], 0
        for e in es:
            cur.append(e); size += e[3]
            if size >= step: jobs.append((p, r, (MVGL, tuple(cur)))); cur, size = [], 0
        if cur: jobs.append((p, r, (MVGL, tuple(cur))))
    return jobs, {p for p, _, _ in arcs} | bad

def nxsh_shader(d, label):
    """One NX?S container (NXVS vertex, NXFS pixel): +0x04 its length, +0x0c / +0x10 the control section's offset and length, +0x14 / +0x18 the code area's"""
    n, _, co, cn, ko, kn = field(d, '<IIIIII', 4, f'{label} NX?S header')
    if n != len(d): red(f'{label}: the NX?S header says {n:#x} bytes, the entry has {len(d):#x}')
    ctl, code = span(d, co, cn, f'{label} control section'), span(d, ko, kn, f'{label} code area')
    st = 'cs' if code[:4] == CS_MAGIC else sph_stage(code) if code[:4] == GFX_MAGIC else None
    why = check(label, st, ctl, code) if st else 'unknown shader stage'
    if why: red(f'{label}: {why}')
    return (label, st, ctl, code)

NXSH = re.compile(rb'NX[VFCGHD]S')
def nxsh_in(d, label, skip):
    """Every NX?S container inside d whose header holds (control section at +0x40, the code area after it, both inside its length) and whose shader passes the checks: the shaders,
    and each container's span added to skip. Digimon Story Time Stranger keeps its engine's own shaders in main as such containers (172 pixel, 28 vertex, 2 compute), the first scene's
    among them; raw_shaders' control-section rules paired none of them (the code area lies after the control section's assembly text, not at its own length) and the game drew black"""
    out = []
    for m in NXSH.finditer(d):
        a = m.start()
        if a & 3 or a + 0x1c > len(d): continue
        n, _, co, cn, ko, kn = struct.unpack_from('<IIIIII', d, a + 4)
        if co != 0x40 or not (0x40 <= ko and ko + kn <= n) or a + n > len(d) or d[a + co:a + co + 4] != CTL_MAGIC or co + cn > ko: continue
        ctl, code = d[a + co:a + co + cn], d[a + ko:a + ko + kn]
        st = 'cs' if code[:4] == CS_MAGIC else sph_stage(code) if code[:4] == GFX_MAGIC else None
        if not st or check(label, st, ctl, code): continue
        out.append((f'{label}#NXSH@{a:#x}', st, ctl, code)); skip.append((a, a + n))
    return out

def mvgl_shaders(path, rel, ents, out):
    """A range of a 64-bit MVGL archive's 'shad' entries (mvgl_jobs), labelled /<archive>/<entry path>: an entry whose stored length is below its length is one LZ4 block; an NX?S
    container is read by its header, anything else scanned like a loose file"""
    with open(path, 'rb') as f:
        for nm, off, n, cn in ents:
            label = f'/{rel}/' + nm.replace('\\', '/')
            f.seek(off); d = f.read(cn)
            if len(d) != cn: red(f'{label}: {len(d)} of its {cn} stored bytes are in the archive')
            if cn > n: red(f'{label}: {cn} bytes stored for {n}, more than an LZ4 block or a stored entry takes')
            if cn < n:
                import lz4.block
                try: d = lz4.block.decompress(d, uncompressed_size=n)
                except lz4.block.LZ4BlockError as e: red(f'{label}: invalid LZ4 block: {e}')
                if len(d) != n: red(f'{label}: its LZ4 block holds {len(d)} of {n} bytes')
            if d[:2] == b'NX' and d[3:4] == b'S': out.append(nxsh_shader(d, label))
            else: scan_blob(d, label, out)

# TT Games' DAT archives (ttdat.py), LEGO CITY UNDERCOVER (010085500130A000): read whole, its archives gave only main's 331 shaders; read file by file, 24,393
TTDAT = 'TT Games DAT'   # job tag of a range of a DAT archive's files (ttdat_jobs)
def ttdat_jobs(files, parts=64):
    """Every file of every TT Games DAT archive (found by its index, not its name) in ranges of about equal length: LEGO CITY UNDERCOVER's five, 14.7 GB of files, 61,000 of them RFPK-
    compressed; its shaders are BNSH files in the .nnx_shaders resources, but no file name is relied on. → ([(path, rel, (TTDAT, files)), …], the DAT paths). An archive whose index does
    not read (another index version) is scanned as one file, as before"""
    import ttdat
    dats = []
    for p, r in files:
        if not ttdat.is_ttdat(p): continue
        try: dats.append((p, r, ttdat.files(p)))
        except (ValueError, struct.error) as e: print(f'[RED] /{r}: the DAT index cannot be read ({e}); scanned as one file', flush=True)
    jobs, step = [], max(sum(e[3] for _, _, es in dats for e in es) / parts, 1)
    for p, r, es in dats:
        cur, size = [], 0
        for e in es:
            cur.append(e); size += e[3]
            if size >= step: jobs.append((p, r, (TTDAT, tuple(cur)))); cur, size = [], 0
        if cur: jobs.append((p, r, (TTDAT, tuple(cur))))
    return jobs, {p for p, _, _ in dats}

def ttdat_shaders(path, rel, ents, out):
    """A range of a DAT archive's files (ttdat_jobs), each decoded (RFPK / ZIPX chunks, or stored) and scanned like a loose file; labels /<DAT>/<path in the archive>"""
    import ttdat
    with open(path, 'rb') as f:
        for e in ents:
            try: d = ttdat.read(path, e, f)
            except ValueError as x: print(f'[RED] /{rel}/{e[0]}: {x}; not scanned', flush=True); continue
            scan_blob(d, f'/{rel}/{e[0]}', out)

def runtime_nros(romfs, mainnso):
    """[(name, bytes)] the NROs the game runs that no RomFS file holds, read like main: DM_NRO_DIR's *.nro when it is set (the desktop packer's collection, the NSP script's
    capture), else the NROs a boot stub packs into main (dm/tools/boot_nro.py) that the RomFS's NRRs register (Mario Tennis Fever's whole game code). The phone's Prepare
    runs the split without DM_NRO_DIR, so the split takes them from the version's own ExeFS itself; loose NROs in the RomFS are scanned as RomFS files anyway"""
    d = os.environ.get('DM_NRO_DIR')
    if d: return [(os.path.basename(n), open(n, 'rb').read()) for n in sorted(glob.glob(os.path.join(d, '*.nro')))]
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools'))
    import nro_collect
    want = nro_collect.nrr_hashes(romfs)
    if not want: return []
    got = {}
    for _, body in nro_collect.boot_stub_nros(romfs, os.path.dirname(mainnso)):
        h = hashlib.sha256(body).digest()
        if h in want: got.setdefault(h, body)
    return [(f'nro{i}.nro', got[h]) for i, h in enumerate(sorted(got))]   # named as nro_collect.py names them (nro<i>, hash order): the map's source column is the desktop split's

CRA = b'CRA.'
def cra_jobs(files, parts=64, nros=()):
    """Every file of Camelot's archive in ranges of about equal length (Mario Tennis Fever: the whole game in rom:/42, 8,671 files, 7.6 GB; cra.py). Its index is in the NRO the game decodes at run time,
    one of nros (runtime_nros). → ([(path, rel, entries), …], the archive paths)"""
    jobs, arcs = [], set()
    for p, r in files:
        with open(p, 'rb') as f: h = f.read(4)
        if h != CRA: continue
        import cra
        idx = None
        for _, body in nros:
            try: idx = cra.index(body); break
            except cra.Error: continue
        if idx is None: red(f'/{r}: a CRA archive, and none of the game\'s {len(nros)} NROs (DM_NRO_DIR {os.environ.get("DM_NRO_DIR")}, else those a boot stub packs into main) holds its file table')
        es = idx.files()
        step = sum(e[2] for e in es) / parts
        cur, size = [], 0
        for e in es:
            cur.append(e); size += e[2]
            if size >= step: jobs.append((p, r, tuple(cur))); cur, size = [], 0
        if cur: jobs.append((p, r, tuple(cur)))
        arcs.add(p)
    return jobs, arcs

def cra_shaders(path, rel, ents, out):
    """A range of a CRA archive's files, unscrambled and scanned like loose files; sound and movies (their magics: FSTM, EBML) are left out by their first block, as unscrambling is the slow part"""
    import cra
    with open(path, 'rb') as f:
        for e in ents:
            if cra.head(f, e)[:4] in (b'FSTM', b'\x1aE\xdf\xa3'): continue
            scan_blob(cra.undo(cra.read(f, e)), f'/{rel}/{e[1]}', out)

PDAT, PDAT_PMAP = b'PDAT', b'PMAP'
PDAT_ZSTD, PDAT_CTL, PDAT_SPAN = b'\x28\xb5\x2f\xfd', CTL_MAGIC + b'\xc9\0\0\0', 1 << 20   # a PMAP frame never takes up 1 MB (the largest of Kirby Air Riders' 27,299: 186 KB inflated); pdat_shaders stops if one does
PDAT_HEAD = 0x21000   # a frame's header and whole first block (128 KB at most): zstd gives no output before it has the block

def pdat_jobs(files, parts=64):
    """The .dat archives of Kirby Air Riders' engine (phx; magic PDAT) in byte ranges of about equal length: 16.6 GB of records, each a flatbuffer whose tag is at +4, most of them one zstd frame
    each. → ([(path, rel, (PDAT, start, end)), …], the PDAT paths)"""
    ds = []
    for p, r in files:
        with open(p, 'rb') as f: h = f.read(4)
        if h == PDAT: ds.append((p, r, os.path.getsize(p)))
    step = max(sum(n for *_, n in ds) // parts, 1 << 24)
    return [(p, r, (PDAT, a, min(a + step, n))) for p, r, n in ds for a in range(0, n, step)], {p for p, _, _ in ds}

def pdat_shaders(path, rel, start, end, out):
    """A byte range of a PDAT archive (pdat_jobs). The catalog that lists the records (assets.cat, a PARC file of ID hashes) is not read: a record is found by what it is. A PMAP record is one
    shader program: its control sections (NVN2, 0xe0 to 0x128 bytes, their own length at +0x30) lie 8-aligned in the flatbuffer, each directly followed by its code area (control +0x44 bytes), as
    vertex + pixel (19,143 records), vertex + pixel + geometry (85) or one compute shader (8,071). A record too small to shrink is stored as it is, so control sections are looked for outside the frames too (one, compute)"""
    zstd = zstd_mod()
    with open(path, 'rb') as f:
        f.seek(start); d = f.read(end - start + PDAT_SPAN)
    def program(x, at, label):
        for m in re.finditer(re.escape(PDAT_CTL), x):
            c = m.start()
            if c & 7 or c + NVN2_KEY_CTL > len(x): continue
            nctl, ncode = struct.unpack_from('<I', x, c + 0x30)[0], struct.unpack_from('<I', x, c + 0x44)[0]
            if nctl < NVN2_KEY_CTL or c + nctl + ncode > len(x): red(f'{label}: the control section at {c:#x} runs past its record')
            ctl, code = x[c:c + nctl], x[c + nctl:c + nctl + ncode]
            st = nvn2_stage(ctl, code)
            if st is None or (why := check(label, st, ctl, code)): red(f'{label}: the shader at {c:#x} is not one: {why if st else "no stage"}')
            out.append((f'{label}@{at:#x}#var0', st, ctl, code))
    frames = []   # the frames' extents here, so a control section inside a stored literal of one is not read as a stored record
    p = d.find(PDAT_ZSTD, 0, end - start)
    while p >= 0:
        try:
            z = zstd.ZstdDecompressor(); head = z.decompress(d[p:p + PDAT_HEAD], max_length=8)
        except zstd.ZstdError: head = b''   # the magic inside another frame's data
        if head[4:8] == PDAT_PMAP:
            z = zstd.ZstdDecompressor(); x = z.decompress(d[p:p + PDAT_SPAN])
            if not z.eof: red(f'/{rel}: the PMAP frame at {start + p:#x} is longer than {PDAT_SPAN:#x} bytes')
            frames.append((p, p + PDAT_SPAN - len(z.unused_data)))
            program(x, start + p, f'/{rel}#PMAP')
        p = d.find(PDAT_ZSTD, p + 4, end - start)
    for m in re.finditer(re.escape(PDAT_CTL), d[:end - start]):
        c = m.start()
        if not any(a <= c < b for a, b in frames):
            n = struct.unpack_from('<I', d, c + 0x30)[0] + struct.unpack_from('<I', d, c + 0x44)[0]
            program(d[c:c + n], start + c, f'/{rel}#PMAP')

ZIP = b'PK\x03\x04'
VZIP = b'VZIP'   # Star Fox's data.zip: a zip archive behind the engine's own 18 MB index (its "vfs.zip.c"), which zipfile reads through its central directory as any other
VIPER_GLSLC = b'\x91\x68\x86\x19'
VIPER_CHUNK = 0x10000

def viper_zip_member(z, info):
    """A member of Star Fox's data.zip (its engine's vfs.zip.c): the central directory calls it stored, but a member whose size on disk differs from its file size is a chain of 64 KB chunks,
    each a u32 length and an LZ4 block of that length, compressed against the previous chunk's output as its dictionary (a chunk whose length equals what is left is stored raw).
    The CRC the directory keeps is the decoded data's, so zipfile's own read stops on it; 114,154 members, 33 GB, all check"""
    import lz4.block
    z.fp.seek(info.header_offset); h = z.fp.read(30)
    if h[:4] != ZIP: red(f'{z.filename or "zip"}/{info.filename}: no local header at {info.header_offset:#x}')
    nlen, xlen = struct.unpack_from('<HH', h, 26)
    z.fp.seek(info.header_offset + 30 + nlen + xlen); d = z.fp.read(info.compress_size); u = info.file_size
    out, off = bytearray(), 0
    while off + 4 <= len(d) and len(out) < u:
        n = struct.unpack_from('<I', d, off)[0]; off += 4; want = min(VIPER_CHUNK, u - len(out))
        if not 0 < n <= len(d) - off: red(f'{info.filename}: LZ4 chunk of {n} bytes at {off - 4:#x} runs past the member ({len(d)} bytes)')
        if n == want: out += d[off:off + n]
        else:
            try: out += lz4.block.decompress(d[off:off + n], uncompressed_size=want, dict=bytes(out[-VIPER_CHUNK:])) if out else lz4.block.decompress(d[off:off + n], uncompressed_size=want)
            except lz4.block.LZ4BlockError as e: red(f'{info.filename}: LZ4 chunk at {off - 4:#x}: {e}')
        off += n
    if off != len(d) or len(out) != u: red(f'{info.filename}: the LZ4 chunks make {len(out)} of {u} bytes from {off} of {len(d)}')
    if zlib.crc32(out) & 0xFFFFFFFF != info.CRC: red(f'{info.filename}: CRC mismatch after the LZ4 chunks')
    return bytes(out)

def zip_member(z, name, viper=True):
    """A zip member's data: zipfile's, or viper_zip_member's for a member the directory calls stored at another size than its file size (Star Fox).
    viper False: the archive is a plain zip, whose stored members may carry alignment padding (Saber: SnowRunner); zipfile reads the original size and checks its CRC"""
    info = z.getinfo(name)
    if viper and info.compress_type == 0 and info.compress_size != info.file_size: return viper_zip_member(z, info)
    return z.read(name)

def viper_shader(d, label):
    """Star Fox's shader binaries (its engine's _vrender_shader_binary_t, one per data.zip member): the GLSLC output magic, u32 code length, u32 control length, u32 0, a 64-bit hash, then the
    code area and the NVN2 control section (version 0xc9), nothing else: 2,828 members, 1,480 vertex, 1,300 pixel, 48 compute. One stage each, paired at draw time (separable_pairs).
    → [(key, stage, control, code)], or None when d is not one (another file that starts with the magic is read as before)"""
    if len(d) < 0x18 + NVN2_KEY_CTL or d[:4] != VIPER_GLSLC: return None
    ncode, nctl = struct.unpack_from('<II', d, 4)
    if 0x18 + ncode + nctl != len(d) or not ncode or not nctl: return None
    code, ctl = d[0x18:0x18 + ncode], d[0x18 + ncode:]
    if not nvn2_ctl(ctl): return None
    st = nvn2_stage(ctl, code)
    if not st: red(f'{label}: a shader binary of no known stage (control +0x56 {ctl[0x56] if len(ctl) > 0x56 else None}, code {code[:4].hex()})')
    if why := check(label, st, ctl, code): red(f'{label} ({st}): {why}')
    return [(f'{label}#VIPER', st, ctl, code)]

def saber_sdc_blocks(d, label, combined):
    """Saber's Switch caches use either a dated, single-stream header or an index followed by consecutive zlib streams."""
    first, second, third = field(d, '<3I', 0, label)
    if combined:
        if first != 20230112 or second != len(d) - 12 or not 0 < third <= 1 << 30:
            red(f'{label}: invalid combined shader cache header')
        streams = [(12, second, third)]
    else:
        data = len(d) - third
        if not 16 <= data <= len(d) or not 0 < first <= (data - 16) // 8:
            red(f'{label}: invalid indexed shader cache header')
        streams, at, index_count, offset = [], 16, 0, data
        for i in range(first):
            size, entries = field(d, '<2I', at, label)
            at += 8
            if at + entries * 12 > data or not 0 < size <= len(d) - offset:
                red(f'{label}: invalid shader cache block {i}')
            # Equal hashes can carry different suffixes. Each index entry is
            # hash, decoded size, suffix length, then that many bytes.
            for _ in range(entries):
                at += 12 + field(d, '<I', at + 8, label)[0]
                if at > data: red(f'{label}: invalid shader cache block {i}')
            streams.append((offset, size, None))
            index_count += entries
            offset += size
        if at != data or index_count != second or offset != len(d):
            red(f'{label}: shader cache block sizes do not fill the file')
    for offset, size, expected in streams:
        where = f'{label} block at {offset:#x}'
        budget = expected if expected is not None else min(1 << 30, max(1 << 20, 256 * size))
        decoder = zlib.decompressobj()
        try:
            body = decoder.decompress(d[offset:offset + size], budget + 1)
        except zlib.error as e:
            red(f'{where}: invalid zlib stream ({e})')
        if not decoder.eof or decoder.unused_data or len(body) > budget or (expected is not None and len(body) != expected):
            red(f'{where}: zlib stream does not match its declared or bounded size')
        yield offset, body

def saber_sdc_kind(name):
    """Return 'combined' or 'indexed' for Saber's Switch / Switch 2 shader caches, or None."""
    base = name.replace('\\', '/').rsplit('/', 1)[-1].lower()
    if base in ('shadercachenx.sdc', 'shadercacheounce.sdc'):
        return 'combined'
    if base.startswith(('common_nx64_', 'nx64_', 'common_ounce64_', 'ounce64_')) and base.endswith('.sdc'):
        return 'indexed'
    return None

def saber_sdc_shaders(d, label, combined):
    """Byte-packed stages. Four u64s before the NVN/NVN2 control give control offset (0x20), control length, code length and code offset."""
    out = []
    for block, body in saber_sdc_blocks(d, label, combined):
        end = 0
        for magic in re.finditer(re.escape(CTL_MAGIC), body):
            c = magic.start()
            if c < end + 0x20 or field(body, '<Q', c - 0x20, label)[0] != 0x20: continue
            where = f'{label}#SDC@{block:#x}:{c - 0x20:#x}'
            nctl, ncode, pcode = field(body, '<3Q', c - 0x18, where)
            is_nvn2 = c + NVN2_KEY_CTL <= len(body) and nvn2_ctl(body[c:c + NVN2_KEY_CTL])
            min_ctl = NVN2_KEY_CTL if is_nvn2 else 0x754
            if nctl < min_ctl or pcode != 0x20 + nctl or not ncode:
                red(f'{where}: invalid shader record lengths')
            ctl = span(body, c, nctl, where)
            code = span(body, c + nctl, ncode, where)
            st = nvn2_stage(ctl, code) if is_nvn2 else glslc_stage(ctl, code)
            why = check(where, st, ctl, code) if st else 'unknown stage'
            if why: red(f'{where}: {why}')
            out.append((where, st, ctl, code))
            end = c + nctl + ncode
    if not out: red(f'{label}: no NVN shader records in the cache')
    return out

def zip_jobs(files, parts=64):
    """Every member of every zip archive in ranges of about equal length (Portal: the whole game in game.zip, 41,416 members, 4.6 GB inflated, Deflate or stored; its GLSLC outputs are the
    221 nxcontent/nvsb/*.nvsb files, but no name is relied on). → ([(path, rel, (ZIP, members)), …], the zip paths). An archive zipfile cannot read is scanned as one file, as before"""
    import zipfile
    zs, shown = [], time.monotonic()
    for i, (p, r) in enumerate(files):
        # the full scan gives every RomFS file (186,583 in Ocarina of Time): a 'progress' line at most twice a second, so the phone's card counts them instead of
        # standing still (the scan's own lines start again from 0 after it)
        if len(files) >= 1000 and time.monotonic() - shown >= 0.5: print(f'progress: {i}/{len(files)}', flush=True); shown = time.monotonic()
        with open(p, 'rb') as f: h = f.read(4)
        if h not in (ZIP, VZIP): continue   # VZIP: Star Fox's data.zip
        try:
            with open(p, 'rb') as source, zipfile.ZipFile(source) as z: zs.append((p, r, [(i.filename, i.file_size) for i in z.infolist() if not i.is_dir()]))
        except (zipfile.BadZipFile, OSError, ValueError) as e: print(f'[RED] /{r}: the zip cannot be read ({e}); scanned as one file', flush=True)
    taken = {p for p, _, _ in zs}
    # Saber's Switch / Switch 2 titles pack all shaders in .sdc caches inside .pak ZIPs while other
    # .pak ZIPs hold tens of gigabytes of textures (.pct) and geometry (.stg). When any ZIP holds a
    # Saber .sdc cache, all those ZIPs are taken and only their .sdc members are scanned.
    if any(saber_sdc_kind(nm) for _, _, es in zs for nm, _ in es):
        zs = [(p, r, [(nm, n) for nm, n in es if nm.lower().endswith('.sdc')]) for p, r, es in zs]
        zs = [(p, r, es) for p, r, es in zs if es]
    jobs, step = [], sum(n for _, _, es in zs for _, n in es) / parts
    for p, r, es in zs:
        cur, size = [], 0
        for nm, n in es:
            cur.append(nm); size += n
            if size >= step: jobs.append((p, r, (ZIP, tuple(cur)))); cur, size = [], 0
        if cur: jobs.append((p, r, (ZIP, tuple(cur))))
    return jobs, taken

def zip_shaders(path, rel, names, out):
    """A range of zip members (zip_jobs), each inflated and scanned like a loose file: scan_blob, then whole GLSLC outputs (Portal's .nvsb files: a 0x60-byte 'NVSB' header, then one
    GLSLC output of a vertex and a pixel shader)"""
    import zipfile
    with open(path, 'rb') as source, zipfile.ZipFile(source) as z:
        source.seek(0); viper = source.read(4) == VZIP
        for nm in names:
            d = zip_member(z, nm, viper); n = len(out)
            if (sdc := saber_sdc_kind(nm)) is not None:
                out.extend(saber_sdc_shaders(d, f'/{rel}/{nm}', combined=sdc == 'combined'))
                continue
            scan_blob(d, f'/{rel}/{nm}', out)
            if len(out) == n and d[:4] != b'MSHD' and b'\x91\x68\x86\x19' in d: out += glslc_shaders(d, f'/{rel}/{nm}', need=False)

def pgdat_members(d, label):
    """A PlatinumGames DAT archive: 'DAT\\0', u32 file count, then the offsets of five tables: file offsets (u32 each), extensions (4 bytes each), names (u32 name length, then one name of that
    length each), file lengths (u32 each), a name hash map. Members may be DAT archives again. → [(name, data)], or None when the tables do not fit the data (another game's file that only starts
    with the same four bytes is then scanned as before)"""
    n, ot, et, nt, st = struct.unpack_from('<5I', d, 4)
    if not n: return []
    if max(ot + 4 * n, st + 4 * n, nt + 4) > len(d): return None
    offs, sizes, w = struct.unpack_from(f'<{n}I', d, ot), struct.unpack_from(f'<{n}I', d, st), struct.unpack_from('<I', d, nt)[0]
    if nt + 4 + w * n > len(d) or any(o + s > len(d) for o, s in zip(offs, sizes)): return None
    names = [d[nt + 4 + w * i:nt + 4 + w * (i + 1)].split(b'\0')[0].decode(errors='replace') for i in range(n)]
    return [(nm, d[o:o + s]) for nm, o, s in zip(names, offs, sizes)]

def pg_shader(d, label):
    """A PlatinumGames shader object (Bayonetta 3: 8,024 in root_000.pkz's shader*.dat and autoshadereff.dat): 'VSO\\0' / 'PSO\\0' / 'CSO\\0' / 'HSO\\0' / 'DSO\\0' (the stage), 4 version bytes
    (bytes 6 and 7: the GPU code version, 1.9 to 1.16, which the engine checks against the driver's, main+0xd0da20), u32 control length, u32 control offset (0x18), u32 code length, u32 code offset; nothing else. One stage each: the engine binds its programs per stage,
    so they are paired as single-stage programs (separable_pairs)"""
    st = PG_STAGES[d[:4]]
    nctl, octl, ncode, ocode = struct.unpack_from('<4I', d, 8)
    if octl + nctl > len(d) or ocode + ncode > len(d): red(f'{label}: shader object sections out of bounds')
    ctl, code = d[octl:octl + nctl], d[ocode:ocode + ncode]
    why = check(label, st, ctl, code)
    if not why and st != 'cs' and sph_stage(code) != st: why = f'the SPH stage {sph_stage(code)} does not match the object\'s magic'
    if why: red(f'{label} ({st}): {why}')
    return [(f'{label}#PGSO', st, ctl, code)]

def pg_sized_shader(d, label):
    """PlatinumGames' binding-table form: u32 prefix length (including itself), bindings, u32 code length, code, u32 control length, control. NieR:Automata's 1,371 objects in five DATs
    all have a 0x88-byte prefix and 0x880 control bytes; keys match the objects passed to NVN at boot. Recognize the section boundaries and NVN magics, without relying on a title or filename."""
    if len(d) < 12: return []
    prefix = struct.unpack_from('<I', d)[0]
    if prefix < 4 or prefix & 3 or prefix + 8 > len(d): return []
    ncode = struct.unpack_from('<I', d, prefix)[0]
    codeoff, ctlsize = prefix + 4, prefix + 4 + ncode
    if ncode < 0x80 or ctlsize + 4 > len(d) or d[codeoff:codeoff + 4] not in (GFX_MAGIC, CS_MAGIC): return []
    nctl = struct.unpack_from('<I', d, ctlsize)[0]
    ctloff = ctlsize + 4
    if nctl < 0x760 or ctloff + nctl != len(d) or d[ctloff:ctloff + 4] != CTL_MAGIC: return []
    ctl, code = d[ctloff:], d[codeoff:ctlsize]
    st = 'cs' if code[:4] == CS_MAGIC else sph_stage(code)
    if st is None: red(f'{label}: binding-table shader has an unknown SPH stage')
    why = check(label, st, ctl, code)
    if why: red(f'{label} ({st}): {why}')
    return [(f'{label}#PGSO', st, ctl, code)]

MTARC, MTSPK = b'ARC\0', b'SPK\0'
def mtarc_members(d, label):
    """Capcom's MT Framework archive (The Great Ace Attorney Chronicles: 447 '.arc' files under nativeNXx64): 'ARC\\0', u16 version 7, u16 entry count, then one 0x90-byte entry per file
    {char path[128] ('\\\\'-separated, no extension), u32 type hash, u32 stored length, u32 length in the low 29 bits (flags above), u32 offset}; the data is a zlib stream, or stored when the
    stored length equals the length. → (path, data) of each entry"""
    import zlib
    ver, n = struct.unpack_from('<HH', d, 4)
    if ver != 7: red(f'{label}: ARC version {ver}: only version 7 is known')
    for i in range(n):
        o = 8 + 0x90 * i
        path = d[o:o + 0x80].split(b'\0')[0].decode('latin-1')
        csz, usz, off = struct.unpack_from('<3I', d, o + 0x84); usz &= 0x1fffffff
        data = d[off:off + csz] if csz == usz else zlib.decompress(d[off:off + csz])
        if len(data) != usz: red(f'{label}#{path}: {len(data):#x} bytes, the entry says {usz:#x}')
        yield path.replace('\\', '/'), data

def mtspk_shaders(d, label):
    """MT Framework's shader package ('SPK\\0'; The Great Ace Attorney Chronicles keeps its only one, sc\\NX_64\\root, in sa/NX_64/root.arc): after the package's tables every shader is a
    code area followed directly by its control section, back to back to the end of the file (230 vertex shaders, then 230 pixel shaders). Each control section names its code length (+0x704),
    so the code area is the bytes right before it, and every block must start where the previous one ended. The tables that say which vertex and pixel shaders the engine combines are not
    read, so the shaders are paired as single-stage programs (separable_pairs)"""
    out, end, c = [], None, d.find(CTL_MAGIC)
    while c >= 0:
        nctl, ncode = struct.unpack_from('<I', d, c + 0x20)[0], struct.unpack_from('<I', d, c + 0x704)[0]
        a = c - ncode
        if a < 0 or d[a:a + 4] != GFX_MAGIC or end is not None and a != end: red(f'{label} SPK control section @{c:#x}: its code area does not end right before it')
        ctl, code = d[c:c + nctl], d[a:c]
        st = sph_stage(code)
        why = check(label, st, ctl, code) if st else 'no stage in the SPH'
        if why: red(f'{label} SPK @{a:#x}: {why}')
        out.append((f'{label}#MTSPK@{a:#x}', st, ctl, code))
        end = c + nctl; c = d.find(CTL_MAGIC, end)
    if end != len(d): red(f'{label} SPK: the last shader ends at {end}, not at the end of the package ({len(d):#x})')
    return out

def mtarc_shaders(d, label, out):
    for path, m in mtarc_members(d, label):
        if m[:4] == MTSPK: out.extend(mtspk_shaders(m, f'{label}#{path}'))

SCNE, ZSTD_MAGIC = b'SCNE', bytes.fromhex('28b52ffd')
LZ4_FRAME_MAGIC = bytes.fromhex('04224d18')   # the frame of HAL's other .cmp container (the ubin/ map data)
def bea_members(d, label):
    """NintendoWare Bezel Engine archive ('.bea', magic 'SCNE', a NintendoWare binary file of version 0x10100; Big Brain Academy: Brain vs. Brain keeps nearly all of RomFS in 603 of them):
    +0x20 u64 entry count, +0x28 u64 offset of the entry pointer array (u64 each), each pointing at a 0x30-byte 'ASST' entry {+0x10 u16 kind, u16 alignment shift, u32 stored length,
    u32 length, +0x20 u64 data offset, +0x28 u64 name offset (u16 length + the path)}. Every entry of the game's 7,665 is one zstd frame (kind 2, and 258 for the one sound project),
    even the two whose stored length equals their length, so the frame magic decides.
    Bezel Engine 2.9 (version 0x60000; Super Mario Party Jamboree's 949 archives, 127,203 entries) keeps the entries themselves at +0x28, back to back, each 0x48 bytes (its size is the u32 at
    'ASST' +4): an 8-byte type tag ('_G3DSHA', '_TEXDATA', …) at +0x1c and a 16-byte hash come before the data and name offsets, which are the last two u64 of the entry in both forms.
    → (path, data) of each entry"""
    n, arr = struct.unpack_from('<QQ', d, 0x20)
    inline = d[arr:arr + 4] == b'ASST'
    zstd, o = None, arr
    for i in range(n):
        if not inline: o = struct.unpack_from('<Q', d, arr + 8 * i)[0]
        if d[o:o + 4] != b'ASST': red(f'{label}: entry {i} @{o:#x} is not an ASST entry')
        size = struct.unpack_from('<I', d, o + 4)[0] if inline else 0x30
        csz, usz = struct.unpack_from('<II', d, o + 0x14)
        off, nm = struct.unpack_from('<QQ', d, o + size - 0x10)
        if inline: o += size
        path = d[nm + 2:nm + 2 + struct.unpack_from('<H', d, nm)[0]].decode('utf-8', 'replace')
        data = d[off:off + csz]
        if data[:4] == ZSTD_MAGIC:
            zstd = zstd or zstd_mod(); data = zstd.decompress(data)
        if len(data) != usz: red(f'{label}/{path}: {len(data):#x} bytes, the entry says {usz:#x}')
        yield path, data

TFXO = b'.tfxo file\0'
def tfxo_shaders(d, label):
    """YEBIS (Silicon Studio's post-effect library: bloom, glare, depth of field, SSAO …) keeps its compiled effects in one '.tfxo file' (Pokémon Sword 1.3.2: a 39.5 MB zlib stream in main,
    3,155 shaders, see tfxo_streams): a text header (the file length, the shader count, 'hlsl', 'TexUtil_NVN_NX', the technique list 'tech_…,vs_…,ps_…'), then the shaders, each a control section
    (its own length at +0x20: 0x850 on SDK 7) directly followed by its code area (control +0x704 bytes). The effect sets each stage as a program of its own (separable_pairs)"""
    out = []
    for m in re.finditer(re.escape(CTL_MAGIC), d):
        a = m.start()
        if a + 0x24 > len(d): continue   # the magic too near the end to start a control section
        n = struct.unpack_from('<I', d, a + 0x20)[0]
        if not 0x760 <= n <= 0x880: continue
        ctl = span(d, a, n, f'{label}: the control section at {a:#x}'); ncode = struct.unpack_from('<I', ctl, 0x704)[0]; code = d[a + n:a + n + ncode]
        st = 'cs' if code[:4] == CS_MAGIC else sph_stage(code) if code[:4] == GFX_MAGIC else None
        if not st: red(f'{label}: the control section at {a:#x} is not followed by a code area')
        why = check(label, st, ctl, code)
        if why: red(f'{label}: shader at {a:#x}: {why}')
        out.append((f'{label}#TFXO@{a:#x}', st, ctl, code))
    return out

def tfxo_streams(d, label):
    """YEBIS effect files linked into a module as zlib streams (Pokémon Sword: one, at main+0x1c98ed9 in 1.3.2, read through the engine's own inflate): a stream is taken when its first bytes
    inflate to the '.tfxo file' header"""
    import zlib
    out = []
    for m in ZLIB_HEAD.finditer(d):
        try: head = zlib.decompressobj().decompress(d[m.start():m.start() + 4096], len(TFXO))   # a dynamic block's code tables come first
        except zlib.error: continue
        if head != TFXO: continue
        z = zlib.decompressobj(); x = z.decompress(d[m.start():])
        out += tfxo_shaders(x, f'{label}@{m.start():#x}')
    return out

RFRM, SNVN = b'RFRM', b'SNVN'
def rfrm_order(d, o):   # the byte order of the RFRM form or chunk at o, from its u64 length at +4: big-endian in Tropical Freeze (the Wii U engine), little-endian in Metroid Prime
    # Remastered; the reading that is a length is the small one (the other has the length's low bytes at the top)
    return '<' if struct.unpack_from('<Q', d, o + 4)[0] < struct.unpack_from('>Q', d, o + 4)[0] else '>'

def rfrm_chunk(d, o):   # a Retro Studios RFRM chunk at o: fourcc, u64 data length, u32 version, u32 version; its data follows at +0x18. → (fourcc, data start, data end, byte order)
    e = rfrm_order(d, o)
    return d[o:o + 4], o + 0x18, o + 0x18 + struct.unpack_from(e + 'Q', d, o + 4)[0], e

def snvn_records(d, a, b, label, e='>'):
    """The program records of an SNVN chunk's data d[a:b]: each a u32 code length, u32 control length, a byte (0), u32 stream length (in the chunk's byte order e), then a zlib stream that inflates to
    exactly the two lengths: every stage's code area back to back, then their control sections in the same order (0x840 bytes each on SDK 4, 0x880 on SDK 12; control +0x704 = its code length).
    The tables before the records differ between files (MaterialArchive.arc's SNVN has one of 1,374 (offset, length) pairs, a material's has none), so the records are found by their
    own lengths: a zlib header whose preceding 13 bytes give a stream that ends at exactly that length and inflates to exactly code + control bytes. → [(offset, [(ctl, code), …])]"""
    import zlib
    out, i = [], a + 12
    while (i := d.find(b'\x78', i + 1, b)) >= 0:
        ncode, nctl, _, nz = struct.unpack_from(e + 'IIBI', d, i - 13)
        if not (nctl and not nctl % 0x40 and nctl < 1 << 20 and ncode < 1 << 24 and 0 < nz <= b - i): continue
        z = zlib.decompressobj()
        try: y = z.decompress(d[i:i + nz])
        except zlib.error: continue
        if not z.eof or z.unused_data or len(y) != ncode + nctl: continue
        stages, k, c = [], 0, ncode
        while c < len(y):
            if y[c:c + 4] != CTL_MAGIC: red(f'{label} SNVN record @{i:#x}: no control section at {c:#x}')
            n, nk = struct.unpack_from('<I', y, c + 0x20)[0], struct.unpack_from('<I', y, c + 0x704)[0]
            if n < 0x708: red(f'{label} SNVN record @{i:#x}: the control section at {c:#x} says it is {n:#x} bytes')   # shorter than its own +0x704; 0 would never reach the next one
            x, xn = struct.unpack_from('<II', y, c + 0x7e8)   # data GLSLC put after the section, not in its own length: 4 vertex stages of Metroid Prime Remastered's
            if xn and x >= n: n = x + xn                       # MaterialArchive.arc have 16 12-byte entries at +0x880 (+0x7e8 0x880, +0x7ec 0xc0, +0x7f0 16)
            stages.append((y[c:c + n], y[k:k + nk])); k += nk; c += n
        if k != ncode: red(f'{label} SNVN record @{i:#x}: the code areas end at {k:#x}, the control sections start at {ncode:#x}')
        out.append((i, stages)); i += nz - 1
    return out

def snvn_shaders(d, label):
    """Retro Studios' engine (Donkey Kong Country: Tropical Freeze): NVN programs in SNVN chunks, beside the D3D bytecode (DXBC) of the same materials in an SDX chunk.
    MaterialArchive.arc is one RFRM 'MTRL' form holding both (3,468 stages in 1,374 programs); the .pak archives hold more in their MTRL resources (rfrm_shaders). Each record is one
    program, so its stages pair with each other (var_pairs)"""
    out, p = [], d.find(SNVN)
    while p >= 0:
        _, a, b, e = rfrm_chunk(d, p)
        recs = snvn_records(d, a, b, label, e)
        for i, stages in recs:
            for ctl, code in stages:
                st = glslc_stage(ctl, code)
                why = check(label, st, ctl, code) if st else 'no stage in the code area'
                if why: red(f'{label} SNVN record @{i:#x}: {why}')
                out.append((f'{label}#SNVN@{i:#x}#var', st, ctl, code))
        if not recs and GENERIC: out += generic_part(d[a:b], f'{label}#SNVN@{p:#x}')   # no zlib record: Metroid Prime 4: Beyond's are zstd frames (the generic finder on a provisional profile)
        p = d.find(SNVN, b)
    if GENERIC and d[:4] == RFRM:   # the form's other chunks of programs: Metroid Prime 4: Beyond's NVN2 chunk, its Switch 2 programs in the same zstd records
        o = 0x20
        while o + 0x18 <= len(d) and (c := rfrm_chunk(d, o))[2] <= len(d):
            if c[0] == b'NVN2': out += generic_part(d[c[1]:c[2]], f'{label}#NVN2@{o:#x}')
            o = c[2]
    return out

def retro_lzss8(s, n):
    """Retro's LZSS on 8-bit units (CLZSSDecompressor::DecompressBuffer8, Tropical Freeze main+0xb4714): a flag byte read from its high bit; a set bit is a back reference
    of two bytes (length = high nibble + 3, distance = the other 12 bits), a clear one a literal byte. → the first n bytes, or None when the stream runs out or points before its start"""
    out, i, flags, left = bytearray(), 0, 0, 0
    try:
        while len(out) < n:
            if not left: flags, i, left = s[i], i + 1, 8
            if flags & 0x80:
                ln, dist = (s[i] >> 4) + 3, (s[i] & 0xf) << 8 | s[i + 1]; i += 2
                if not 0 < dist <= len(out): return None
                for _ in range(ln): out.append(out[-dist])
            else:
                out.append(s[i]); i += 1
            flags, left = flags << 1 & 0xff, left - 1
    except IndexError: return None
    return bytes(out[:n])

def retro_main_forms(d, label):
    """RFRM forms compressed into main with CBufferedCompression: a type byte and three zero bytes, then the data. Tropical Freeze's startup material archive
    (NMaterialStartup::get_startup_archive_compressed_buffer, main+0x1510cf8, 5,870 bytes; ImportStartupArchive inflates it at boot) is type 1, LZSS on 8-bit units (retro_lzss8),
    an RFRM 'MTRL' form like MaterialArchive.arc: four programs, among them the CGraphicsUtilCache quads that draw the title logo. Its SNVN copies of shared code areas carry
    other control sections (+0x7d0 differs) than MaterialArchive.arc's, so they are keys of their own. Found by the stream's first literals 'RFRM'; the form's own length (+4) gives the size"""
    out = []
    for m in re.finditer(b'RFRM', d):
        p = m.start()
        if p < 5 or d[p - 5] != 1 or d[p - 4:p - 1] != b'\0\0\0': continue
        head = retro_lzss8(d[p - 1:], 0x20)
        if not head or head[:4] != RFRM or head[0x14:0x18] != b'MTRL': continue
        x = retro_lzss8(d[p - 1:], 0x20 + struct.unpack_from(rfrm_order(head, 0) + 'Q', head, 4)[0])
        if x: out += snvn_shaders(x, f'{label}@{p - 5:#x}')
    return out

def mtrl_form(r):
    """What snvn_shaders reads of a pack's MTRL resource r. A zlib stream after the 0x20-byte header: what it inflates to, as before (Metroid Prime Remastered's starts with
    its EXPT chunk; the SNVN chunk is found by a search). A zstd frame (Metroid Prime 4: Beyond): the MTRL form after its EXPT chunk, so that its NVN2 chunk is walked too;
    read as it was stored, the frame's literal bytes 'SNVN' were taken for a chunk. Anything else: r as it is"""
    body = r[0x20:]
    if body[:1] == b'\x78': return zlib.decompress(body)
    if body[:4] != ZSTD_MAGIC: return r
    body = zstd_mod().decompress(body)
    return body[rfrm_chunk(body, 0)[2]:] if body[:4] == b'EXPT' else body

def rfrm_shaders(d, label):
    """A Retro Studios RFRM file: a 'PACK' archive (the .pak files) or a single form (MaterialArchive.arc, an 'MTRL' form). A pack's 'ADIR' chunk lists its resources: u32 count, then
    the entries, in the chunk's byte order. Tropical Freeze's (big-endian, the chunk right in the pack) are 36 bytes {fourcc type, 16-byte GUID, u64 offset, u64 length}; Metroid Prime
    Remastered's (little-endian, the chunk in a 'TOCC' form, the pack's first) are 52 bytes {fourcc type, 16-byte GUID, u32 version, u32 version, u64 offset, u64 length, u64 stored length},
    the stored length shorter for a compressed resource (none of its 778 MTRL resources is). Metroid Prime 4: Beyond's (little-endian, in a 'TOCC' form too) are 60 bytes: the same 52 and
    then a u64 that is 0 in 4 of 5 entries and a small number (2, 4, 5, 8, 9, 367) in the rest, which this reader does not use; its compressed resources (stored length shorter) start with a type word
    (1 = LZSS8, as retro_lzss8; 12, 13 and 14 are other streams, not decoded). Only 'MTRL' resources hold shaders (795 in Tropical Freeze's packs): an RFRM form whose data
    after its 0x20-byte header is a zlib stream (a zstd frame in Metroid Prime 4: Beyond), holding an RFRM 'MTRL' form with an SNVN chunk (in Metroid Prime Remastered and
    Metroid Prime 4 after an 'EXPT' chunk): mtrl_form"""
    if d[0x14:0x18] != b'PACK': return snvn_shaders(d, label)
    out, a = [], d.find(b'ADIR', 0x20)
    if a < 0: red(f'{label}: RFRM PACK without an ADIR chunk')
    _, _, end, o = rfrm_chunk(d, a)
    n = struct.unpack_from(o + 'I', d, a + 0x18)[0]
    size = (end - a - 0x1c) // n if n else 36
    if size not in (36, 52, 60) or a + 0x1c + n * size != end: red(f'{label}: ADIR of {n} entries in {end - a - 0x1c:#x} bytes, none of 36, 52 or 60 bytes each')
    for i in range(n):
        e = a + 0x1c + size * i
        if d[e:e + 4] != b'MTRL': continue
        off, ln = struct.unpack_from(o + 'QQ', d, e + (28 if size > 36 else 20))
        stored = struct.unpack_from(o + 'Q', d, e + 44)[0] if size > 36 else ln
        if stored != ln: red(f'{label}: MTRL resource {d[e + 4:e + 20].hex()} is stored compressed ({stored:#x} of {ln:#x} bytes), which this reader does not decode')
        r = d[off:off + ln]
        if r[:4] != RFRM: red(f'{label}: MTRL resource {d[e + 4:e + 20].hex()} is not an RFRM form')
        out += snvn_shaders(mtrl_form(r), f'{label}/{d[e + 4:e + 20].hex()}')
    return out

GFPAK = b'GFLXPACK'

def gfpak_members(d, label):
    """Game Freak's GFPAK archive (Pokémon Sword: 7,699 '.gfpak' files under bin/archive, 7.9 GB): 'GFLXPACK', u32 version 0x1000, u32 0, u32 file count, u32 folder count,
    u64 offset of the file table, u64 offset of the file hashes (FNV-1a 64 of each path; no names are stored), u64 offset of the folder table pointers. The file table holds
    0x18 bytes per file {u16 level, u16 compression, u32 length, u32 stored length, u32 0, u64 data offset}: compression 0 stored, 1 zlib, 2 LZ4 (one block), 3 Oodle Kraken (pkNX).
    Every entry of Sword's is LZ4; Pokémon Legends: Arceus's are Oodle Kraken, decoded with the game's own decoder as Trinity's packs are (oodle; profile_guess.py build_sources
    has the NSP script set DM_OODLE_HOST for them). Inside: BNTX textures, BNSH shader archives (the models' and effects'), the models and animations. → (#index, data) of each entry"""
    if d[8:12] != b'\0\x10\0\0': red(f'{label}: GFPAK version {d[8:12].hex()}, not 0x1000')
    n, _, files = struct.unpack_from('<IIQ', d, 0x10)
    for i in range(n):
        ct, usz, csz, off = struct.unpack_from('<2xHII4xQ', d, files + 0x18 * i)
        raw = d[off:off + csz]
        if ct == 2:
            import lz4.block
            data = lz4.block.decompress(raw, uncompressed_size=usz)
        elif ct == 1: data = __import__('zlib').decompress(raw)
        elif ct == 0: data = raw
        elif ct == 3: data = oodle(raw, usz)
        else: red(f'{label}: entry {i} has compression {ct}, which this reader does not decode')
        if len(data) != usz: red(f'{label}#{i}: {len(data):#x} bytes, the entry says {usz:#x}')
        yield f'#{i}', data

NLG_DICT = bytes.fromhex('5824f3a9')
def nlg_dict(d, label):
    """Next Level Games' archive index (Luigi's Mansion 3: '<name>.dict' beside '<name>.data', every RomFS file but the Wwise banks): u32 magic 0xa9f32458, u8 4, u8 1, u8 compressed,
    u8 0, u32 the largest stored chunk, u8 chunk count, u8 record count, u8 name count, u8 0; then one 0x18-byte record per variant {u32 hash, u16 top-level entry count of its
    table, u16, u8 chunk of each of its 16 sections (0 = none)}, one 0x10-byte chunk per piece of data {u32 offset, u32 length, u32 stored length (one zlib stream), u16 alignment
    (log2 in the low 5 bits), u8 file, u8 GPU memory}, and the file names ('.data', '.debug', '.nxpc'). Record v's own entry table is chunk v: 12 bytes per entry {u32 kind (bit 31: a
    list of w1 entries from entry w2; bits 27..30 section; bits 22..26 log2 alignment), u32 length, u32 offset in the section}. The game reads the archive in main+0x1ba00 (Luigi's
    Mansion 3 1.4.0). → (compressed, records [(top, chunks)], chunks [(offset, length, stored, file)], file names)"""
    nchunk, nrec = (d[0xc], d[0xd]) if len(d) >= 0x10 else (0, 0)
    co = 0x10 + 0x18 * nrec
    # The layout above, checked before it is read: Mario Strikers: Battle League's (another revision, PR #282) stopped the split with an IndexError that named no file
    if len(d) < co + 0x10 * nchunk or nrec > nchunk or any(c >= nchunk for i in range(nrec) for c in d[0x18 + 0x18 * i:0x28 + 0x18 * i]):
        red(f'{label}: the index ({len(d):#x} bytes, header {d[4:0x10].hex(" ")}) is not in the layout of Luigi\'s Mansion 3\'s archives, the only one nlg_dict reads')
    comp, nname = d[6], d[0xe]
    recs = [(struct.unpack_from('<H', d, 0x14 + 0x18 * i)[0], list(d[0x18 + 0x18 * i:0x28 + 0x18 * i])) for i in range(nrec)]
    chunks = [struct.unpack_from('<3I2xB', d, co + 0x10 * i) for i in range(nchunk)]
    names = d[co + 0x10 * nchunk:].split(b'\0')[:nname]
    return comp, recs, chunks, [n.decode('latin-1') for n in names]

def nlg_walk(tab, start, count, out):
    """The plain entries of a variant's table in the game's order (lists inline, depth first; main+0x1cbd0)"""
    for i in range(start, start + count):
        w0, w1, w2 = struct.unpack_from('<3I', tab, 12 * i)
        if w0 >> 31: nlg_walk(tab, w2, w1, out)
        else: out.append(i)

def nlg_patch_section(tab, order, s, old, body, cut, end, size):
    """An update's section s, rebuilt as the game does after loading the old one (main+0x1c8d0 and main+0x1cbd0, Luigi's Mansion 3 1.4.0): the entries of section s in table order are packed
    from the start of the section at their alignment, each taking its data from the old section (offsets below its length) or from the update's body (the rest, counted from the old length),
    and the entry's offset becomes the new one. The game does it in place and keeps a copy of old[cut:end] for the data the packing overwrites before it is read; this does the same"""
    buf = bytearray(max(len(old), size)); buf[:len(old)] = old
    keep, cur = bytes(old[cut:end]) if end else b'', 0
    for i in order:
        w0, n, src = struct.unpack_from('<3I', tab, 12 * i)
        if (w0 >> 27) & 0xf != s: continue
        al = 1 << ((w0 >> 22) & 0x1f) if w0 & 0x7c00000 else 1
        cur = (cur + al - 1) & -al
        if src >= len(old): buf[cur:cur + n] = body[src - len(old):src - len(old) + n]
        elif end and cut <= src < end: buf[cur:cur + n] = keep[src - cut:src - cut + n]
        elif src != cur: buf[cur:cur + n] = bytes(buf[src:src + n])
        struct.pack_into('<I', tab, 12 * i + 8, cur); cur += n
    return bytes(buf[:size])

def nlg_shaders(path, label, out):
    """Shaders of a Next Level Games archive (nlg_dict). Luigi's Mansion 3 keeps all 5,149 of the base game (5,317 in update 1.4.0) in init: section 8 of each variant starts with the control
    sections back to back (0x850 bytes each), section 7 with their code areas in the same order (a compute code area without a header), and the engine makes one program per stage. An update
    ships '<name>.patch' beside the unchanged archive: u64 the variants it patches (bit = record), u32 offset, stored and inflated length of its body (one zlib stream: 16 u32 section
    offsets, 16 u16 alignments, then each section's new data), then per patched variant (in record order) 0xd0 bytes {u32 offset, stored length and entry count of its new table (one zlib
    stream), u16 top-level entry count, u16, u32 new length of each of 16 sections, 16 u32 end and 16 u32 start of the old data the packing overwrites before reading it} (main+0x1bb60).
    Every variant whose files are in RomFS is read (the 13 even records; the odd ones point into '.nxpc', which is not shipped), and the shaders found pair by order (checked one by one)"""
    import zlib
    d = open(path, 'rb').read(); stem = path[:-len('.dict')]
    comp, recs, chunks, names = nlg_dict(d, label)
    files = {i: open(stem + nm, 'rb').read() for i, nm in enumerate(names) if os.path.exists(stem + nm)}
    patch = open(stem + '.patch', 'rb').read() if os.path.exists(stem + '.patch') else None
    cache = {}
    def chunk(ci):
        if ci not in cache:
            off, n, stored, f = chunks[ci]
            raw = files[f][off:off + (stored if comp else n)]   # an archive stored as is keeps 0 there (Movies, flow)
            cache[ci] = zlib.decompressobj().decompress(raw) if comp else raw[:n]
            if len(cache[ci]) != n: red(f'{label}: chunk {ci} inflates to {len(cache[ci]):#x} bytes, the index says {n:#x}')
        return cache[ci]
    mask, body = 0, b''
    if patch:
        mask, (boff, bstored, bn) = struct.unpack_from('<Q', patch)[0], struct.unpack_from('<3I', patch, 8)
        body = zlib.decompress(patch[boff:boff + bstored])
        if len(body) != bn: red(f'{label}: the patch body inflates to {len(body):#x} bytes, its header says {bn:#x}')
        bsec = struct.unpack_from('<16I', body)
    for v, (top, secs) in enumerate(recs):
        if any(chunks[ci][3] not in files for ci in [v] + [c for c in secs if c]): continue   # a variant of a file the game does not ship
        if mask >> v & 1:
            r = struct.unpack_from('<4I48I', patch, 0x18 + 0xd0 * bin(mask & ((1 << v) - 1)).count('1'))
            tab = bytearray(zlib.decompress(patch[r[0]:r[0] + r[1]]))
            if len(tab) != 12 * r[2]: red(f'{label}: variant {v} patch table has {len(tab)} bytes for {r[2]} entries')
            order = []; nlg_walk(tab, 0, r[3] & 0xffff, order)
            sec = {}
            def section(s):
                if s not in sec:
                    old = chunk(secs[s]) if secs[s] else b''
                    sec[s] = nlg_patch_section(tab, order, s, old, body[bsec[s]:bsec[s + 1] if s < 15 else len(body)], r[36 + s], r[20 + s], r[4 + s])
                return sec[s]
            live = [s for s in range(16) if r[4 + s]]
        else:
            section = lambda s: chunk(secs[s]); live = [s for s in range(16) if secs[s]]
        for c in [s for s in live if section(s)[:4] == CTL_MAGIC]:
            ctls = section(c); n = struct.unpack_from('<I', ctls, 0x20)[0]
            for k in live:   # the section whose data pairs with every control section in turn: code areas back to back from its start
                if k == c: continue
                code, found, p, i = section(k), [], 0, 0
                while ctls[i * n:i * n + 4] == CTL_MAGIC:
                    ctl = ctls[i * n:(i + 1) * n]; ln = struct.unpack_from('<I', ctl, 0x704)[0]; cd = code[p:p + ln]
                    st = glslc_stage(ctl, cd)
                    if not st or check(label, st, ctl, cd): found = None; break
                    found.append((f'{label}#NLG{v}:{c}@{i * n:#x}', st, ctl, cd)); p += ln; i += 1
                if found: out.extend(found); break
            else: red(f'{label}: variant {v} section {c} holds control sections, but no section of the variant holds their code areas in order')

BHD5, DCX, BND3 = b'BHD5', b'DCX\0', b'BND3'
def bhd5_entries(path):
    """FromSoftware's dvdbnd archive (Dark Souls Remastered: dvdbnd0.bdt and dvdbnd1.bdt, 3.6 GB, starting 'BDF3'), indexed by the .bhd5 file beside it: 'BHD5', 0xff (little-endian), u32 1, u32 file size,
    u32 bucket count, u32 0, u64 bucket table offset; each 16-byte bucket {u32 count, u32, u64 offset} points at count 16-byte entries {u32 path hash, u32 size, u64 offset in the .bdt}.
    The index holds only path hashes, no names. → [(hash, offset, size)], or None when there is no index beside the file"""
    idx = path[:-4] + '.bhd5'
    if not path.endswith('.bdt') or not os.path.exists(idx): return None
    with open(idx, 'rb') as f: d = f.read()
    if d[:5] != BHD5 + b'\xff': red(f'{idx}: not a little-endian BHD5 index')
    nb, tab = struct.unpack_from('<I4xQ', d, 0x10)
    out = []
    for i in range(nb):
        n, _, at = struct.unpack_from('<IIQ', d, tab + 16 * i)
        out += [(h, off, size) for h, size, off in struct.iter_unpack('<IIQ', d[at:at + 16 * n])]
    return out

def bdt_jobs(files, parts=64):
    """The entries of every dvdbnd archive, in ranges of about equal stored size, one scan job each. → ([(path, rel, entries), …], the .bdt paths taken)"""
    jobs, taken = [], set()
    for p, r in files:
        ents = bhd5_entries(p)
        if ents is None: continue
        taken.add(p); ents.sort(key=lambda e: e[1]); step, cur, size = sum(e[2] for e in ents) / parts, [], 0
        for e in ents:
            cur.append(e); size += e[2]
            if size >= step: jobs.append((p, r, tuple(cur))); cur, size = [], 0
        if cur: jobs.append((p, r, tuple(cur)))
    return jobs, taken

_KRAK = []   # [the standalone decoder] once loaded, [None] when it is not there
def _krak_lib():
    if not _KRAK:
        import ctypes as c
        try:
            lib = c.CDLL(os.environ.get('DM_ER_DCX_LIB') or 'liber_dcx.so')
            lib.decode.argtypes = [c.c_char_p, c.c_size_t, c.c_void_p, c.c_size_t]; lib.decode.restype = c.c_bool
            _KRAK.append(lib)
        except OSError: _KRAK.append(None)
    return _KRAK[0]

class _KrakService:
    """The archive decoder service's interface (android_oodle.Decoder: request, gone, last_log) over liber_dcx.so, for an app whose _dm_pack has no start_oodle (oodle_ask).
    A stream it refuses is None, like a refusal of the service. close and the counters are what finish_decoder calls and prints: without them every split that had asked
    for a stream ended in an AttributeError (The Adventures of Elliot, Hogwarts Legacy)"""
    def __init__(self, lib):
        self.lib, self.gone, self.last_log = lib, False, None
        self.requests = self.input_bytes = self.output_bytes = 0
        self.request_seconds = 0.0
    @staticmethod
    def header(comp):
        """Whether comp starts with a block header the decoder takes (low nibble 0xC, bits 4 and 5 clear, then the codec). A blind scan asks for many rows of ordinary data:
        refused here, before an output buffer of their supposed size (up to 256 MiB) is made and cleared"""
        return len(comp) >= 2 and comp[0] & 0x3f == 0x0c and comp[1] & 0x7f in (5, 6, 10, 11, 12)
    def request(self, comp, n):
        import ctypes as c
        self.requests += 1; self.input_bytes += len(comp)
        if not self.header(comp): return None
        t = time.monotonic()
        out = c.create_string_buffer(n)
        data = out.raw if self.lib.decode(bytes(comp), len(comp), out, n) else None
        self.request_seconds += time.monotonic() - t
        if data is not None: self.output_bytes += n
        return data
    def close(self, interrupted=False): self.gone = True   # in this process: nothing to stop

def kraken_dcx(comp, n, label):
    """One Oodle Kraken stream of a DCX container. 350: Android's Prepare has no Oodle service in this app (_dm_pack has no start_oodle: ELDEN RING's split stopped at 72 %
    with 'cannot import name start_oodle'), so the standalone decoder liber_dcx.so (oozextract, MIT; from the Banana Native fork) decodes it, as there; without it the Oodle
    service (oodle, the Mac host on a desktop)"""
    if not _KRAK:
        import ctypes as c
        try:
            lib = c.CDLL(os.environ.get('DM_ER_DCX_LIB') or 'liber_dcx.so')
            lib.decode.argtypes = [c.c_char_p, c.c_size_t, c.c_void_p, c.c_size_t]; lib.decode.restype = c.c_bool
            _KRAK.append(lib)
        except OSError: _KRAK.append(None)
    lib = _KRAK[0]
    if lib is None: return oodle(comp, n)
    import ctypes as c
    out = c.create_string_buffer(n)
    if not lib.decode(comp, len(comp), out, n): red(f'{label}: the Kraken decoder refused the stream ({len(comp):#x} bytes for {n:#x})')
    return out.raw

def undcx(d, label):
    """FromSoftware's DCX container (big-endian): 'DCX\\0', +0x18 'DCS\\0' u32 length, u32 stored length, +0x24 'DCP\\0' + the method, +0x44 'DCA\\0' u32 8, then the stream. Dark Souls Remastered
    uses only DFLT (a zlib stream); ELDEN RING Tarnished Edition and The Duskbloods use KRAK (one Oodle Kraken stream) on their shader archives, decoded by the Oodle service the
    other Kraken games use (oodle: the game's own decoder, or the bundled one). 350, after the Banana Native fork's Elden Ring bring-up, which found 21,259 shaders where DFLT alone found 47"""
    import zlib
    if len(d) < 0x4c or d[0x44:0x48] != b'DCA\0': red(f'{label}: a DCX container without its DCA block at +0x44')
    n, csz = struct.unpack_from('>II', d, 0x1c)
    if not 0 < n <= 1024**3 or csz > len(d) - 0x4c: red(f'{label}: invalid DCX size')
    method = d[0x28:0x2c]
    if method == b'DFLT': out = zlib.decompressobj().decompress(d[0x4c:0x4c + csz], n + 1)
    elif method == b'KRAK': out = kraken_dcx(bytes(d[0x4c:0x4c + csz]), n, label)
    else: red(f'{label}: DCX method {method}: only DFLT and KRAK are known')
    if len(out) != n: red(f'{label}: DCX holds {len(out):#x} bytes, its header says {n:#x}')
    return out

BND4, CGSB = b'BND4', b'CGSB'
def bnd4_members(d, label):
    """FromSoftware's BND4 archive (The Duskbloods Network Test: every decoded .dcx archive, versions '10G29R1' and '07D7R6'): 'BND4', +0x09 u8 big-endian, +0x0a u8 1 = the format
    byte's bits are stored reversed, +0x0c u32 count, +0x10 u64 0x40, +0x18 8 bytes of version, +0x20 u64 entry length, +0x30 u8 UTF-16 names, +0x31 u8 format (read in the
    order +0x0a says: 0x02 IDs, 0x04 / 0x08 names, 0x10 64-bit offsets, 0x20 a second length), then at +0x40 the entries {u8 flags, 3 bytes 0, i32 -1, u64 length,
    [u64 second length], offset, [u32 ID], [u32 name offset]}. The game's formats are 0x2e and 0x2a (the second length, 32-bit offsets, IDs, names), every entry stored
    as it is (both lengths equal). Names are paths with '\\'. An archive of another shape is red (the file is then left out, scan_file). → (name, data) of each entry"""
    if len(d) < 0x40: red(f'{label}: a BND4 archive of {len(d)} bytes')
    n, = struct.unpack_from('<I', d, 0x0c); size, = struct.unpack_from('<Q', d, 0x20)
    wide, fmt = d[0x30], d[0x31]
    if d[0x0a]: fmt = int(f'{fmt:08b}'[::-1], 2)
    want = 0x10 + (8 if fmt & 0x20 else 0) + (8 if fmt & 0x10 else 4) + (4 if fmt & 0x02 else 0) + (4 if fmt & 0x0c else 0)
    if d[9] or size != want or 0x40 + n * size > len(d): red(f'{label}: BND4 format {fmt:#x} with {n} entries of {size:#x} bytes (big-endian {d[9]}): not a layout this tool reads')
    for i in range(n):
        p = 0x40 + i * size
        length, = struct.unpack_from('<Q', d, p + 8); p += 0x10
        if fmt & 0x20:
            if struct.unpack_from('<Q', d, p)[0] != length: red(f'{label}: BND4 entry {i} is compressed ({length:#x} of {struct.unpack_from("<Q", d, p)[0]:#x} bytes)')
            p += 8
        off, = struct.unpack_from('<Q' if fmt & 0x10 else '<I', d, p); p += 8 if fmt & 0x10 else 4
        if fmt & 0x02: p += 4
        name = str(i)
        if fmt & 0x0c:
            at, = struct.unpack_from('<I', d, p)
            if wide:
                end = at
                while end + 2 <= len(d) and d[end:end + 2] != b'\0\0': end += 2
                name = d[at:end].decode('utf-16-le', 'replace')
            else: name = d[at:d.index(b'\0', at)].decode('shift-jis', 'replace')
        if off + length > len(d): red(f'{label}: BND4 entry {i} ({name}) ends past the archive')
        yield name.replace('\\', '/'), d[off:off + length]

CGSB_STAGE = {0: 'vs', 1: 'hs', 2: 'ds', 3: 'gs', 4: 'ps', 5: 'cs', 6: 'ts', 7: 'ms'}   # CGSB +0x0a, as the entry names say ('.vpo', '.hpo', '.dpo', '.gpo', '.ppo', '.cpo', '.apo', '.mpo'); each is checked against the shader itself
def cgsb_shaders(d, label, strict=True):
    """FromSoftware's compiled shader for NVN2 (The Duskbloods Network Test: 2,641 entries of its eight .shaderbnd archives, and those of the 492 material bundles in
    shaderbdle.shaderbdlebnd): 'CGSB', u32 0x00112233, u16 1, u16 stage (CGSB_STAGE), u32 0, u64 0x18, then at +0x18 'NVN ', u32 1, u64 0 and three {u64 offset,
    u64 length} pairs: the code area (Ampere code after its 0x80-byte SPH, no code header), the NVN2 control section (version 0xc9; 0xe0 bytes) and the engine's own
    reflection data, which is not read. One stage each: the engine combines them per draw (separable_pairs). Not strict (cgsb_scan): [] for a container that fails a check.
    → [(key, stage, control, code)]"""
    fail = red if strict else (lambda _: [])
    if len(d) < 0x58 or d[0x18:0x1c] != b'NVN ': return fail(f'{label}: a CGSB shader without an NVN block at +0x18 ({d[0x18:0x1c]!r})')
    kcode, ncode, kctl, nctl = struct.unpack_from('<4Q', d, 0x28)
    if kcode + ncode > len(d) or kctl + nctl > len(d) or not ncode: return fail(f'{label}: CGSB code area {kcode:#x}+{ncode:#x} or control section {kctl:#x}+{nctl:#x} outside its {len(d):#x} bytes')
    code, ctl = d[kcode:kcode + ncode], d[kctl:kctl + nctl]
    if not nvn2_ctl(ctl): return fail(f'{label}: CGSB control section at {kctl:#x} is not an NVN2 one ({ctl[:8].hex()})')
    st = nvn2_stage(ctl, code)
    if not st or CGSB_STAGE.get(d[0x0a]) != st: return fail(f'{label}: CGSB stage {d[0x0a]} ({CGSB_STAGE.get(d[0x0a])}), its control section and SPH say {st}')
    if why := check(label, st, ctl, code): return fail(f'{label} ({st}): {why}')
    return [(f'{label}#CGSB', st, ctl, code)]

def cgsb_scan(d, label):
    """Embedded FromSoftware CGSB shaders in an executable (Elden Ring: Tarnished Edition). Bound each container by its code and control spans before copying it,
    and skip a candidate cgsb_shaders rejects (a CGSB-like header in other data), so that the shaders after it are still found."""
    out = []
    for m in re.finditer(b'CGSB\x33\x22\x11\x00', d):
        p = m.start()
        if p + 0x58 > len(d): continue
        if struct.unpack_from('<Q', d, p + 0x10)[0] != 0x18 or d[p + 0x18:p + 0x1c] != b'NVN ': continue
        kcode, ncode, kctl, nctl = struct.unpack_from('<4Q', d, p + 0x28)
        end = max(kcode + ncode, kctl + nctl)
        if kcode < 0x58 or kctl < 0x58 or not ncode or nctl < NVN2_KEY_CTL or end > len(d) - p: continue
        out.extend(cgsb_shaders(d[p:p + end], f'{label}#CGSB@{p:#x}', strict=False))
    return out

def bnd3_members(d, label):
    """FromSoftware's BND3 archive: 'BND3', 8 bytes of version, u8 format, u8 big-endian, u8 bit-big-endian, u8 0, i32 count, i32 header end, 8 bytes 0, then count 28-byte entries {u8 flags, 3 bytes 0,
    i32 length, u64 offset, i32 ID, u32 name offset, i32 unpacked length} (the formats Dark Souls Remastered uses, 0x5c and 0x7c: 64-bit offsets, IDs, names and the unpacked length). Names are
    Shift JIS paths ('N:\\FRPG\\Source\\Shader\\…') or base names. → (name, data) of each entry"""
    if d[12] not in (0x5c, 0x7c) or d[13]: red(f'{label}: BND3 format {d[12]:#x}, big-endian {d[13]}: only formats 0x5c and 0x7c, little-endian, are known')
    for i in range(struct.unpack_from('<i', d, 0x10)[0]):
        _, n, off, _, nm, usz = struct.unpack_from('<B3xiQiIi', d, 0x20 + 28 * i)
        if n != usz: red(f'{label}: BND3 entry {i} is compressed ({n:#x} of {usz:#x} bytes)')
        name = d[nm:d.index(b'\0', nm)].decode('shift-jis', 'replace').replace('\\', '/')
        yield name.split('/Source/', 1)[-1], d[off:off + n]

def bdt_shaders(path, rel, ents, out):
    """Dark Souls Remastered's shaders: GLSLC outputs, one per BND3 entry ('.vpo' vertex, '.fpo' pixel; 3,225 in six DCX-compressed BND3 archives in dvdbnd0.bdt, 3,088 of them the
    FLVER material shaders). The engine combines vertex and pixel shaders per draw, so they are paired as single-stage programs (separable_pairs)"""
    from romfs import mmap
    with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        for h, off, n in ents:
            label = f'/{rel}#{h:08x}'; d = m[off:off + n]
            if d[:4] == DCX: d = undcx(d, label)
            if d[:4] != BND3 or b'\x91\x68\x86\x19' not in d: continue   # the game's other BND3 archives use other formats (0x78) and hold no shaders
            for nm, b in bnd3_members(d, label):
                if b[:4] == b'\x91\x68\x86\x19': out.extend(glslc_shaders(b, f'{label}/{nm}'))

class LzxError(Exception): pass

# MonoGame's compressed XNB (Stardew Valley: 3,535 of its 3,549 .xnb files): ContentManager.cs knows
# ContentCompressedLzx = 0x80 and ContentCompressedLz4 = 0x40 (XNA's LZX flag was 0x40, MonoGame's own writer
# uses these). The LZX is as XMemCompress writes it: a CHMLib-style LZX decoder (jedwing/CHMLib src/lzx.c, from
# cabextract) with a 2^16 window, inside XNB block framing (MonoGame's LzxDecoderStream): each block is two
# bytes, 0xff then the u16be output and input sizes, or the u16be input size with an 0x8000 output. The LZ4 is
# one raw LZ4 block (its Lz4DecoderStream)
LZX_EXTRA = (0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14,
             15, 15, 16, 16, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17, 17)
LZX_BASE = (0, 1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072,
            4096, 6144, 8192, 12288, 16384, 24576, 32768, 49152, 65536, 98304, 131072, 196608, 262144, 393216,
            524288, 655360, 786432, 917504, 1048576, 1179648, 1310720, 1441792, 1572864, 1703936, 1835008, 1966080, 2097152)

def _lzx_table(nsyms, nbits, length):
    """make_decode_table: a huffman lookup table out of canonical code lengths (David Tritscher's, as in cabextract)"""
    table = [0] * ((1 << nbits) + nsyms * 2)
    pos, bit_num, table_mask = 0, 1, 1 << nbits
    bit_mask = table_mask >> 1
    next_symbol = bit_mask
    while bit_num <= nbits:
        for sym in range(nsyms):
            if length[sym] == bit_num:
                leaf = pos
                pos += bit_mask
                if pos > table_mask: raise LzxError('decode table overrun')
                for i in range(leaf, pos): table[i] = sym
        bit_mask >>= 1; bit_num += 1
    if pos != table_mask:
        for sym in range(pos, table_mask): table[sym] = 0
        pos <<= 16; table_mask <<= 16; bit_mask = 1 << 15
        while bit_num <= 16:
            for sym in range(nsyms):
                if length[sym] == bit_num:
                    leaf = pos >> 16
                    for fill in range(bit_num - nbits):
                        if table[leaf] == 0:
                            table[next_symbol << 1] = 0
                            table[(next_symbol << 1) + 1] = 0
                            table[leaf] = next_symbol; next_symbol += 1
                        leaf = table[leaf] << 1
                        if (pos >> (15 - fill)) & 1: leaf += 1
                    table[leaf] = sym
                    pos += bit_mask
                    if pos > table_mask: raise LzxError('decode table overflow')
            bit_mask >>= 1; bit_num += 1
    if pos != table_mask and any(length[:nsyms]): raise LzxError('a bad or incomplete huffman table')
    return table

class LzxState:
    """The decoder state, which lives for the whole XNB: the ring window, the LRU offsets and the block in progress"""
    def __init__(self, window_bits=16):
        self.window_size = 1 << window_bits
        self.window = bytearray(self.window_size)
        self.posn = 0
        self.R0 = self.R1 = self.R2 = 1
        self.main_elements = 256 + ((window_bits << 1) << 3)   # position slots: window<<1
        self.header_read = False
        self.block_type = 0
        self.block_remaining = 0
        self.intel_filesize = 0
        self.intel_curpos = 0
        self.intel_started = False
        self.frames_read = 0
        self.main_len = bytearray(256 + 50 * 8 + 64)   # + LZX_LENTABLE_SAFETY: deltas are applied to them across blocks
        self.length_len = bytearray(249 + 1 + 64)
        self.main_tbl = self.length_tbl = self.al_tbl = None   # an LZX block can span XNB frames, so the tables persist with the state
        self.al_len = None
        self.d = b''
        self.ip = 0
        self.bb = 0
        self.bl = 0

    def _ensure(self, n):
        while self.bl < n:
            self.bb = (self.bb << 16) | (self.d[self.ip] | (self.d[self.ip + 1] << 8) if self.ip + 1 < len(self.d) else 0)   # a 16-bit overread past the block end is allowed, as in the C code
            self.bl += 16; self.ip += 2

    def _remove(self, n): self.bl -= n; self.bb &= (1 << self.bl) - 1

    def _read(self, n):
        self._ensure(n)
        v = self.bb >> (self.bl - n)
        self._remove(n)
        return v

    def _huffsym(self, table, nbits, maxsyms, lens):
        self._ensure(16)
        i = table[self.bb >> (self.bl - nbits)]
        if i >= maxsyms:
            k = 0
            while True:
                if self.bl - nbits - 1 - k < 0: raise LzxError('a huffman code longer than the bitstream')
                i = (i << 1) | ((self.bb >> (self.bl - nbits - 1 - k)) & 1)
                k += 1
                i = table[i]
                if i < maxsyms: break
        self._remove(lens[i])
        return i

    def _read_lens(self, lens, first, last):
        pre_len = [self._read(4) for _ in range(20)]
        pre = _lzx_table(20, 6, pre_len)
        x = first
        while x < last:
            z = self._huffsym(pre, 6, 20, pre_len)
            if z == 17:
                y = self._read(4) + 4
                while y: lens[x] = 0; x += 1; y -= 1
            elif z == 18:
                y = self._read(5) + 20
                while y: lens[x] = 0; x += 1; y -= 1
            elif z == 19:
                y = self._read(1) + 4
                z = self._huffsym(pre, 6, 20, pre_len)
                z = lens[x] - z
                if z < 0: z += 17
                while y: lens[x] = z; x += 1; y -= 1
            else:
                z = lens[x] - z
                if z < 0: z += 17
                lens[x] = z; x += 1

    def decompress(self, src, outlen):
        self.d, self.ip, self.bb, self.bl = src, 0, 0, 0
        togo = outlen
        if not self.header_read:
            if self._read(1):
                self.intel_filesize = (self._read(16) << 16) | self._read(16)
            self.header_read = True
        while togo > 0:
            if self.block_remaining == 0:
                if self.block_type == 3:   # after an uncompressed block the bitstream returns to a byte boundary
                    if self.block_length & 1: self.ip += 1
                    self.bb = 0; self.bl = 0
                self.block_type = self._read(3)
                self.block_remaining = self.block_length = (self._read(16) << 8) | self._read(8)
                al_table = pre = None
                if self.block_type == 2:
                    self.al_len = [self._read(3) for _ in range(8)]
                    self.al_tbl = _lzx_table(8, 7, self.al_len)
                if self.block_type in (1, 2):
                    self._read_lens(self.main_len, 0, 256)   # the lengths are deltas against the previous block's, so they persist
                    self._read_lens(self.main_len, 256, self.main_elements)
                    self.main_tbl = _lzx_table(256 + 50 * 8, 12, self.main_len)
                    if self.main_len[0xE8]: self.intel_started = True
                    self._read_lens(self.length_len, 0, 249)
                    self.length_tbl = _lzx_table(249 + 1, 12, self.length_len)
                elif self.block_type == 3:
                    self.intel_started = True
                    self._ensure(16)
                    if self.bl > 16: self.ip -= 2   # align the bitstream, as the C code does (the bits stay in the buffer)
                    self.R0 = int.from_bytes(self.d[self.ip:self.ip + 4], 'little'); self.ip += 4
                    self.R1 = int.from_bytes(self.d[self.ip:self.ip + 4], 'little'); self.ip += 4
                    self.R2 = int.from_bytes(self.d[self.ip:self.ip + 4], 'little'); self.ip += 4
                else: raise LzxError(f'block type {self.block_type}')
            if self.ip > len(self.d) and (self.ip > len(self.d) + 2 or self.bl < 16): raise LzxError('the block ended early')
            this_run = min(self.block_remaining, togo)
            togo -= this_run
            self.block_remaining -= this_run
            self.posn &= self.window_size - 1
            if self.posn + this_run > self.window_size: raise LzxError('a run straddles the window')
            posn = self.posn
            if self.block_type == 3:
                if self.ip + this_run > len(self.d): raise LzxError('the uncompressed block runs past the block')
                self.window[posn:posn + this_run] = self.d[self.ip:self.ip + this_run]
                self.ip += this_run; posn += this_run
            else:
                main, length, al_table, al_len = self.main_tbl, self.length_tbl, self.al_tbl, self.al_len
                while this_run > 0:
                    main_element = self._huffsym(main, 12, 256 + 50 * 8, self.main_len)
                    if main_element < 256:
                        self.window[posn] = main_element; posn += 1; this_run -= 1
                        continue
                    main_element -= 256
                    match_length = main_element & 7
                    if match_length == 7:
                        match_length += self._huffsym(length, 12, 249 + 1, self.length_len)
                    match_length += 2
                    match_offset = main_element >> 3
                    if match_offset > 2:
                        if self.block_type == 2:
                            extra = LZX_EXTRA[match_offset]
                            match_offset = LZX_BASE[match_offset] - 2
                            if extra > 3:
                                extra -= 3
                                match_offset += (self._read(extra) << 3) + self._huffsym(al_table, 7, 8, al_len)
                            elif extra == 3:
                                match_offset += self._huffsym(al_table, 7, 8, al_len)
                            elif extra > 0:
                                match_offset += self._read(extra)
                            else:
                                match_offset = 1
                        else:
                            if match_offset != 3:
                                match_offset = LZX_BASE[match_offset] - 2 + self._read(LZX_EXTRA[match_offset])
                            else:
                                match_offset = 1
                        self.R2, self.R1, self.R0 = self.R1, self.R0, match_offset
                    elif match_offset == 0: match_offset = self.R0
                    elif match_offset == 1: match_offset = self.R1; self.R1, self.R0 = self.R0, match_offset
                    else: match_offset = self.R2; self.R2, self.R0 = self.R0, match_offset
                    posn += match_length
                    if posn > self.window_size: raise LzxError('a match overruns the window')
                    this_run -= match_length
                    src = posn - match_length - match_offset
                    if src < 0: src += self.window_size
                    if match_offset >= match_length and src + match_length <= self.window_size:
                        self.window[posn - match_length:posn] = self.window[src:src + match_length]
                    else:
                        w = self.window; dst = posn - match_length
                        for i in range(match_length): w[dst + i] = w[(src + i) % self.window_size]
            self.posn = posn
        start = self.posn - outlen if self.posn else self.window_size - outlen
        out = bytes(self.window[start:self.posn or self.window_size])
        self.frames_read += 1
        if self.frames_read <= 32768 and self.intel_filesize != 0:   # the Intel E8 transform
            if outlen <= 6 or not self.intel_started:
                self.intel_curpos += outlen
            else:
                data = bytearray(out)
                curpos, filesize, pos, end = self.intel_curpos, self.intel_filesize, 0, outlen - 10
                self.intel_curpos = curpos + outlen
                while pos < end:
                    b = data[pos]; pos += 1
                    if b != 0xE8: curpos += 1; continue
                    abs_off = int.from_bytes(data[pos:pos + 4], 'little', signed=True)
                    if -curpos <= abs_off < filesize:
                        rel_off = abs_off - curpos if abs_off >= 0 else abs_off + filesize
                        data[pos:pos + 4] = (rel_off & 0xFFFFFFFF).to_bytes(4, 'little')
                    pos += 4
                    curpos += 5
                out = bytes(data)
        return out

def xnb_decompress(d, first_block=False):
    """The decompressed content of a compressed XNB (flags 0x80 LZX, 0x40 LZ4; the u32 at 6 is the file size,
    the u32 at 10 the decompressed size). first_block stops after the first LZX block: the reader names sit
    at the start of the content, so an effect file is recognized there without decompressing the rest"""
    dec_size = struct.unpack_from('<I', d, 10)[0]
    body = d[14:struct.unpack_from('<I', d, 6)[0]]
    if d[5] & 0x80:
        st = LzxState(16)
        out = bytearray(); p = 0
        while len(out) < dec_size:
            hi = body[p]; p += 1
            if hi == 0xFF:
                dst_size = (body[p] << 8) | body[p + 1]; src_size = (body[p + 2] << 8) | body[p + 3]; p += 4
            else:
                dst_size = 0x8000
                src_size = (hi << 8) | body[p]; p += 1
            if src_size == 0 or dst_size == 0: break
            out += st.decompress(body[p:p + src_size], dst_size)
            p += src_size
            if first_block: break
        return bytes(out)
    if d[5] & 0x40:
        import lz4.block
        return lz4.block.decompress(body, uncompressed_size=dec_size)
    return d[14:]

class _Rd:   # a little-endian reader over bytes, with .NET's BinaryReader strings (7-bit encoded length + UTF-8)
    def __init__(s, d, p): s.d, s.p = d, p
    def u8(s): s.p += 1; return s.d[s.p - 1]
    def un(s, f): v = struct.unpack_from(f, s.d, s.p); s.p += struct.calcsize(f); return v[0] if len(v) == 1 else v
    def raw(s, n): s.p += n; return s.d[s.p - n:s.p]
    def str(s):
        n = sh = 0
        while True:
            b = s.u8(); n |= (b & 0x7f) << sh; sh += 7
            if b < 0x80: return s.raw(n)

MGFX = b'MGFX'
def mgfx_effect(d, p, label):
    """A MonoGame effect at d[p:] (Celeste: MonoGame for the Switch, its C# compiled to C++ by Sickhead's BRUTE; 13 in Content/Effects/*.xnb, whose XNB 'S' files are read by EffectReader,
    and SpriteBatch's in main): 'MGFX', u8 version 8, u8 profile, u32 effect key; the constant buffers {name, i16 size, u8 count, {u8 parameter, u16 offset} each}; the shaders {u8 vertex (1) or
    pixel (0), u32 length, the bytecode, u8 sampler count, {u8 type, u8 texture slot, u8 sampler slot, u8 has state (then 20 bytes of state), name, u8 parameter} each, u8 count + constant buffer
    indices, u8 count + attributes {name, u8 usage, u8 index, i16 location}}; the bytecode is u32 control length, the control section, u32 code length, the code area. Then the parameters and the
    techniques and passes, read to the end so that a misread shows: a pass names its vertex and pixel shader by index, 255 for none. → [(label, stage, ctl, code)], or None when the header is not
    version 8's or its first shader is not an NVN one (four bytes 'MGFX' anywhere in a main).
    Version 5 (Bastion: MonoGame 3.0's EffectReader, 24 XNB files in Content/Effects and 7 .dx11.mgfxo files in Resources) has no effect key and no constant buffer names, each shader's
    bytecode is a whole GLSLC output of one stage, and its shaders are written in MonoGame's DirectX layout: no sampler names and no attribute list"""
    v5 = d[p + 4:p + 5] == b'\x05'
    if d[p + 4:p + 5] != b'\x08' and not v5: return None
    r = _Rd(d, p + (6 if v5 else 10))
    try:
        for _ in range(r.u8()):
            if not v5: r.str()
            r.raw(2); r.raw(3 * r.u8())
        if d[r.p + 6:r.p + 10] != b'\x91\x68\x86\x19' if v5 else d[r.p + 10:r.p + 14] != CTL_MAGIC: return None   # shader count, then the first shader's stage, length (and control length)
    except IndexError: return None
    def no_annotations():
        if r.u8(): red(f'{label} MGFX @{p:#x}: annotations (MonoGame writes none)')
    out = []
    for i in range(r.u8()):
        vs, n = r.u8(), r.un('<I')
        if r.p + n > len(d):   # a shader whose length runs past the data: a stray 'MGFX' in other content, not an effect
            if label.endswith('.xnb'): red(f'{label} MGFX @{p:#x}: shader {i} claims {n:#x} bytes past the end of the file')
            return None
        bc = r.raw(n)
        if v5:
            g = glslc_shaders(bc, f'{label} MGFX @{p:#x} shader {i}', need=False)
            if vs > 1 or len(g) != 1 or bc[:4] != b'\x91\x68\x86\x19' or struct.unpack_from('<I', bc, 0x44)[0] != n: red(f'{label} MGFX @{p:#x} shader {i}: {n:#x} bytes, not one GLSLC output of one stage')
            (_, st, ctl, code), = g
        else:
            nctl = struct.unpack_from('<I', bc, 0)[0]; ncode = struct.unpack_from('<I', bc, 4 + nctl)[0] if 8 + nctl <= n else -1
            if vs > 1 or 8 + nctl + ncode != n: red(f'{label} MGFX @{p:#x} shader {i}: {n:#x} bytes, not a control section and a code area')
            ctl, code = bc[4:4 + nctl], bc[8 + nctl:]
            st = sph_stage(code) if code[:4] == GFX_MAGIC else None
        why = check(label, st, ctl, code) if st == ('ps', 'vs')[vs] else f'the SPH stage is {st}, the effect says {("pixel", "vertex")[vs]}'
        if why: red(f'{label} MGFX @{p:#x} shader {i}: {why}')
        out.append((f'{label}#MGFX@{p:#x}#{i}', st, ctl, code))
        for _ in range(r.u8()):
            r.raw(3)
            if r.u8(): red(f'{label} MGFX @{p:#x} shader {i}: a sampler state (none in the version 5 effects seen)') if v5 else r.raw(20)   # address u / v / w, border colour, filter, max anisotropy, max mip level, mip LOD bias
            if not v5: r.str()
            r.u8()
        r.raw(r.u8())
        if not v5:
            for _ in range(r.u8()): r.str(); r.raw(4)
    def params():   # {u8 class, u8 type, name, semantic, annotations, u8 rows, u8 columns, elements, struct members, the value when it has neither} each → how many
        n = r.u8()
        for _ in range(n):
            typ = r.raw(2)[1]; r.str(); r.str(); no_annotations()
            rows, cols = r.u8(), r.u8()
            if params() + params(): continue
            if typ in (1, 2, 3): r.raw(4 * rows * cols)   # bool, int32, single
            elif typ == 4: r.str()
        return n
    params()
    for _ in range(r.u8()):   # techniques
        r.str(); no_annotations()
        for _ in range(r.u8()):   # passes: name, annotations, vertex / pixel shader index, then the blend, depth-stencil and rasterizer states when present
            r.str(); no_annotations(); v, f = r.u8(), r.u8()
            if v != 255 and v >= len(out) or f != 255 and f >= len(out): red(f'{label} MGFX @{p:#x}: a pass names shader {v} / {f} of {len(out)}')
            for n in (18, 25, 12):
                if r.u8(): r.raw(n)
    # in Bastion's 24 XNB files the length in front of 'MGFX' (EffectReader reads that many bytes) runs to the file's end, about 0xff0 bytes past the effect, all zeros
    if r.p > len(d) or label.endswith('.xnb') and d[r.p:].strip(b'\0'): red(f'{label} MGFX @{p:#x}: the effect ends at {r.p:#x}, the file at {len(d):#x}')
    return out

def mgfx_shaders(d, label):
    out = []
    for m in re.finditer(MGFX, d): out += mgfx_effect(d, m.start(), label) or []
    if label.endswith('.xnb') and b'EffectReader' in d[:0x200] and not out: red(f'{label}: an XNB effect without an MGFX version 5 or 8 effect of NVN shaders')
    return out

def rel_targets(img):
    """A module image's relative relocations: {slot: target}, both module offsets. RELA's R_AARCH64_RELATIVE entries (type 0x403) carry the target as their addend; DT_RELR (SDK 20, tag 36,
    size tag 35) packs slots whose own 8 bytes are the target: an even entry is a slot (the next slot follows it), an odd one a bitmap of the 63 slots after the last (as loader.c relr_apply)"""
    m = struct.unpack_from('<I', img, 4)[0]; o = m + struct.unpack_from('<i', img, m + 4)[0]; t = {}
    while o + 16 <= len(img):
        tag, v = struct.unpack_from('<qQ', img, o); o += 16
        if tag == 0: break
        t.setdefault(tag, v)
    out = {}
    for i in range(0, t.get(8, 0) if 7 in t else 0, 24):
        off, info, add = struct.unpack_from('<QQq', img, t[7] + i)
        if info & 0xffffffff == 0x403: out[off] = add
    nxt = 0
    for i in range(0, t.get(35, 0) if 36 in t else 0, 8):
        e = struct.unpack_from('<Q', img, t[36] + i)[0]
        if not e & 1: out[e] = struct.unpack_from('<Q', img, e)[0]; nxt = e + 8; continue
        for b in range(63):
            if e >> (b + 1) & 1: s = nxt + 8 * b; out[s] = struct.unpack_from('<Q', img, s)[0]
        nxt += 8 * 63
    return out

def adrp_targets(d, lo, hi):
    """Addresses in [lo, hi) that the code builds with adrp + add on the same register (the add within the next 8 instructions) → the offsets of those adds, all module offsets. Every word of
    the image is tried (a data word that decodes so only adds a candidate)"""
    w, out = memoryview(d)[:len(d) & ~3].cast('I'), collections.defaultdict(list)
    for i, x in enumerate(w):
        if x & 0x9f000000 != 0x90000000: continue
        rd = x & 31; imm = (x >> 5 & 0x7ffff) << 2 | x >> 29 & 3   # 21 signed bits of pages (Python's integers do not sign-extend by shifting: a page before the adrp was never found)
        page = (i * 4 & ~0xfff) + ((imm - (1 << 21) if imm & 1 << 20 else imm) << 12)
        if not lo - 0x1000 <= page < hi: continue
        for j, y in enumerate(w[i + 1:i + 9]):
            if y & 0xffc00000 == 0x91000000 and y >> 5 & 31 == rd:
                t = page + (y >> 10 & 0xfff)
                if lo <= t < hi: out[t].append((i + 1 + j) * 4)
                break
    return out

SUMO_NX, NVNSH, SUMO_MUX = b'Ninty_NX' + bytes(8), b'NVNsh\0', b'MuxFDMR\x02'

def sumo_members(d, label):
    """Sumo's MuxFDMR v2: two buffer lengths at +24/+32, one or two zlib streams whose stored lengths start at +40."""
    if len(d) < 44: red(f'{label}: truncated MuxFDMR header')
    head, n = struct.unpack_from('<I', d, 8)[0], d[18]
    if d[17] != 2 or n not in (1, 2) or head != 44 + 4 * n or head > len(d): red(f'{label}: unsupported MuxFDMR layout')
    sizes = struct.unpack_from('<' + 'I' * n, d, 40)
    if head + sum(sizes) != len(d): red(f'{label}: MuxFDMR streams do not fit the file')
    import zlib
    for i, size in enumerate(sizes):
        expected = struct.unpack_from('<I', d, 24 + 8 * i)[0]
        z = zlib.decompressobj()
        raw = z.decompress(d[head:head + size], expected + 1)
        if not z.eof or z.unused_data or len(raw) != expected: red(f'{label}: MuxFDMR stream {i} length does not match its header')
        yield f'#MUX{i}', raw
        head += size

def sumo_program(d, base, size, co, ko, cn, kn, label, stage=None):
    if base < 0 or size < 0x34 or base + size > len(d) or cn < 0x760 or kn < 0x40 or min(co, ko) < 0x34 or max(co + cn, ko + kn) > size or not (co + cn <= ko or ko + kn <= co):
        red(f'{label}: shader ranges do not fit the container')
    ctl, code = d[base + co:base + co + cn], d[base + ko:base + ko + kn]
    st = glslc_stage(ctl, code)
    if not st or stage is not None and st != stage: red(f'{label}: invalid shader stage')
    why = check(label, st, ctl, code)
    if why: red(f'{label}: {why}')
    return label, st, ctl, code

def sumo_shaders(d, label):
    """Sumo's Ninty_NX descriptors use container-relative ranges and their own relative offset; NVNsh v1 stores one stage per record. As with Needle's, a magic whose container
    does not fit the data is a literal in executable code, not a container (the split reads main whole, where a stop would end it); a container that fits must be valid."""
    out = []
    for m in re.finditer(re.escape(SUMO_NX), d):
        r = m.start() - 0x30
        if r < 0: continue
        base = r - struct.unpack_from('<Q', d, r + 0x28)[0]
        if base < 0 or r < base + 0x38: continue
        size = struct.unpack_from('<Q', d, base + 8)[0]
        if r + 0x40 > base + size or base + size > len(d): continue
        if struct.unpack_from('<I', d, base + 4)[0] != 1: red(f'{label}: unsupported Ninty_NX container version')
        co, ko, cn, kn = struct.unpack_from('<QQII', d, r)
        out.append(sumo_program(d, base, size, co, ko, cn, kn, f'{label}#SUMO@{r:#x}'))
    for m in re.finditer(re.escape(NVNSH), d):
        h = m.start()
        if h + 0x34 > len(d) or not 0x34 <= struct.unpack_from('<I', d, h + 8)[0] <= len(d) - h: continue
        if struct.unpack_from('<H', d, h + 6)[0] != 1: red(f'{label}: unsupported NVNsh version')
        size, stage = struct.unpack_from('<I', d, h + 8)[0], struct.unpack_from('<I', d, h + 28)[0]
        if stage >= len(STAGES): red(f'{label}: invalid NVNsh stage {stage}')
        co, ko, kn, cn = struct.unpack_from('<4I', d, h + 32)
        out.append(sumo_program(d, h, size, co, ko, cn, kn, f'{label}#NVNSH@{h:#x}', STAGES[stage]))
    return out

def phyre_shaders(d, label):
    """Phyre's NVN code immediately precedes its control section, unaligned in RYHP effects; loose blobs also prefix their two lengths (FFX/X-2)."""
    out = []
    for m in re.finditer(re.escape(CTL_MAGIC), d):
        c = m.start()
        if c + 0x708 > len(d): continue
        cn = struct.unpack_from('<I', d, c + 0x20)[0]
        kn = struct.unpack_from('<I', d, c + 0x704)[0]
        k = c - kn
        if k < 0 or kn < 0x80 or cn < 0x760 or c + cn > len(d) or d[k:k + 4] != GFX_MAGIC: continue
        ctl, code = d[c:c + cn], d[k:c]
        st = sph_stage(code)
        if st and not check(label, st, ctl, code): out.append((f'{label}#PHYRE@{k:#x}', st, ctl, code))
    return out

def lz4_block(src, n):
    """One raw LZ4 block (the block format, no frame) that decodes to exactly n bytes → those bytes; None for anything else, so the format itself and not an exception tells it from
    another codec's bytes (vbf_read). Sequences of a token (literal count, match length - 4, each 15 and up continued in bytes until one is not 255), the literals, a 2-byte offset
    (1 to the bytes so far) and the match; the last sequence has literals only, a match starts at least 12 bytes before the end and leaves the last 5 bytes to literals, as the
    format's end rules say and lz4's decoder holds them. In a few lines, so it needs no lz4 package"""
    out, i, end = bytearray(), 0, len(src)
    while True:
        if i >= end: return None   # a block ends with a sequence of literals only
        token = src[i]; i += 1
        lit = token >> 4
        if lit == 15:
            while True:
                if i >= end: return None
                lit += src[i]; i += 1
                if src[i - 1] != 255: break
        if i + lit > end or len(out) + lit > n: return None
        out += src[i:i + lit]; i += lit
        if i == end: return bytes(out) if len(out) == n else None
        if len(out) > n - 12 or i + 2 > end: return None
        offset = src[i] | src[i + 1] << 8; i += 2
        if not 0 < offset <= len(out): return None
        size = token & 15
        if size == 15:
            while True:
                if i >= end: return None
                size += src[i]; i += 1
                if src[i - 1] != 255: break
        size += 4
        if len(out) + size > n - 5: return None
        start = len(out) - offset
        out += out[start:start + size] if offset >= size else (out[start:] * (size // offset + 1))[:size]   # an overlapping match repeats the last offset bytes

def vbf_read(f, entry):
    """A member of a Virtuos SRYK archive (an entry of vbf.entries): its 64 KB blocks, each stored as it is when its stored length is the block's length, else compressed. FINAL FANTASY X/X-2's
    compressed blocks are zlib streams, read exactly as vbf.read reads them (a stream that ends, nothing left unread, the block's length); FINAL FANTASY XII THE ZODIAC AGE's (FFXII_TZA.vbf,
    the same layout) are raw LZ4 blocks, on which vbf.read stopped with zlib's 'incorrect header check' and the archive's shaders were left out. A block zlib does not read whole is taken as
    LZ4 when it is one down to its last byte and exactly the block's length (lz4_block), and is invalid otherwise (ValueError). zlib is asked first, so every block vbf.read reads comes out
    as it did (FFX/X-2's tables stay as they are); only the blocks it refused are tried as LZ4"""
    name, size, offset, lengths = entry
    f.seek(offset); chunks = []
    for length in lengths:
        n = min(65536, size); length = length or 65536
        data = f.read(length)
        if len(data) != length: raise ValueError(f'{name}: truncated VBF block')
        if length != n:
            block = None
            try:
                dec = zlib.decompressobj(); block = dec.decompress(data, n + 1)
                if not dec.eof or dec.unconsumed_tail or len(block) != n: block = None
            except zlib.error: pass
            if block is None: block = lz4_block(data, n)
            if block is None: raise ValueError(f'{name}: invalid VBF compressed block (neither a zlib stream nor an LZ4 block of {n} bytes)')
            data = block
        if len(data) != n: raise ValueError(f'{name}: VBF block size mismatch')
        chunks.append(data); size -= n
    return b''.join(chunks)


def raw_shaders(d, label, known=()):
    """Control sections in main that are in no GLSLC output and no BNSH file: a shader compiled offline whose control section and code area the code hands to nvnShaderData itself (Advance Wars 1+2:
    Re-Boot Camp, Unity 2020.2 with Bink 2: the movie player's 32: 2 vertex, 22 pixel and 8 compute shaders; without them its movies drew white). Most are 0x20-byte records in data {code area
    pointer, control section pointer, u32 code length, u32 control length} (two tables, main+0x49eae50 and +0x49fb5c0), found as two relocated slots, the second pointing at the control section and
    the first at a code area of the length its control +0x704 gives. The rest the code uses by address (main+0x1546b4c, +0x1547efc): adrp + add to the control section and to a code area it copies
    from, which lies right after the control section's own length (control +0x20, at 16-byte alignment) or right before it. Only a code area the code builds the address of is taken: both neighbours
    can look right, so the one whose address the code builds nearest to the control section's (within 1 KB) is taken: main+0x4a2c670 is a compute shader whose code is the 0x100 bytes before it (adds 0x20 apart,
    main+0x1548014 / +0x1548034); after it lies another vertex shader's code area, whose first 0x100 bytes pass the header and length checks, and that area is the vertex shader main+0x4a2d290 takes from
    before itself (main+0x1548358 / +0x1548374, 0x324 bytes from the first). Compute code areas have no header (SDK 10), so the stage is glslc_stage's, and a headerless one is checked by its length only, never
    across a control section. known: the control sections the other readers took from this main (Celeste's MonoGame effect in main holds some outside any GLSLC output or BNSH file), left out.
    Of 25 mains on hand only that one has such control sections, so the tables of every other game stay as they were.
    Where neither a data record nor a built address names a code area at all (FINAL FANTASY XII THE ZODIAC AGE, 0100EB100AB42000: 7 control sections from main+0xfc4dec to +0xfd5e08, each
    with its code area right before it, 0x100 to 0x300 bytes, no relocation slot pointing at either and no adrp + add near them; the game asked the host for exactly those programs and drew
    black screens), the neighbour that passes the checks is taken (adjacent_code), and only when exactly one of the two does: two that both look right stay ambiguous and are left out with
    the [RED] line as before. That game's other offline programs sit at offsets that are not 4-byte aligned (main+0xfca50d and +0xfd1699, their code areas 0x200 and 0x100 bytes before
    them), which the scan of aligned control sections never looks at: such a match is taken by the same neighbour rule alone (no data record points at it and no code builds its address),
    never inside a program already taken, and left out in silence when no neighbour passes, a control magic at an odd offset being very often just bytes. On that main: 23 programs, 7 aligned
    and 16 unaligned, two of them the runtime's captured keys 6db47b250e545e02 and 3933ce26c4dbd8eb byte for byte. A control section the old rules paired keeps its pairing (the rule is
    asked only where they had no candidate), and the aligned [RED] lines stay as they were. NX?S containers (Media.Vision, nxsh_in) are read first by their headers and their spans skipped"""
    skip = []
    for m in re.finditer(b'\x91\x68\x86\x19', d):
        size, _, first, _ = glslc_layout(d, m.start())
        if (0 if first == 0xa8 else 0x760) < size <= len(d) - m.start(): skip.append((m.start(), m.start() + size))
    for m in re.finditer(b'BNSH\0\0\0\0', d): skip.append((m.start(), m.start() + struct.unpack_from('<I', d, m.start() + 0x1c)[0]))
    nx = nxsh_in(d, label, skip)   # Media.Vision's NX?S containers, read by their headers (Digimon Story Time Stranger: 202 in main); their spans join skip
    # 350: an aligned match needs its header's +0x704 word inside main too, as an unaligned one does: Elden Ring's main has a control magic 0x224 bytes before its end,
    # whose header read stopped the split (struct.error past the buffer)
    ctls = [c for m in re.finditer(re.escape(CTL_MAGIC), d) if not (c := m.start()) & 3 and c + 0x708 <= len(d) and not any(a <= c < b for a, b in skip) and d[c:c + struct.unpack_from('<I', d, c + 0x20)[0]] not in known]
    # control sections at offsets that are not 4-byte aligned, with the same skip ranges and known filter: taken only by adjacent_code below (the table lookup and the built-address
    # evidence stay with the aligned records)
    raws = [c for m in re.finditer(re.escape(CTL_MAGIC), d) if (c := m.start()) & 3 and c + 0x708 <= len(d) and not any(a <= c < b for a, b in skip) and d[c:c + struct.unpack_from('<I', d, c + 0x20)[0]] not in known]
    if not ctls and not raws: return nx
    rel, code_of, cset = rel_targets(d) if ctls else {}, {}, set(ctls)   # the relocations only for aligned control sections, as before: a main with unaligned matches alone is not parsed
    for s, c in rel.items():
        if c in cset and s - 8 in rel and c not in code_of and struct.unpack_from('<I', d, s + 8)[0] == struct.unpack_from('<I', d, c + 0x704)[0]: code_of[c] = rel[s - 8]
    built = adrp_targets(d, min(ctls) - 0x100000, max(ctls) + 0x100000) if any(c not in code_of for c in ctls) else {}
    out, taken = [], []   # taken: the control sections and code areas of the programs taken, so an unaligned match inside one is not taken a second time
    for c in ctls:
        nctl, n = struct.unpack_from('<I', d, c + 0x20)[0], struct.unpack_from('<I', d, c + 0x704)[0]
        ctl, why = d[c:c + nctl], 'no code area: no data record points at one, and the code builds the address of none right after or right before it'
        near = lambda k: min(abs(a - b) for a in built[k] for b in built[c])   # how close the code builds this code area's address to the control section's
        cand = [code_of[c]] if c in code_of else sorted((k for k in ((c + nctl + 15) & ~15, c - n) if k in built and c in built and near(k) < 0x400), key=near)
        for k in cand:
            code = d[k:k + n]; st = glslc_stage(ctl, code) if k >= 0 and CTL_MAGIC not in code else None
            if st and not check(label, st, ctl, code): out.append((f'{label}#RAW@{c:#x}', st, ctl, code)); taken += [(c, c + nctl), (k, k + n)]; why = None; break
        if not cand and (one := adjacent_code(d, label, c, ctl, nctl, n)):   # the code names no code area at all: the one neighbour that passes the checks, if only one does
            st, code, k = one; out.append((f'{label}#RAW@{c:#x}', st, ctl, code)); taken += [(c, c + nctl), (k, k + n)]; why = None
        if why: print(f'[RED] {label} control section @{c:#x}: {why}; left out', flush=True)
    for c in raws:
        nctl, n = struct.unpack_from('<I', d, c + 0x20)[0], struct.unpack_from('<I', d, c + 0x704)[0]
        if any(a <= c < b for a, b in taken) or not 0x760 <= nctl <= len(d) - c or not 0x80 <= n <= len(d) - c: continue   # inside a program already taken, or lengths no control section has
        ctl = d[c:c + nctl]
        if one := adjacent_code(d, label, c, ctl, nctl, n):
            st, code, k = one; out.append((f'{label}#RAW@{c:#x}', st, ctl, code)); taken += [(c, c + nctl), (k, k + n)]
    return nx + out

def adjacent_code(d, label, c, ctl, nctl, n):
    """The code area of the control section ctl at c in d by adjacency alone (raw_shaders, where no data record and no built address names one): of its two neighbours, the n bytes right after
    its own length nctl (at 16-byte alignment) and the n bytes right before it, the one that starts with a code area header and passes the stage and length checks, when exactly one does:
    (stage, code, its offset), else None. A headerless compute code area (SDK 10) is checked by its length only, which any n bytes pass, so with nothing else to tell the neighbours apart it
    is not taken this way; nor an NVN2 one (no code header: its length is at control +0x44, not +0x704)"""
    found = []
    for k in ((c + nctl + 15) & ~15, c - n):
        if k < 0 or k + n > len(d): continue
        code = d[k:k + n]
        if code[:4] not in (GFX_MAGIC, CS_MAGIC) or CTL_MAGIC in code: continue
        st = glslc_stage(ctl, code)
        if st and not check(label, st, ctl, code): found.append((st, code, k))
    return found[0] if len(found) == 1 else None

ONEPACK = b'ONEPACK\0'
def fb_field(d, t, i):
    """FlatBuffers: absolute offset of field i of the table at t, None when the field is absent"""
    vt = t - struct.unpack_from('<i', d, t)[0]
    if vt < 0: raise ValueError('vtable offset outside the table buffer')
    if 4 + 2 * i >= struct.unpack_from('<H', d, vt)[0]: return None
    off = struct.unpack_from('<H', d, vt + 4 + 2 * i)[0]
    return t + off if off else None

def fb_vec(d, t, i):
    """FlatBuffers: (start, count) of the vector in field i"""
    p = fb_field(d, t, i)
    if p is None: return 0, 0
    p += struct.unpack_from('<I', d, p)[0]
    return p + 4, struct.unpack_from('<I', d, p)[0]

def fb_refs(d, t, i):   # the tables / strings a vector of offsets points at
    st, n = fb_vec(d, t, i)
    return [st + 4 * k + struct.unpack_from('<I', d, st + 4 * k)[0] for k in range(n)]

def fb_root(d, at=0): return at + struct.unpack_from('<I', d, at)[0]

def trpfs_packs(p, r, jobs):
    """The packs whose tables name a file in the descriptor, as (offset, name, size). A pack that does not read (Pokémon Legends: Z-A's update copied with 72 MB
    of zeros over 106 French message packs) gets its own unreadable scan result in jobs, and the others are scanned"""
    from romfs import mmap
    with open(p[:-1] + 'd', 'rb') as f: fd = f.read()
    fr = fb_root(fd)
    hashes = struct.unpack_from(f'<{fb_vec(fd, fr, 0)[1]}Q', fd, fb_vec(fd, fr, 0)[0])
    names = [fd[s + 4:s + 4 + struct.unpack_from('<I', fd, s)[0]].decode() for s in fb_refs(fd, fr, 1)]
    pack_of = {h: struct.unpack_from('<Q', fd, fb_field(fd, t, 0))[0] if fb_field(fd, t, 0) is not None else 0 for h, t in zip(hashes, fb_refs(fd, fr, 2))}
    sizes = [struct.unpack_from('<Q', fd, fb_field(fd, t, 0) or len(fd))[0] for t in fb_refs(fd, fr, 3)]
    with open(p, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as d:
        index = struct.unpack_from('<Q', d, 8)[0]
        sr = fb_root(d, index); st, n = fb_vec(d, sr, 1)
        packs = []
        for off in sorted(struct.unpack_from(f'<{n}Q', d, st)):
            try:   # a pack is its offset and the descriptor's size, bounded by the file only, as before: the next pack's offset is no bound
                with memoryview(d)[off:] as pack:
                    pr = fb_root(pack); start, count = fb_vec(pack, pr, 0)
                    if not count or count * 8 > len(pack) - start: raise ValueError('missing file hashes')
                    i = pack_of.get(struct.unpack_from('<Q', pack, start)[0])
                    if i is None: raise ValueError('no file the descriptor lists')
                    size = sizes[i]
                    if size > len(pack) or start + count * 8 > size: raise ValueError('pack size or file hashes out of range')
                    packs.append((off, names[i], size))
            except (struct.error, IndexError, ValueError) as e:
                jobs.append((p, r, ('unreadable', unreadable_why(e, f'{r}: pack at {off:#x}'))))
    return packs

def trpfs_jobs(files, parts=64):
    """Game Freak's Trinity engine (Pokémon Legends: Z-A): almost everything is in arc/data.trpfs, packs of files, with arc/data.trpfd as their index, both FlatBuffers. The descriptor's root table:
    0 file hashes [u64], 1 pack names [string], 2 file infos [{0 pack index u64}] (in file hash order), 3 pack infos [{0 pack size u64, 1 file count u64}]. The file system: 'ONEPACK\\0', u64 offset of its
    root table {0 pack name hashes [u64], 1 pack offsets [u64]}, each pack a table of its own at its offset. A pack is named through its first file's hash (its own name hash is not a plain FNV-1a of the
    descriptor's name). → ([(path, rel, ((pack offset, pack name, size), …)), …] in about equal sizes, the paths taken)"""
    jobs, taken = [], set()
    for p, r in files:
        if not p.endswith('.trpfs') or not os.path.exists(p[:-1] + 'd'): continue
        with open(p, 'rb') as f:
            if f.read(8) != ONEPACK: continue
        try: packs = trpfs_packs(p, r, jobs)
        except (struct.error, IndexError, ValueError, OverflowError) as e:
            jobs.append((p, r, ('unreadable', unreadable_why(e, r))))
            packs = []
        cur, size, step = [], 0, sum(s for _, _, s in packs) / parts
        for off, name, s in sorted(packs):
            cur.append((off, name, s)); size += s
            if size >= step: jobs.append((p, r, tuple(cur))); cur, size = [], 0
        if cur: jobs.append((p, r, tuple(cur)))
        taken |= {p, p[:-1] + 'd'}
    return jobs, taken

FB_CAS = 'Frostbite cas'
def frostbite_jobs(files, parts=64):
    """Frostbite (EA SPORTS FC 27): its shaders are the CompiledBytecode resources of the bundles (frostbite.resources), stored in the cas files. → ([(cas path, rel, (FB_CAS, ((offset,
    stored size, size, name), …))), …] in about equal stored sizes, the paths taken: every .toc and .cas file, which hold nothing a loose scan reads (31.8 GB in FC 27)"""
    import frostbite
    roots = {p[:-len('Data/layout.toc')] for p, _ in files if p.endswith(os.sep + os.path.join('Data', 'layout.toc'))}
    jobs, taken = [], set()
    for root in sorted(roots):
        if not frostbite.is_frostbite(root): continue
        res = frostbite.resources(root, frostbite.COMPILED_BYTECODE)
        rel_of = {p: r for p, r in files if p.startswith(root)}
        taken |= {p for p in rel_of if p.endswith(('.toc', '.cas'))}
        by_cas = collections.defaultdict(list)
        for (cas, off, stored), (size, name) in res.items(): by_cas[cas].append((off, stored, size, name))
        step = sum(stored for (_, _, stored) in res) / parts
        for cas in sorted(by_cas):
            cur, size_ = [], 0
            for e in sorted(by_cas[cas]):
                cur.append(e); size_ += e[1]
                if size_ >= step: jobs.append((cas, rel_of[cas], (FB_CAS, tuple(cur)))); cur, size_ = [], 0
            if cur: jobs.append((cas, rel_of[cas], (FB_CAS, tuple(cur))))
    return jobs, taken

def frostbite_shaders(path, rel, ents, out):
    """A range of one cas file's CompiledBytecode resources (frostbite_jobs), each decoded with the game's Oodle and read as one shader (frostbite.nvn_shader). Labels: /<cas>#<resource name>"""
    import frostbite
    from romfs import mmap
    with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as d:
        for off, stored, size, name in ents:
            label = f'/{rel}#{name}'
            sh = frostbite.nvn_shader(frostbite.read(d, off, stored, size, oodle))
            if sh is None: print(f'[RED] {label}: a CompiledBytecode resource without a VNVN record; left out', flush=True); continue
            code, ctl = sh; st = glslc_stage(ctl, code)
            why = check(label, st, ctl, code) if st else 'no stage in the code area header'
            if why: print(f'[RED] {label}: {why}; left out', flush=True); continue
            out.append((label, st, ctl, code))

def smash_arc_jobs(files, parts=128):
    """Super Smash Bros. Ultimate's data.arc (17.6 GB, smash_arc.py): the game's current files, in ranges of about equal stored size. → ([(path, rel, entries), …], the paths taken)"""
    import smash_arc
    jobs, taken = [], set()
    for p, r in files:
        if not p.endswith('.arc'): continue   # only .arc files are opened (MT Framework's ARC archives share the extension, not the magic)
        with open(p, 'rb') as f:
            if f.read(8) != smash_arc.MAGIC: continue
        ents = smash_arc.files(p, regions=True); taken.add(p)   # every region's files: some effects exist only in other regions'
        cur, size, step = [], 0, sum(e[2] for e in ents) / parts
        for e in ents:
            cur.append(e); size += e[2]
            if size >= step: jobs.append((p, r, tuple(cur))); cur, size = [], 0
        if cur: jobs.append((p, r, tuple(cur)))
    return jobs, taken

def smash_arc_shaders(path, rel, ents, out):
    """Each file of a range scanned as a file of its own: GLSLC outputs in the SSBH shader databases ('HBSS' … 'RDHS', the .nushdb files: 41 in 13.0.5), BNSH in the effects ('EFFN') and the UI
    layout archives (SARC). Labels name the file by its format (an SSBH resource by its type, 'SHDR') and its path's hash40: /data.arc/SHDR#<hash40>"""
    from romfs import mmap
    import smash_arc
    with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as d:
        for e in ents:
            if not e[3]: continue
            b = smash_arc.read(d, e)
            kind = b[0x13:0x0f:-1] if b[:4] == b'HBSS' else b[:4]
            label = f'/{rel}/{kind.decode("latin1") if kind.isalnum() else "data"}#{e[0]:010x}'
            n = len(out); scan_blob(b, label, out)
            if len(out) == n and b'\x91\x68\x86\x19' in b: out.extend(glslc_shaders(b, label, need=False))

class DecoderServiceError(SystemExit):
    """The Android decoder could not start, answer a request or verify its final reply count."""


_OODLE = None
_OOZ = None   # native attempt for this serial split, including its resumed results
DECODER_RESTART_LIMIT = 3
_decoder_restarts = 0
_PROBE_DECODER = True

def possible_decoder(img):
    return (b'LZ5_decompress_safe\0' in img or b'OodleLZ_Decompress\0' in img or
            b'oodlelzcompressors.cpp' in img and b'asked to decode Legacy compressor' in img)

def oodle_ask(comp, n):
    """Send one stream to the game's Oodle or LZ5 decoder (hle_oodle.c). Return (bytes or None, host gone)."""
    global _OODLE
    if STOPPED: raise ValueError('the archive decoder belongs to the split\'s own interpreter')   # a worker interpreter leaves the file to it (serve)
    phone = sys.platform == 'android'
    if _OODLE is None:
        import tempfile
        err = tempfile.TemporaryFile(mode='a+b') if phone else tempfile.TemporaryFile()
        try:
            if phone:
                if rd := os.environ.get('DM_SPLIT_RESUME'):
                    os.makedirs(rd, exist_ok=True)
                    with open(os.path.join(rd, 'decoder.active'), 'wb') as f: os.fsync(f.fileno())
                if _OOZ: _OOZ.mark()
                from android_oodle import Decoder
                try: proc = Decoder(GAME, sys.argv[2], err, stage, _OOZ.library if _OOZ else '')
                except ImportError as e:
                    # This app's _dm_pack has no Oodle service (start_oodle): Hogwarts Legacy's Unreal shader archives stopped the split with 'cannot import name start_oodle',
                    # as ELDEN RING's DCX archives did. The standalone decoder liber_dcx.so (oozextract: Kraken, Mermaid, Selkie, Leviathan) decodes the streams instead
                    lib = _krak_lib()
                    if lib is None:
                        err.seek(0); detail = err.read().decode(errors='replace').strip()
                        raise DecoderServiceError(f'[RED] cannot start the archive decoder service: {e}' + (f'\n{detail}' if detail else '')) from e
                    proc = _KrakService(lib)
                except (OSError, ValueError, RuntimeError, KeyError) as e:
                    err.seek(0)
                    detail = err.read().decode(errors='replace').strip()
                    raise DecoderServiceError(f'[RED] cannot start the archive decoder service: {e}' + (f'\n{detail}' if detail else '')) from e
            else:
                host, mods = os.environ.get('DM_OODLE_HOST'), os.environ.get('DM_OODLE_MODULES')
                if not host or not mods: red("Oodle- or LZ5-compressed game files: set DM_OODLE_HOST (the Mac host, make -C dm/host GAME=<id> dmhost) and DM_OODLE_MODULES (the rewritten modules) to decode them with the game's own decoder")
                proc = subprocess.Popen([host, mods], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err, env=dict(os.environ, DM_OODLE_SERVE='1'))
        except BaseException:
            err.close()
            raise
        _OODLE = proc, err
    p, err = _OODLE
    if phone:
        if p.gone: return None, True
        try:
            data = p.request(comp, n)
            if data is None and _OOZ:
                raise DecoderServiceError(f'native archive decoder refused a {len(comp)} → {n} byte stream')
            return data, False
        except TimeoutError as e: raise DecoderServiceError(f'[RED] archive decoder service: {e}') from e
        except (OSError, EOFError, ValueError):
            p.gone = True
            return None, True
    try:
        p.stdin.write(struct.pack('<QQ', len(comp), n)); p.stdin.write(comp); p.stdin.flush()
        got = struct.unpack('<Q', p.stdout.read(8))[0]
        if got == n:
            data = p.stdout.read(n)
            if len(data) == n: return data, False
        elif got == 0: return None, False   # the decoder refused the stream and can serve another
    except (OSError, struct.error): pass
    return None, True

def oodle_said():   # what the host wrote so far
    assert _OODLE
    if sys.platform == 'android':
        # Binder passed a duplicate of this fd. Seeking would also move the host's stderr offset.
        proc, log = _OODLE
        if proc.gone and proc.last_log is not None: return proc.last_log
        fd = log.fileno()
        message = os.pread(fd, os.fstat(fd).st_size, 0).decode(errors='replace')
        if proc.gone: proc.last_log = message
        return message
    _OODLE[1].seek(0)
    return _OODLE[1].read().decode(errors='replace')

def oodle_red(comp, n, gone):
    output = oodle_said()
    if len(output) > 3000:
        cause = re.search(r'(?:game called nn::diag abort|\[dm\] (?:FATAL |CRASH sig=|fault:))[^\n]*', output)
        middle = cause[0][:512] + '\n...\n' if cause and cause.end() > 1500 and cause.start() < len(output) - 1500 else ''
        output = output[:1500] + '\n...\n' + middle + output[-1500:]
    if gone and sys.platform == 'android':
        raise DecoderServiceError(f"[RED] archive decoder service exited or sent an incomplete reply on a {len(comp)} → {n} byte stream\n{output}")
    red(f"the game's decoder in the host failed on a {len(comp)} → {n} byte stream; ---- host output ----\n" + output)

def oodle(comp, n):
    s, gone = oodle_ask(comp, n)
    if s is None: oodle_red(comp, n, gone)
    return s

def krak_refuses(head):
    """Whether the decoder in use is the standalone one and refuses a stream that starts with these bytes (_KrakService.request answers None): asked before the stream is copied"""
    return bool(_OODLE) and isinstance(_OODLE[0], _KrakService) and not _OODLE[0].gone and not _KrakService.header(head)

def oodle_supposed(comp, n):
    """A stream a blind scan only supposes (uepak.shader_map_entries): None when the decoder refuses it, or main has no decoder to refuse it (hle_oodle.c lzd_find: OCTOPATH TRAVELER's Unreal 4.18 links no
    Oodle, desktop probe). Prepare requires a live reply for a credible candidate; a service exit leaves its contents unknown"""
    s, gone = oodle_ask(comp, n)
    if gone and (sys.platform == 'android' or 'no streaming decoder to find' not in oodle_said()): oodle_red(comp, n, gone)
    return s

def trinity_shaders(path, rel, packs, out):
    """A range of Trinity packs (trpfs_jobs). Pack table: 0 file hashes [u64], 1 files [{1 compression i8 (3 = Oodle; stored otherwise), 2 level u8, 3 length u64, 4 data [u8]}]; each file is scanned like a loose one"""
    from romfs import mmap
    with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as d:
        first, lost = '', 0
        for off, name, size in packs:
            try:
                with memoryview(d)[off:off + size] as pack:
                    entries = trinity_entries(pack)
            except (struct.error, IndexError, ValueError) as e:
                why = unreadable_why(e, f'{rel}: pack at {off:#x}'); first = first or why; lost += 1
                print(f'[RED] {why} (its shaders are left out)', flush=True)
                continue
            for h, comp, n, st, sz in entries:
                label = f'/{rel}#{name}#{h:016x}'
                try:
                    data = d[off + st:off + st + sz]
                    if comp == 3: data = oodle(data, n)
                    elif sz != n: red(f'/{rel}#{name}: file {h:016x} has compression {comp} ({sz} → {n} bytes), which is not known')
                    scan_blob(data, label, out)
                except DecoderServiceError as e:
                    restart_decoder(e)
                    why = unreadable_why(e, label); first = first or why; lost += 1
                    print(f'[RED] {why} (its shaders are left out)', flush=True)
    return ('unreadable', first, lost) if lost else None

def trinity_entries(pack):
    """The file records of one pack, with offsets relative to its start."""
    pr = fb_root(pack); hs, count = fb_vec(pack, pr, 0)
    files = fb_refs(pack, pr, 1)
    if len(files) != count: raise ValueError('file hashes and records differ in count')
    entries = []
    for k, t in enumerate(files):
        c, ln = fb_field(pack, t, 1), fb_field(pack, t, 3)
        comp, n = (struct.unpack_from('<b', pack, c)[0] if c is not None else 0), (struct.unpack_from('<Q', pack, ln)[0] if ln is not None else 0)
        st, sz = fb_vec(pack, t, 4)
        if st + sz > len(pack): raise ValueError('file data outside the pack')
        entries.append((struct.unpack_from('<Q', pack, hs + 8 * k)[0], comp, n, st, sz))
    return entries

UE3_TAG = bytes.fromhex('c1832a9e')   # an Unreal package's tag; Unreal Engine 3 has a positive file version after it (u16, Batman: Arkham Knight 0x360), Unreal Engine 4 a negative legacy version (i32)
def ue3_package(head): return head[:4] == UE3_TAG and len(head) >= 6 and 0 < struct.unpack_from('<H', head, 4)[0] < 0x8000

def ue3_body(d, label):
    """An Unreal Engine 3 package with its compressed chunks decoded: the summary, then chunks, each {tag, u32 block size, u32 compressed and raw size of the chunk, then per block a u32
    compressed and raw size} and the blocks (Batman: Arkham Knight: blocks of 0x20000 bytes, Oodle Mermaid, 8C 0A; a block stored whole has its two sizes equal). Zlib blocks are inflated here,
    the others go to the game's own decoder (oodle). A package without chunks is returned as it is"""
    i = d.find(UE3_TAG, 4)
    if i < 0: return d
    out = [d[:i]]
    while i < len(d):
        if d[i:i + 4] != UE3_TAG or i + 16 > len(d): red(f'{label}: no compressed chunk at {i:#x} (the chunks do not run to the end of the package)')
        bs, cs, us = struct.unpack_from('<III', d, i + 4)
        if not bs: red(f'{label}: chunk at {i:#x} has block size 0')
        nb = (us + bs - 1) // bs; o = i + 16 + 8 * nb
        for k in range(nb):
            c, u = struct.unpack_from('<II', d, i + 16 + 8 * k)
            blk = span(d, o, c, f'{label} chunk at {i:#x} block {k}')
            out.append(blk if c == u else zlib.decompress(blk) if blk[:1] == b'\x78' else oodle(blk, u)); o += c
        i = o
    return b''.join(out)

def ue3_shaders(d, label):
    """Shader records of an Unreal Engine 3 game's shader caches (Batman: Arkham Knight: GlobalShaderCache-Switch.bin, 'BMSG', 1,847 shaders; CombinedShaderCache-Switch.xxx, a package holding
    22,874 once its chunks are decoded, ue3_body; none of 68 other packages sampled holds any): u32 record length, u32 code area length, u32 control length (0x880), on the global cache one more u32,
    then the code area, right followed by its control section. Found by the control section's magic, its code area length (+0x704) back to the code area's magic, and the two lengths in front.
    The engine combines vertex and pixel shaders per draw, so they are paired as single-stage programs (separable_pairs)"""
    out = []
    for m in re.finditer(re.escape(CTL_MAGIC), d):
        c = m.start()
        if c + 0x708 > len(d): continue
        n = struct.unpack_from('<I', d, c + 0x704)[0]; a = c - n
        if a < 12 or d[a:a + 4] not in (GFX_MAGIC, CS_MAGIC): continue
        nctl = next((lc for k in (4, 8) if a - k - 4 >= 0 for ln, lc in [struct.unpack_from('<II', d, a - k - 4)] if ln == n and 0x760 <= lc <= 0x1000), None)
        if nctl is None or c + nctl > len(d): continue
        ctl, code = d[c:c + nctl], d[a:c]
        st = 'cs' if code[:4] == CS_MAGIC else sph_stage(code)
        why = check(label, st, ctl, code) if st else 'no stage in the code area header'
        if why: red(f'{label}: shader record at {c:#x} ({st}): {why}')
        out.append((f'{label}#UE3@{c:x}', st, ctl, code))
    return out

UE_LEGACY, UE_IO = 'UE legacy pak', 'UE IoStore'
# Non-package sidecars in an inline Unreal pak. Their outer blocks can be encrypted and compressed.
UE_SIDECARS = ('.ini', '.uplugin', '.locmeta', '.locres', '.ufont', '.ttf', '.otf',
               '.awb', '.acb', '.bnk', '.wem', '.wav', '.ogg', '.usm', '.mp4', '.bk2')
def ue_member_kind(mounted):
    path = '/' + mounted.lower().strip('/')
    if path.endswith('.ushaderbytecode'): return 'shared'
    if path.endswith(UE_SIDECARS) or '/config/' in path and path.endswith('.json'): return 'sidecar'
    if posixpath.basename(path).startswith('globalshadercache-') and path.endswith('.bin'): return 'global'
    if path.endswith('.uexp'): return 'export'
    if path.endswith(('.uasset', '.umap')): return 'package'
    if '/shaders/' in path: return 'shader'
    return 'other'

UE_V6_ASSETS = frozenset('''
    .wem .bnk .ubulk .bk2 .png .ttf .otf .ufont .res .locres .locmeta .ini .txt
    .json .csv .xml .pem .dict .brk .icu .nrm .cfu .cnv .ace .tps .uplugin
    .uproject .upluginmanifest .dat
'''.split())

def ue_legacy_jobs(files, parts=64, mains=(), sizes=None, names=None):
    """Winning inline pak members and IoStore export bundles. A shared library in the same mount
    has its own reader. Opaque members also retain the ordinary scan at physical file offsets.
    A pak whose index is encrypted (Little Nightmares II: Helios-Switch.pak, version 8, every entry encrypted too) is opened with the AES key from mains, the ExeFS main of every version
    (uepak.Keys), and its jobs carry the key: (UE_LEGACY, names, key). An encrypted container (DRAGON BALL Sparking! ZERO: every pakchunk*-Switch.utoc, the index of the pak beside each
    encrypted too) is read with the key that opens that pak, else the first key found, and its jobs carry it: (UE_IO, chunks, key).
    → ([(pak path, rel, (UE_LEGACY, names[, key])) or (TOC path, rel, (UE_IO, chunk indices[, key])), …] in about equal raw sizes, the pak and container paths taken)"""
    key_of = uepak.Keys(mains)
    strict = sys.platform == 'android'
    def key(p):
        try: return key_of(p)
        except uepak.NotContainer: return None
        except (OSError, ValueError, struct.error) as e:
            if strict: raise ValueError(f'{p}: {e}') from e
            return None
    paks = [(p, r) for p, r in files if p.endswith('.pak')]
    view, keys, taken = {}, {}, set()
    for p, r in sorted(paks, key=lambda x: uepak.mount_order(x[1])):
        try:
            keys[p] = key_of(p)
            pk = uepak.Pak(p, keys[p])
            members, physical = {}, False
            folder = os.path.dirname(p)
            with pk.f:
                for name in pk.files:
                    mounted = pak_path(pk.mount, name)
                    if pk.version == 6 and posixpath.splitext(mounted)[1].lower() in UE_V6_ASSETS: continue
                    kind = ue_member_kind(mounted)
                    if kind in ('shared', 'other', 'shader'): physical = True
                    if kind in ('shared', 'sidecar'): continue
                    members[folder, mounted] = (p, r, name, pk.entry(name)['raw'])
            view.update(members)
            for name in pk.deleted:
                view.pop((folder, pak_path(pk.mount, name)), None)
            if not physical: taken.add(p)
        except uepak.NotContainer: continue
        except (OSError, ValueError) as e:
            if strict: raise ValueError(f'{p}: {e}') from e
            print(f'[RED] /{r}: the pak cannot be read ({e}); its shaders are left out', flush=True)
    if names:
        keep, found = {}, set()
        for slot, member in view.items():
            rel, label = member[1], pak_label(slot[1])
            if label in names.get(rel, ()):
                keep[slot] = member
                found.add((rel, label))
        missing = {(rel, label) for rel, labels in names.items() for label in labels} - found
        if missing:
            print(f'[RED] targeted UE pak: {len(missing):,} members from shader_map.tsv are missing; scanning all members', flush=True)
        else:
            print(f'targeted UE pak: scanning {len(keep):,} of {len(view):,} members from shader_map.tsv', flush=True)
            view = keep
    chunks = {}
    for p, r in sorted(((p, r) for p, r in files if p.endswith('.utoc')), key=lambda x: uepak.mount_order(x[0])):
        try: t = uepak.Toc(p)
        except (OSError, ValueError, struct.error) as e:
            if isinstance(e, uepak.NotContainer): continue
            if strict: raise ValueError(f'{p}: {e}') from e
            print(f'[RED] /{r}: the container cannot be read ({e}); its shaders are left out', flush=True); continue
        bundles = t.export_bundles()
        if not bundles: continue
        if t.encrypted:
            beside = p[:-len('.utoc')] + '.pak'
            beside_key = key(beside) if os.path.exists(beside) else None
            if strict:
                candidates = key_of.by_guid.get(t.guid, set())
                keys[p] = beside_key if beside_key in candidates else None
                if not keys[p] and len(candidates) == 1: keys[p] = next(iter(candidates))
            else: keys[p] = beside_key or next(iter(key_of.found), None)
            if not keys[p]:
                reason = f'/{r}: the container is encrypted and no key of the game opens the pak beside it'
                if strict: raise ValueError(reason)
                print(f'[RED] {reason}; its shaders are left out', flush=True)
                continue
        taken.add(p)
        if len(bundles) + len(t.of_type(uepak.IO_SHADER_LIBRARY)) + len(t.of_type(uepak.IO_SHADER_CODE)) == len(t.ids):
            taken.update(t.ucas_paths())
        chunks.update({(os.path.dirname(p), t.ids[i]): (p, r, i, t.ranges[i][1]) for i in bundles})
    jobs = []
    def add_jobs(tag, entries):
        for (p, r), members in entries.items():
            names = tuple(name for name, _ in members)
            job = (p, r, (tag, names, keys[p]) if keys.get(p) else (tag, names))
            jobs.append(job)
            if sizes is not None: sizes[id(job)] = sum(raw for _, raw in members)
    for tag, items in ((UE_LEGACY, view.values()), (UE_IO, chunks.values())):
        cur, size, step = collections.defaultdict(list), 0, sum(v[3] for v in items) / parts
        for p, r, name, raw in sorted(items, key=lambda x: (x[1], x[2])):
            cur[(p, r)].append((name, raw)); size += raw
            if size >= step:
                add_jobs(tag, cur); cur, size = collections.defaultdict(list), 0
        add_jobs(tag, cur)
    return jobs, taken

_PAKS = {}
_archive_progress = None

def close_paks():
    for item in _PAKS.values():
        if isinstance(item, uepak.Pak): item.f.close()
        else:
            for f in item[0].files.values(): f.close()
    _PAKS.clear()

def ue_packages(items, out, shown=8, *, oodle_inline=False):
    """Cooked packages [(label, read() → (package offset, payload) pairs, kind)] of one job, each scanned on its own: one that does not read costs that package, not the rest of its job (a job is about 1/64 of a pak's bytes, up to
    thousands of files), and only the first few of a job get a line.
    → extra for scan_file's result: ('unreadable', the first reason, how many), or None"""
    first, lost = '', 0
    for label, read, kind in items:
        try:
            for offset, data in read(): ue_inline_shaders(data, label, out, kind, offset, oodle_inline=oodle_inline)
        except (Exception, SystemExit) as e:   # red() is a SystemExit
            if isinstance(e, DecoderServiceError): restart_decoder(e)
            why = unreadable_why(e, label); first = first or why; lost += 1
            if lost <= shown: print(f'[RED] {why} (its shaders are left out)', flush=True)
    return ('unreadable', first, lost) if lost else None

def pak_path(mount, name):
    """A pak file's path under its mount point ('../../../' + 'Game/Content/…'), with '/' on every system: these paths are the map's source column and part of its
    order, and os.path.normpath gives '\\\\' on Windows, where the split then made another shader_map.tsv than the profile's (as posix_rel for RomFS paths)"""
    return posixpath.normpath(mount + name)

def pak_label(mounted):
    return re.sub(r"^(\.\./)+", "", mounted)

def ue_legacy_shaders(path, rel, names, out, key=None):
    """Files of an Unreal pak with inline shaders (ue_legacy_jobs), each decoded block by block (Zlib and LZ4 in uepak.py; others with the game's own decoder, DRAGON QUEST XI S: LZ5) and scanned
    for the shader records the engine keeps inline; key: the AES key of a pak whose index and entries are encrypted (ue_legacy_jobs) → ue_packages's extra"""
    pk = _PAKS.get(path)
    if pk is None:
        pk = _PAKS[path] = uepak.Pak(path, key)
        # Name order determines which source a repeated key keeps. A large zstd
        # NUP extent replays its prefix on each seek back. Use the reader's
        # temporary random-access file only if payloads are out of order.
        # Workers must not each expand the same file. Only the serial scanner owns the entire archive.
        pk.stage_on_rewind = LARGE_LOCK is None and isinstance(pk.f.raw, nup._Zstd) and pk.f.raw.stream is not None
    label = lambda name: pak_label(pak_path(pk.mount, name))
    progress = _archive_progress.advance if _archive_progress else None
    return ue_packages(((f'/{rel}#{label(name)}', lambda name=name: [(0, pk.read(name, decode=oodle, progress=progress))], ue_member_kind(pak_path(pk.mount, name)))
                        for name in names), out, oodle_inline=pk.version == 6)

def ue_io_shaders(path, rel, chunks, out, key=None):
    """Export bundles of an IoStore container (ue_legacy_jobs), decoded with the game's own decoder as far as its blocks need it, and scanned as a pak's cooked packages are; labelled by the package's
    path where the container has a directory index, so that shader_groups and the shader map read as for a pak; key: an encrypted container's AES key (ue_legacy_jobs) → ue_packages's extra"""
    t, names = _PAKS.get(path) or _PAKS.setdefault(path, (lambda k: (k, k.names()))(uepak.Toc(path, key)))
    def exports(i):
        if _archive_progress is None:
            yield from uepak.inline_exports(t, i, oodle)
            return
        covered = 0
        def report(end):
            nonlocal covered
            if end > covered:
                _archive_progress.advance(end - covered)
                covered = end
        yield from uepak.inline_exports(t, i, oodle, progress=report)
        report(t.ranges[i][1])   # skipped exports were inspected through their metadata
    read = exports if sys.platform == 'android' else (lambda i: [(0, t.read(i, oodle))])
    return ue_packages(((f'/{rel}#{names.get(i) or t.ids[i].hex()}', lambda i=i: read(i), 'export')
                        for i in chunks), out)

ZLIB_HEAD = re.compile(b'\x78[\x01\x5e\x9c\xda]')
UE_RAY = {6: 'ray generation', 7: 'ray miss', 8: 'ray hit group', 9: 'ray callable'}

def ue_ray_module(where, fr, ctl, code):
    # Only for length-checked sage_record data. UE5 EShaderFrequency and NVN2 control
    # +0x56 are independent. Require both before leaving out an unsupported ray module
    # (stage byte 8 in gfxshaderrt/*.bnsh). Its code need not start with a graphics SPH.
    stage = ctl[0x56] if len(ctl) > 0x56 else None
    if stage != 8: return False   # (frequencies 6 and 7 are also geometry and compute in one numbering, UE_NVN2_FREQ: ue_nvn2_freq checks the stage)
    if fr not in UE_RAY: red(f'{where}: NVN2 stage byte {stage} disagrees with frequency {fr}')
    if not code: red(f'{where}: empty NVN2 ray module')
    print(f'[RED] {where}: unsupported NVN2 {UE_RAY[fr]} shader (frequency {fr}, stage byte {stage}), left out', flush=True)
    return True

def ue_inline_shaders(d, label, out, kind='other', offset=0, *, oodle_inline=False):
    """Shaders kept inline in cooked Unreal packages (UE 4.18, DRAGON QUEST XI S: each material's shader map in its .uexp, 38 to 87 shaders in the ones looked at, and the engine's global shaders in
    Engine/GlobalShaderCache-GLSL_SWITCH.bin, 945): each shader's code is a byte array (i32 length, then the bytes) holding one zlib stream, which inflates to an LSLG record as in the shader code
    archives (uepak.lslg). Found by the zlib header and the length in front of it: a stream that inflates whole from exactly that many bytes and starts with LSLG (every such stream in the files
    looked at). A record stored without compression (LSLG right after its length) is taken too.
    Unreal Engine 4.27 (OCTOPATH TRAVELER II: no shader code archives, each material's shaders in its .uexp, the global ones in Engine/GlobalShaderCache-SF_GLSL_SWITCH.bin) keeps them as the
    entries of FShaderMapResourceCode: the code (i32 length, then an LZ4 block, the engine's shader compression since 4.26), the raw size (i32) and the frequency (u8). Found by the LZ4 block's
    first literals, which are the record's LSLG: the token (and its literal length bytes) right in front, the length before them, and a block that decodes to exactly the raw size after it.
    The engine combines vertex and pixel shaders per draw (separable_pairs)"""
    import zlib, lz4.block
    taken = {}
    def take(s, at):
        rec = uepak.lslg(s)
        if not rec: red(f'{label}: the shader record at {offset + at:#x} is not an LSLG record of the known layout')
        tag, ctl, code = rec; st = UE_TAG.get(tag)
        if not st: red(f'{label}: the shader record at {offset + at:#x} has stage tag {tag}')
        why = check(label, st, ctl, code)
        if why: red(f'{label}: shader at {offset + at:#x} ({st}): {why}')
        out.append((f'{label}#UE{offset + at:x}', st, ctl, code))
        taken[at] = len(s)
    for m in ZLIB_HEAD.finditer(d):
        i = m.start(); n = int.from_bytes(d[i - 4:i], 'little') if i >= 4 else 0
        if not 2 <= n <= len(d) - i: continue
        z = zlib.decompressobj()
        try: s = z.decompress(d[i:i + n])
        except zlib.error: continue
        if z.eof and not z.unused_data and s[:4] == b'LSLG': take(s, i)
    for m in re.finditer(b'LSLG', d):
        i = m.start(); n = int.from_bytes(d[i - 4:i], 'little') if i >= 4 else 0
        if 2 <= n <= len(d) - i and uepak.lslg(d[i:i + n]): take(d[i:i + n], i); continue
        for j in range(i - 1, max(i - 6, 4) - 1, -1):   # an LZ4 block whose first literals start here: token at j, then (literal length 15 and up) its length bytes
            t, ext = d[j] >> 4, d[j + 1:i]
            if (t < 15 and ext) or (t == 15 and not (ext and ext[-1] < 0xff and all(x == 0xff for x in ext[:-1]))): continue
            n = int.from_bytes(d[j - 4:j], 'little')
            if not 8 <= n <= len(d) - j - 5: continue
            raw = int.from_bytes(d[j + n:j + n + 4], 'little')
            if raw > uepak.LZ4_RATIO * n: continue
            try: s = lz4.block.decompress(d[j:j + n], uncompressed_size=raw)
            except Exception: continue
            if len(s) == raw and s[:4] == b'LSLG': take(s, j); break
    # The same tables of the shader map with the code in Oodle: Unreal Engine 5.4 for the Switch 2 (Yoshi and the Mysterious Book) with an NVN2 record that has no LSLG (uepak.sage_record), and
    # Unreal Engine 5.1 for the Switch (DRAGON BALL Sparking! ZERO: SP_GLSL_SWITCH, its global shader cache's 2,125 entries all LSLG records, taken as above).
    # Stored and locally compressed LSLG records were collected above. A table can
    # mix them with Oodle. Decode each Oodle row once, including the first.
    decoded = {}
    shader_file = kind in ('global', 'shader')
    unprobed = object()
    if sys.platform == 'android':
        decoder_available = _PROBE_DECODER
    else:
        decoder_available = _OODLE is not None or (os.environ.get('DM_OODLE_HOST') and os.environ.get('DM_OODLE_MODULES'))
    def record(row, *, probe=False):
        at, n, raw, _ = row
        if n == raw: return d[at:at + n]
        # Only the first bytes are copied until a check needs them all: a blind scan asks for millions of rows of ordinary data, each up to the rest of the
        # package (Stellar Blade: 1.9 TB copied in three hours for 27 of 37 GB, issue 13)
        code = d[at:at + min(n, 32)]
        oodle_header = bool(uepak.OODLE_BLOCK.match(code))
        required = not probe or (shader_file and oodle_header)
        # A 256 KiB Oodle fill block takes six bytes. Even the smaller 16 KiB
        # quanta need five bytes for a standalone compressed stream.
        if n < 5 or raw * 6 > n * 0x40000:
            if required: red(f'{label}: implausible shader size at {offset + at:#x} ({n} stored bytes, {raw} expected)')
            return None
        if not oodle_header:
            if ZLIB_HEAD.match(code):
                code = d[at:at + n]
                try:
                    data = uepak.zlib_block(code, raw)
                    if len(data) == raw: return data
                except zlib.error: pass
            if raw <= uepak.LZ4_RATIO * n and not uepak.lz4_refused(code):
                with memoryview(d) as whole, whole[at:at + n] as block: data = uepak.lz4_shader(block, raw, nvn2=True)
                if data is not None: return data
            if probe and not (declared and decoder_available): return unprobed
        elif probe and not declared and raw <= 0x40000 and n >= 5:
            # A single normal Kraken-family quantum consumes its three-byte size
            # header and exactly (size + 1) bytes. Trailing bytes disprove the
            # common export-metadata lookalike (8-byte offset, 8-byte size).
            size = int.from_bytes(code[2:5], 'big')
            if size < 0x3ffff and 6 + size != n: return unprobed
        # The smallest NVN2 record needs two lengths, a code area rounded to
        # 0x100 and control through +0x44. LSLG is larger. Never ask the
        # game's decoder to interpret such short metadata as a stream.
        # None still rejects this row if a sibling proves the table.
        if not oodle_header and raw < 8 + 0x100 + NVN2_KEY_CTL: return None
        if sys.platform == 'android' and not (decoder_available or (_OOZ is not None and oodle_header)):
            red(f'{label}: possible compressed shader table at {offset + at:#x}, no recognized streaming decoder in main')
        if krak_refuses(code): data = None
        else:
            if len(code) < n: code = d[at:at + n]
            try: data = oodle_supposed(code, raw)
            except DecoderServiceError as e:
                first, nl, rest = str(e).partition('\n')
                raise DecoderServiceError(f'{first} ({label}, shader row at {offset + at:#x}){nl}{rest}') from e
        if data is None and required:
            red(f'{label}: decoder refused shader at {offset + at:#x} ({n} stored bytes, {raw} expected)')
        return data

    def proved(rows):
        unreadable = None
        for row in rows:
            at, n, raw, _ = row
            if taken.get(at) == raw: break
            s = record(row, probe=True)
            if s is unprobed: continue   # a later record can still establish this table
            if s is not None and (uepak.lslg(s) or uepak.sage_record(s)):
                decoded[at] = s
                break
            if shader_file and s is not None and n < raw and (uepak.OODLE_BLOCK.match(d, at) or ZLIB_HEAD.match(d, at)):
                red(f'{label}: decoded shader at {offset + at:#x} is not a known record')
            if unreadable is None: unreadable = row
        else: return False
        # A later shader proves that the earlier unreadable row also belongs to this table.
        if unreadable:
            at, n, raw, _ = unreadable
            red(f'{label}: unreadable shader row at {offset + at:#x} ({n} stored bytes, {raw} expected)')
        return True
    start = 0
    if kind == 'package' and d[:4] == UE3_TAG and len(d) >= 28:
        legacy = struct.unpack_from('<i', d, 4)[0]
        if legacy in (-6, -7, -8):
            versions_at = 24 if legacy == -8 else 20
            count = struct.unpack_from('<i', d, versions_at)[0]
            at = versions_at + 4 + 20 * count
            if count >= 0 and at + 4 <= len(d):
                header = struct.unpack_from('<i', d, at)[0]
                if at + 4 <= header <= len(d): start = header
    declared = start > 0 or kind in ('global', 'export', 'shader')
    map_rows = uepak.shader_map_entries(d, proved, start, declared=kind if declared else None)
    for row in map_rows:
        at, n, raw, f = row
        if taken.get(at) == raw: continue
        s = decoded.pop(at, None)
        if s is None: s = record(row)
        if s is None: red(f'{label}: unreadable shader row at {offset + at:#x}')
        if s[:4] == b'LSLG':
            take(s, at)
            continue
        rec = uepak.sage_record(s)
        if not rec: red(f'{label}: the shader record at {offset + at:#x} (frequency {f}) is not a record of the known layout')
        _, ctl, code = rec
        if ue_ray_module(f'{label}: shader at {offset + at:#x}', f, ctl, code): continue
        st = nvn2_stage(ctl, code)
        why = check(label, st, ctl, code) if st else 'no stage'
        if why: red(f'{label}: shader at {offset + at:#x} ({st}): {why}')
        out.append((f'{label}#UE{offset + at:x}', st, bytes(ctl), bytes(code)))

    if oodle_inline:
        # UE 4.20 writes the raw and stored lengths before standalone Oodle shader streams.
        map_offsets = {at for at, _, _, _ in map_rows}
        for match in uepak.OODLE_BLOCK.finditer(d):
            at = match.start()
            if at < 12 or at in map_offsets or at in taken or at + 6 > len(d): continue
            raw, stored = struct.unpack_from('<QI', d, at - 12)
            if not (16 <= stored < raw <= 1 << 24 and raw >= 0x890 and at + stored <= len(d)): continue
            size = int.from_bytes(d[at + 2:at + 5], 'big') & 0x3ffff
            if not (5 <= stored - size <= 9 if raw <= 0x40000 else 0 < size < stored): continue
            shader = oodle_supposed(bytes(d[at:at + stored]), raw)
            if shader is not None and uepak.lslg(shader):
                try: take(shader, at)
                except SystemExit: continue   # a speculative decode can resemble a shader with invalid control data

def arh_entries(d):
    """Monolith ARH1/ARH2 index → (path, ARD offset, stored size). The ARH1 XOR trie
    reconstructs full paths; the metadata table supplies the actual file bounds.
    Format: https://github.com/roccodev/ard-tools/blob/master/docs/arh1.md
    Xenoblade 3 2.2.1: 76,445 entries in bf3.arh, 9.05 GB in bf3.ard."""
    if d[:4] == b'arh2':
        # ARH2 (Xenoblade X DE) replaces paths with hashes. Entries are
        # (u64 hash, u32 disk size, u32 expanded size); offsets accumulate
        # aligned disk sizes, which already include any XBC1 wrapper.
        # Layout: Nenkai/XbxDeTool, ArchiveHeaderFile.cs; checked against sts.arh.
        if len(d) < 16: red('ARH2: truncated header')
        count, align = struct.unpack_from('<2I', d, 4)
        if not align or align & (align - 1): red('ARH2: invalid file alignment')
        if count > (len(d) - 16) // 16: red('ARH2: index table out of bounds')
        out, off = [], 0
        for i in range(count):
            key, size, _ = struct.unpack_from('<Q2I', d, 16 + i * 16)
            if size: out.append((f'/#{key:016x}', off, size))
            off += (size + align - 1) & -align
        return out
    if len(d) < 48 or d[:4] != b'arh1': return []
    _, count, so, sn, no, nn, fo, fn, key = struct.unpack_from('<9I', d, 4)
    if nn != count * 8 or any(o > len(d) or n > len(d) - o for o, n in ((so, sn), (no, nn), (fo, fn * 24))): red('ARH1: index table out of bounds')
    key = (key ^ 0xf3f35353).to_bytes(4, 'little')
    # The format encrypts whole u32 words; a final partial word stays plain.
    dec = lambda o, n: bytes(v ^ key[i & 3] for i, v in enumerate(d[o:o + (n & ~3)])) + d[o + (n & ~3):o + n]
    strings = dec(so, sn); nodes = list(struct.iter_unpack('<ii', dec(no, nn)))
    names = {}
    for i, (nxt, prev) in enumerate(nodes):
        if nxt >= 0 or prev < 0: continue
        off = -nxt
        if off >= len(strings) or (end := strings.find(b'\0', off)) < 0 or end + 5 > len(strings) or not strings[off:end].isascii(): red('ARH1: invalid path suffix')
        fid = struct.unpack_from('<I', strings, end + 1)[0]; prefix = []; cur = i; seen = set()
        while cur:
            if cur in seen or not 0 <= cur < len(nodes): red('ARH1: invalid path trie')
            seen.add(cur); parent = nodes[cur][1]
            if not 0 <= parent < len(nodes): red('ARH1: invalid path parent')
            ch = cur ^ nodes[parent][0]
            if not 0 <= ch < 128: red('ARH1: invalid path character')
            prefix.append(ch); cur = parent
        names[fid] = (bytes(reversed(prefix)) + strings[off:end]).decode('ascii')
    out = []
    for i in range(fn):
        off, size, raw, flags, fid = struct.unpack_from('<Q4I', d, fo + i * 24)
        # HasXbc1Header (bit 1): stored size excludes the 48-byte wrapper.
        if size: out.append((names.get(fid, f'#{fid}'), off, size + (48 if flags & 2 else 0)))
    return out


def arh_jobs(files, parts=64):
    jobs, used = [], set()
    for path, rel in files:
        if not path.endswith('.arh'): continue
        with open(path, 'rb') as f: d = f.read()
        if d[:4] not in (b'arh1', b'arh2'): continue
        ard = path[:-4] + '.ard'
        if not os.path.isfile(ard): red(f'{rel}: ARH index has no ARD data file')
        entries = arh_entries(d); length = os.path.getsize(ard)
        if any(o > length or n > length - o for _, o, n in entries): red(f'{rel}: ARD entry out of bounds')
        step = max(1, (len(entries) + parts - 1) // parts)
        jobs += [(ard, rel[:-4] + '.ard', (b'ARH', entries[i:i + step])) for i in range(0, len(entries), step)]
        used.update((path, ard))
    return jobs, used


def xbc_data(d, off):
    """An XBC1 stream: 48-byte header, stored / zlib / zstd payload. Return
    (decoded bytes, end), or None for bytes that merely resemble a header."""
    if off + 48 > len(d) or d[off:off + 4] != b'xbc1': return None
    kind, raw, size = struct.unpack_from('<3I', d, off + 4)
    if kind not in (0, 1, 3) or not size or off + 48 + size > len(d): return None
    data = d[off + 48:off + 48 + size]
    if kind == 1: data = zlib.decompress(data)
    elif kind == 3: data = zstd_mod().decompress(data)
    if len(data) != raw: red(f'XBC1 @{off:#x}: expected {raw} bytes, decoded {len(data)}')
    return data, off + 48 + size


def monolith_cmp_data(d, off):
    """Firehawk effect archives: cmp\\0zlib, stored/raw sizes, zlib payload.
    These independently compressed shader resources sit inside XBC1 entries."""
    if off + 16 > len(d) or d[off:off + 8] != b'cmp\0zlib': return None
    size, raw = struct.unpack_from('<2I', d, off + 8)
    if not size or size > len(d) - off - 16: return None
    z = zlib.decompressobj()
    try: data = z.decompress(d[off + 16:off + 16 + size]) + z.flush()
    except zlib.error as e: red(f'cmp zlib @{off:#x}: damaged payload ({e})')
    if not z.eof or z.unused_data or len(data) != raw: red(f'cmp zlib @{off:#x}: payload does not match stored/raw sizes')
    return data, off + 16 + size


def hcps_shaders(d, base, label):
    """HCPS shader programs (Monolith's wishp, also embedded in models/map
    streams). SLCT gives the control/code ranges and variant descriptors; each
    NVSD's final stage record gives their sizes. Pair stages within each variant.
    Layout cross-checked against xc3_lib/src/spch.rs and the game's own bytes."""
    def span(off, n):
        if off < base or off > len(d) or n > len(d) - off: red(f'{label} HCPS @{base:#x}: section out of bounds')
        return d[off:off + n]
    span(base, 72)
    table, count = struct.unpack_from('<2I', d, base + 8)
    slct_off, slct_size, code_off, code_size, ctl_off, ctl_size = struct.unpack_from('<6I', d, base + 24)
    span(base + table, count * 8)
    slcts, codes, ctls = (span(base + o, n) for o, n in ((slct_off, slct_size), (code_off, code_size), (ctl_off, ctl_size)))
    if not code_size and not ctl_size: return []   # source-only GLSL programs (DLC model streams), no NVN binaries to extract
    out = []
    for i in range(count):
        s = struct.unpack_from('<I', d, base + table + 8 * i)[0]
        if s + 72 > len(slcts) or slcts[s:s + 4] != b'SLCT': red(f'{label} HCPS: invalid SLCT {i}')
        num, ptr = struct.unpack_from('<2I', slcts, s + 16)
        c, cn, k, kn = struct.unpack_from('<4I', slcts, s + 40)
        ce, ke = c + cn, k + kn
        if s + ptr + num * 8 > len(slcts) or ce > len(ctls) or ke > len(codes): red(f'{label} HCPS SLCT {i}: variant range out of bounds')
        for j in range(num):
            po, pn = struct.unpack_from('<2I', slcts, s + ptr + j * 8); p = s + po
            if pn < 32 or p + pn > len(slcts): red(f'{label} HCPS: invalid NVSD')
            vo, vn = struct.unpack_from('<2I', slcts, p + 24)
            if not vn or vo + vn * 20 > pn: red(f'{label} HCPS: invalid NVSD stage records')
            _, vs, ps, vc, pc = struct.unpack_from('<5I', slcts, p + vo + (vn - 1) * 20)
            pend, kend = c + vc + pc, k + vs + ps
            if pend > ce or kend > ke: red(f'{label} HCPS: program exceeds SLCT range')
            # A vertex bundle can include a geometry stage (shd_lgt.wishp:
            # 768-byte vertex + 256-byte geometry, two 0x880 controls). NVSD's
            # vertex size covers both; each NVN control gives its own code size.
            while c < pend:
                # One asset can contain both Maxwell and NVN2 HCPS programs
                # (Xenoblade X DE). Read each control's own version and lengths.
                if c + NVN2_KEY_CTL > pend: red(f'{label} HCPS: truncated control')
                nvn2 = nvn2_ctl(ctls[c:c + NVN2_KEY_CTL])
                if not nvn2 and c + 0x708 > pend: red(f'{label} HCPS: truncated control')
                nc = struct.unpack_from('<I', ctls, c + (0x30 if nvn2 else 0x20))[0]
                nk = struct.unpack_from('<I', ctls, c + (0x44 if nvn2 else 0x704))[0]
                if nc < (NVN2_KEY_CTL if nvn2 else 0x760) or c + nc > pend or not nk or k + nk > kend: red(f'{label} HCPS: shader exceeds program range')
                ctl, code = ctls[c:c + nc], codes[k:k + nk]; c += (nc + 7) & ~7; k += nk
                st = nvn2_stage(ctl, code) if nvn2 else glslc_stage(ctl, code)
                why = check(label, st, ctl, code) if st else 'unknown stage'
                if why: red(f'{label} HCPS SLCT {i} variant {j}: {why}')
                out.append((f'{label}#HCPS@{base:#x}#var{i}.{j}', st, ctl, code))
            if k != kend: red(f'{label} HCPS: unused program code bytes')
        if c != ce or k != ke: red(f'{label} HCPS SLCT {i}: unused control/code bytes')
    return out


def slct_shaders(d, base, label):
    """A standalone SLCT has its control/code offsets relative to itself.
    Monolith embeds this form in main, without an HCPS header. Present those
    same relative sections to the HCPS reader; no code or control bytes change.
    Its text-bearing control sections are individually aligned to eight bytes."""
    if base + 72 > len(d): return []
    c, cn, k, kn = struct.unpack_from('<4I', d, base + 40)
    size = max(c + cn, k + kn)
    if min(c, k) < 72 or size > len(d) - base: return []
    header = bytearray(80); header[:4] = b'HCPS'
    struct.pack_into('<2I', header, 8, 72, 1)
    struct.pack_into('<6I', header, 24, 80, size, 80, size, 80, size)
    return hcps_shaders(bytes(header) + d[base:base + size], 0, f'{label}#SLCT@{base:#x}')


def monolith_shaders(d, label, out):
    """Scan decoded archive entries and their XBC1 streams without relying on
    extensions: model streams and map data embed HCPS alongside other assets."""
    pos = 0; compressed = []
    # Separate literal scans use Python's fast substring search. Alternation's
    # character-set search is costly across the archive's decoded texture data.
    markers = sorted((m.start(), magic == b'xbc1', len(magic)) for magic in (b'xbc1', b'cmp\0zlib') for m in re.finditer(magic, d))
    for off, xbc, size in markers:
        if off < pos: continue
        result = xbc_data(d, off) if xbc else monolith_cmp_data(d, off)
        pos = off + size if result is None else result[1]
        if result is not None:
            compressed.append((off, pos))
            monolith_shaders(result[0], f'{label}#{"XBC1" if xbc else "cmp-zlib"}@{off:#x}', out)
    ci = 0
    for m in re.finditer(b'HCPS', d):
        base = m.start()
        while ci < len(compressed) and compressed[ci][1] <= base: ci += 1
        if ci < len(compressed) and compressed[ci][0] <= base: continue   # a zstd literal is not a decoded container
        if base + 8 <= len(d) and struct.unpack_from('<I', d, base + 4)[0] in (1000, 1010): out.extend(hcps_shaders(d, base, label))
    # Effect asset packs keep complete GLSLC outputs alongside HCPS programs.
    # As above, compressed literals are visited only after decoding their stream.
    out.extend(glslc_shaders(d, label, need=False, skip=compressed))


def arh_shaders(path, rel, entries, out):
    with open(path, 'rb') as f:
        for name, off, size in entries:
            f.seek(off); data = f.read(size)
            monolith_shaders(data, f'/{rel}{name}', out)


SPOOL_OUT = int(os.environ.get('DM_SPLIT_SPOOL', 256 << 20))   # bytes: a loose zstd or gzip file that grows past this is decoded into a temporary file and read through a mapping (BananaNative #815)

def spooled(blocks):
    """The decoded blocks as one buffer: bytes, or past SPOOL_OUT a mapping of a temporary file, so a large loose file is never held in memory whole"""
    import tempfile
    from romfs import mapped_bytes
    with tempfile.SpooledTemporaryFile(max_size=SPOOL_OUT) as t:
        for b in blocks: t.write(b)
        n = t.tell()
        if n <= SPOOL_OUT: t.seek(0); return t.read()
        t.rollover(); t.flush()
        return mapped_bytes(t)   # 352: not a bare mmap, where b'BNSH' in d is always False: Ocarina of Time's Model.Product.110 (320 MiB, 51,741 shaders) was passed over as a file without any

def zstd_blocks(path, options):
    """A zstd file's frames decoded piece by piece (skippable and empty frames give nothing); a cut file is an error, as zstd.decompress makes it"""
    zstd = zstd_mod(); dec = None
    with open(path, 'rb') as f:
        while b := f.read(1 << 20):
            while b:
                if dec is None: dec = zstd.ZstdDecompressor(**options)
                out = dec.decompress(b, 4 << 20)
                while True:
                    if out: yield out
                    if dec.eof or dec.needs_input: break
                    out = dec.decompress(b'', 4 << 20)
                if not dec.eof: break
                b, dec = dec.unused_data, None
    if dec is not None: raise zstd.ZstdError(f'{path}: compressed data ended before the end of its last frame')

GZIP_FLOOR = 1 << 30   # ungzip's budget for any file: deflate reaches about 1000x on repetitive data, and a file over budget counts as unreadable, which stops a registered game's build even if it holds no shaders

def ungzip(d, label):
    """Validate every gzip member and bound decoded bytes before looking for shader containers."""
    import gzip, io
    limit = max(GZIP_FLOOR, NEST * len(d))
    try:
        with gzip.GzipFile(fileobj=io.BytesIO(d)) as stream:
            def blocks():
                n = 0
                while b := stream.read(1 << 20):
                    n += len(b)
                    if n > limit: red(f'{label}: gzip stream expands beyond its {limit:#x} byte budget')
                    yield b
            return spooled(blocks())
    except (OSError, EOFError, zlib.error) as e: return red(f'{label}: invalid gzip stream ({e})')


def yaz0(s, label='Yaz0'):
    """Yaz0 decompression (Super Mario 3D World + Bowser's Fury: almost all of RomFS is .szs = SARC wrapped in Yaz0). Pure Python runs at about 20–45 MB/s per core, under a minute for the whole 4.7 GB RomFS in parallel, and needs no extra dependency.
    Group header bits: 1 = one literal byte; 0 = back-reference, 2 bytes {length high nibble, 12-bit distance} (distance + 1); length 0 reads one more byte + 0x12, else + 2. Overlapping copies are expanded by their period"""
    n = int.from_bytes(s[4:8], 'big'); out = bytearray(); si = 16
    try:
        while len(out) < n:
            h = s[si]; si += 1
            for _ in range(8):
                if h & 0x80:
                    out.append(s[si]); si += 1
                else:
                    b1, b2 = s[si], s[si + 1]; si += 2
                    dist, ln = ((b1 & 15) << 8 | b2) + 1, b1 >> 4
                    if ln: ln += 2
                    else: ln = s[si] + 0x12; si += 1
                    st = len(out) - dist
                    if st < 0: red(f'{label}: a back-reference at {si:#x} reaches {-st:#x} bytes before the start')
                    out += out[st:st + ln] if dist >= ln else (out[st:] * (ln // dist + 1))[:ln]
                if len(out) >= n: break
                h <<= 1
    except IndexError: red(f'{label}: the Yaz0 stream ends at {len(s):#x} with {len(out):#x} of its {n:#x} bytes decoded')
    return bytes(out[:n])

def sarc_members(d, label='SARC'):
    """(name, bytes) of each member of a SARC: the header, SFAT (its entries), SFNT (the names), then the data, where every member lies. A member range outside the data
    (one spanning the whole archive would be scanned as the archive again, without end) is a damaged archive"""
    hl, bom, size, doff = field(d, '<HHII', 4, f'{label} SARC header')
    n = field(d, '<H', hl + 6, f'{label} SFAT header')[0]
    names = hl + 12 + 16 * n + 8
    if not names <= doff <= len(d): red(f'{label}: SARC data at {doff:#x}, its {n} entries and the names end at {names:#x}, the archive at {len(d):#x}')
    for i in range(n):
        h, attr, s, e = struct.unpack_from('<IIII', d, hl + 12 + 16 * i)
        if not s <= e <= len(d) - doff: red(f'{label}: SARC member {i} at {s:#x}..{e:#x} of the data lies outside its {len(d) - doff:#x} bytes')
        if attr >> 24:   # up to the name's own NUL: splitting the rest of the archive per member was quadratic (Fire Emblem Fortune's Weave's Layout/Common.arc.zst: 6 minutes)
            o = names + (attr & 0xffffff) * 4; z = d.find(b'\0', o)
            nm = d[o:z if z >= 0 else len(d)].decode('utf-8', 'replace')
        else: nm = f'#{i}'
        yield nm, d[doff + s:doff + e]

NV_STAGES = ['vs', 'ps', 'gs', 'hs', 'ds', 'cs']   # NVN stage order
COMMON, TREES = None, {}   # Unity common strings and borrowed type trees (given when the pool starts)
ZDICTS, _ZD = {}, {}       # zstd dictionaries by ID (given when the pool starts) and their digested form in this process

LARGE_FILE = int(os.environ.get('DM_SPLIT_LARGE', 256 << 20))   # bytes: a file read whole at least this large is read by one pool worker at a time (scan_file_in)
LARGE_LOCK = None   # the pool's lock for such files; None in this process (InProcess runs one job at a time)

def _pool_init(common, trees, zdicts={}, large_lock=None):
    global COMMON, TREES, ZDICTS, LARGE_LOCK
    COMMON, TREES, ZDICTS, LARGE_LOCK = common, trees, zdicts, large_lock

def zs_dicts(romfs):
    """Tears of the Kingdom compresses its RomFS files with zstd dictionaries (the frame header names one, ID 1 for the shader packages). They ship as Pack/ZsDic.pack.zs:
    a SARC (itself plain zstd) of *.zsdic files, each a zstd dictionary (magic 0xEC30A437, then its ID). → {ID: dictionary}; {} without that file (Mario's .zs are plain zstd)"""
    p = os.path.join(romfs, 'Pack/ZsDic.pack.zs')
    if not os.path.exists(p): return {}
    d = zstd_mod().decompress(open(p, 'rb').read())
    return {struct.unpack_from('<I', m, 4)[0]: m for _, m in sarc_members(d, '/Pack/ZsDic.pack.zs') if m[:4] == bytes.fromhex('37a430ec')}

def zs_dict_id(d):
    """The zstd dictionary a frame names (0: none)"""
    fhd = d[4] if len(d) > 5 and d[:4] == ZSTD_MAGIC else 0
    n, o = (0, 1, 2, 4)[fhd & 3], 6 - (fhd >> 5 & 1)   # dictionary ID size; it follows the window descriptor, which single-segment frames omit
    return int.from_bytes(d[o:o + n], 'little')

def zs_frame_ok(d):
    """Whether d starts with a well-formed zstd frame header and first block header: the descriptor's reserved bit clear, a block type other than 3 (reserved), a block of
    at most 128 KiB. zstd's magic turns up by chance in large compressed files (once in Metroid Prime 4's 3.85 GB DuplicateData.pak: a "frame" naming dictionary 43994
    whose first block has type 3); about 1 in 40 chance matches pass"""
    fhd = d[4] if len(d) > 4 else 8
    single = fhd >> 5 & 1
    h = 5 + (1 - single) + (0, 1, 2, 4)[fhd & 3] + (single, 2, 4, 8)[fhd >> 6]   # magic, descriptor, window descriptor, dictionary ID, content size
    if fhd & 8 or len(d) < h + 3: return False
    b = int.from_bytes(d[h:h + 3], 'little')
    return b >> 1 & 3 != 3 and b >> 3 <= 128 << 10

def unzs_dict(d, did, where):
    """zstd frames that name dictionary did, decompressed with it from ZDICTS"""
    zstd = zstd_mod()
    if did not in ZDICTS: red(f'{where}: a frame needs zstd dictionary {did}, which Pack/ZsDic.pack.zs does not have')
    if did not in _ZD: _ZD[did] = zstd.ZstdDict(ZDICTS[did])
    return zstd.decompress(d, zstd_dict=_ZD[did])

import shutil
_ZSTD_CMD = shutil.which('zstd')

def unzs(path):
    """A zstd file decompressed: frames without a dictionary through the zstd command as before (fed the bytes: inside a RomFS image the path is not a file the command can open),
    frames that name one with that dictionary from ZDICTS"""
    if os.path.getsize(path) >= SPOOL_OUT // 16:   # it may decode past SPOOL_OUT: piece by piece
        with open(path, 'rb') as f: did = zs_dict_id(f.read(64))
        if did and did not in ZDICTS: red(f'{path}: a frame needs zstd dictionary {did}, which Pack/ZsDic.pack.zs does not have')
        if did and did not in _ZD: _ZD[did] = zstd_mod().ZstdDict(ZDICTS[did])
        return spooled(zstd_blocks(path, {'zstd_dict': _ZD[did]} if did else {}))
    with open(path, 'rb') as f: d = f.read()
    did = zs_dict_id(d)
    if not did:
        if _ZSTD_CMD: return subprocess.run([_ZSTD_CMD, '-d', '-c', '-q'], input=d, capture_output=True, check=True).stdout
        return zstd_mod().decompress(d)   # no zstd command (the phone, android/ONDEVICE.md): the module, the same bytes
    return unzs_dict(d, did, path)

def frame_size(f):
    """The uncompressed size a zstd or LZ4 frame header records, None when it records none"""
    if f[:4] == LZ4_FRAME_MAGIC:   # FLG, BD, then the 8-byte content size when FLG bit 3 is set
        return int.from_bytes(f[6:14], 'little') if len(f) > 14 and f[4] & 8 else None
    fhd = f[4] if len(f) > 5 else 0
    single, n = fhd >> 5 & 1, (fhd >> 5 & 1, 2, 4, 8)[fhd >> 6]   # a single-segment frame always records it (1 byte at least), others only with a size flag
    if not n: return None
    o = 6 - single + (0, 1, 2, 4)[fhd & 3]   # after the window descriptor and the dictionary ID
    return int.from_bytes(f[o:o + n], 'little') + (256 if n == 2 else 0)

def lz4_frame(f, limit=None):
    """An LZ4 frame (lz4's Frame format) decompressed block by block with lz4.block, which every packing Python has: the phone's carries python-lz4's block module
    only (android/ondevice/build.sh), and the frame module's absence left the .cmp containers closed, among them the 9,092 of Kirby and the Forgotten Land's
    add-on that hold its Switch 2 Edition's shaders (BananaNative #356). A linked block decodes with the frame's last 64 KiB as its dictionary. The checksums are
    not verified: unsized checks the size against its prefix. With limit (gen_decode): → (the frame decompressed, its length in f), or (its first limit bytes, None)
    once it holds more, so f may run on past the frame"""
    import lz4.block
    flg, bd = f[4], f[5]
    if flg >> 6 != 1 or not 4 <= bd >> 4 & 7: raise ValueError(f'an LZ4 frame descriptor this reader does not know (FLG {flg:#04x}, BD {bd:#04x})')
    bmax = 1 << 8 + 2 * (bd >> 4 & 7)   # the block maximum: 4 = 64 KiB … 7 = 4 MiB
    linked = not flg & 0x20
    o, out = 6 + (8 if flg & 8 else 0) + (4 if flg & 1 else 0) + 1, bytearray()   # after the content size and dictionary ID when present, and the header checksum
    while True:
        if o + 4 > len(f): raise ValueError('the LZ4 frame ends before its end mark')
        n = int.from_bytes(f[o:o + 4], 'little'); o += 4
        if not n:
            o += 4 if flg & 4 else 0   # the content checksum after the end mark
            if limit is not None and o > len(f): raise ValueError('the LZ4 frame ends inside its content checksum')
            return bytes(out) if limit is None else (bytes(out), o)
        stored, n = n >> 31, n & 0x7FFFFFFF
        if n > bmax or o + n > len(f): raise ValueError(f'an LZ4 block of {n} bytes (at most {bmax}, {len(f) - o} left)')
        b = f[o:o + n]; o += n + (4 if flg & 0x10 else 0)   # and its checksum when the frame has them
        if stored: out += b
        elif linked and out: out += lz4.block.decompress(b, uncompressed_size=bmax, dict=bytes(out[-0x10000:]))
        else: out += lz4.block.decompress(b, uncompressed_size=bmax)
        if limit is not None and len(out) > limit: return bytes(out[:limit]), None

def unsized(d, where):
    """A size-prefixed frame (HAL's .cmp containers, Kirby and the Forgotten Land): a 4-byte little-endian uncompressed size, then a zstd frame (with a dictionary as for a zstd file)
    or an LZ4 frame (its ubin/ map data) → the frame decompressed. Bytes whose frame header records another size are not such a container and are returned as they are (Tears of the
    Kingdom's 1,202 Cave/…/C.crbin.<hash>/*.quad files: the word before the frame is that hash). A frame that records none must decompress to exactly the prefix's size; one that does not,
    or does not decompress, is reported and returned as it is. So is a dictionary ZDICTS does not have, rather than stopping the split as for a zstd file: the ID may be any bytes after a magic at +4"""
    n, f = struct.unpack_from('<I', d)[0], d[4:]
    if frame_size(f) not in (None, n): return d
    did = zs_dict_id(f)
    try:
        if f[:4] == LZ4_FRAME_MAGIC: dec = lz4_frame(f)
        elif did and did not in ZDICTS: dec = None
        else: dec = unzs_dict(f, did, where) if did else zstd_mod().decompress(f)
    except Exception as e: why = str(e) or type(e).__name__
    else:
        if dec is None: why = f'the frame needs zstd dictionary {did}, which Pack/ZsDic.pack.zs does not have'
        elif len(dec) == n: return dec
        else: why = f'the size prefix says {n} bytes, the frame holds {len(dec)}'
    print(f'[RED] {where}: a size-prefixed frame that did not open ({why}): the file is read as it is', flush=True)   # a container that stays closed holds its shaders unread
    return d

def unity_program(code, where, stage=None):
    """Unity's Switch program code → [(stage, control, code)]; stage = the subprogram's stage from m_ParsedForm, which only the pre-2019.3 layout needs"""
    if len(code) >= 0x14 and code[0x10:0x14] == CTL_MAGIC:   # before 2019.3: 0x10 header + control section + code area, one stage
        if stage is None: red(f'{where}: pre-2019.3 subprogram whose stage is not in m_ParsedForm')
        nctl, ncode = struct.unpack_from('<2i', code, 8); a = 0x10; end = a + nctl + ncode
        ctl, cd = code[a:a + nctl], code[a + nctl:end]
        why = check(where, stage, ctl, cd) if end <= len(code) else 'block out of bounds'
        if why: red(f'{where} {stage}: {why}')
        if end != len(code): red(f'{where}: program code is {len(code):#x} bytes, but control section + code area end at {end:#x}')
        return [(stage, ctl, cd)]
    h = struct.unpack_from('<24i', code, 0); out = []; end = 0x60
    for i, st in enumerate(NV_STAGES):
        off, nctl, ncode = h[6 + i], h[12 + i], h[18 + i]
        if off == -1: continue
        a = 0x60 + off; ctl, cd = code[a:a + nctl], code[a + nctl:a + nctl + ncode]
        why = check(where, st, ctl, cd) if a + nctl + ncode <= len(code) else 'block out of bounds'
        if why: red(f'{where} {st}: {why}')
        out.append((st, ctl, cd)); end = max(end, a + nctl + ncode)
    if end != len(code): red(f'{where}: program code is {len(code):#x} bytes, but the stage blocks end at {end:#x}')
    return out

def unity_stages(o):
    """Shader object → {subprogram index: stage}, from the passes of m_ParsedForm (progVertex / progFragment / ... m_SubPrograms[].m_BlobIndex)"""
    m = {}
    for sub in (o.get('m_ParsedForm') or {}).get('m_SubShaders', []):
        for p in sub.get('m_Passes', []):
            for field, st in (('progVertex', 'vs'), ('progFragment', 'ps'), ('progGeometry', 'gs'), ('progHull', 'hs'), ('progDomain', 'ds')):
                for sp in (p.get(field) or {}).get('m_SubPrograms', []): m.setdefault(sp.get('m_BlobIndex'), st)
    return m

def unity_code_blobs(o):
    """Shader object → the subprogram indices that hold program code, or None when every entry does (before Unity 2022). Unity 2022 also keeps the parameters of each program in the blob
    as entries of their own (m_ParameterBlobIndices of each program), and the player's programs are m_PlayerSubPrograms[tier][].m_BlobIndex (Ace Attorney Investigations Collection, Unity 2022.3).
    Both fields came together: UnityPy's type trees for 2020.3.18 (Engage) and 2021.3 have neither, so older games read every entry as before"""
    progs = [p.get(f) or {} for sub in (o.get('m_ParsedForm') or {}).get('m_SubShaders', []) for p in sub.get('m_Passes', [])
             for f in ('progVertex', 'progFragment', 'progGeometry', 'progHull', 'progDomain')]
    if not any('m_ParameterBlobIndices' in p for p in progs): return None
    return {sp['m_BlobIndex'] for p in progs for tier in p.get('m_PlayerSubPrograms', []) for sp in tier}

def unity_compute(x, base, trees):
    """ComputeShader objects (class 72) of a serialized file → [(where, 'cs', control, code)]: each kernel variant's code is a program code with one stage, compute (Monster Train 2,
    Unity 2022.3: the post-processing stack's 12 compute shaders, its colour grading LUT baker among them, in Data/sharedassets2.assets). Raises NoTree in the first pass, so the file is scanned
    again with the borrowed trees and unityfs.py's layouts; in the second pass a class still without a tree is reported and its kernels left out, as before compute shaders were read.
    Unity 2022.3 lists a kernel's variants in uniqueVariants; Unity 2020.3 keys them by keyword set in variantMap (AI: THE SOMNIUM FILES - nirvanA Initiative's bundles, whose type trees say so).
    Unity 2019.4 has no variant wrapper: each named kernel holds its code directly (Pokemon Brilliant Diamond's GPU skinning)."""
    import unityfs
    out = []; empty = []   # the kernel variants without code (below)
    try:
        for cid, pid, o in unityfs.serialized_objects(x, COMMON, {unityfs.CLASS_COMPUTE_SHADER}, trees):
            for v in o['variants']:
                for k in v['kernels']:
                    variants = k['uniqueVariants'] if 'uniqueVariants' in k else [p['second'] for p in k['variantMap']] if 'variantMap' in k else [k]
                    for i, u in enumerate(variants):
                        where = f'{base}#{o["m_Name"]}#{k["name"]}.{i}'
                        # a kernel variant with 0 bytes of code is no program (My Time at Sandrock's `shader` bundle: SkyboxCompute's CubemapFilteringSecondPassCS).
                        # unity_program raised on it, and the whole file went as unreadable, its 152 Shader objects with it
                        if not u['code']: empty.append(where); continue
                        out.extend((where, st, ctl, cd) for st, ctl, cd in unity_program(u['code'], where, 'cs'))
        if empty: print(f'unity compute: {len(empty)} kernel variant(s) without code left out (first: {empty[0]})', flush=True)   # counted, not silent
    except unityfs.NoTree as e:
        if not TREES: raise
        print(f'[RED] {base}: ComputeShader objects that no bundle lends a type tree to and unityfs.py has no layout for, their kernels are left out ({e})', flush=True)
        return []
    # The NSP script may derive shader-only tables when a new reader adds compute kernels to a registered build.
    # Emit the actual reader's key/source evidence; guessing from asset names could admit unrelated table changes.
    for where, _, ctl, code in out:
        print('unity compute source: ' + json.dumps([skey(ctl, code), where]), flush=True)
    return out

def unity_pass_pairs(o, programs):
    """Legacy one-stage programs → vertex / pixel-input-cover pairs within each parsed pass and platform.
    Unity selects the stages separately; their blob indices differ even with the same keywords (Obra Dinn's OneBit/Rope: vertex 0, pixel 8).
    Cover every pixel input of the pass, including variants with stage-specific keywords and stripped-variant fallbacks, without assuming equal keyword lists
    or forming the full Cartesian product. These supplemental pairs feed output padding through pso_pairs.tsv, leaving existing evidence-pair tables unchanged."""
    pairs = set()
    for sub in (o.get('m_ParsedForm') or {}).get('m_SubShaders', []):
        for p in sub.get('m_Passes', []):
            for plat in {plat for plat, _ in programs}:
                stages = {}
                for field, stage in (('progVertex', 'vs'), ('progFragment', 'ps')):
                    stages[stage] = {}
                    for sp in (p.get(field) or {}).get('m_SubPrograms', []):
                        program = programs.get((plat, sp.get('m_BlobIndex')))
                        if program and program[0] == stage:
                            _, ctl, code = program
                            stages[stage][skey(ctl, code)] = code
                cover = pixel_input_cover(stages['ps'])
                pairs.update((v, f) for v in stages['vs'] for f in cover)
    return pairs

def unity_shaders(d, label, out, trees):
    """Shaders and compute shaders in a UnityFS bundle or serialized file → out and legacy pass pairs; raises NoTree when no type tree is available"""
    import unityfs
    if COMMON is None: red(f'{label}: a Unity asset, but main has no Unity common string table')
    pairs = set(); empty = []   # the subprograms without code (below)
    sers = unityfs.bundle_files(d) if d[:8] == b'UnityFS\0' else [('', d)]
    for node, x in sers:
        if not unityfs.is_serialized(x): continue
        for cid, pid, o in unityfs.serialized_objects(x, COMMON, {unityfs.CLASS_SHADER}, trees):
            name = o['m_ParsedForm']['m_Name'] if 'm_ParsedForm' in o else o.get('m_Name', '?')
            stages = unity_stages(o)
            legacy = {}
            for plat, k, sp in unityfs.shader_programs(o, unity_code_blobs(o)):
                where = f'{label}{":" + node if node else ""}#{name}#var{plat}.{k}'
                # a blob entry of 0 bytes, or one whose program code is 0 bytes, is no program: left out and counted, as unity_compute does for a kernel without
                # code. Reading it raised, and the whole file went as unreadable. None was met in a game's files yet
                code = unityfs.subprogram(sp)[4] if sp else b''
                if not code: empty.append(where); continue
                programs = unity_program(code, where, stages.get(k))
                out.extend((where, st, ctl, cd) for st, ctl, cd in programs)
                if len(code) >= 0x14 and code[0x10:0x14] == CTL_MAGIC: legacy[plat, k] = programs[0]
            pairs |= unity_pass_pairs(o, legacy)
        out.extend(unity_compute(x, f'{label}{":" + node if node else ""}', trees))
        out.extend(unity_text_glslc(x, f'{label}{":" + node if node else ""}'))
    if empty: print(f'unity shaders: {len(empty)} subprogram(s) without code left out (first: {empty[0]})', flush=True)   # counted, not silent
    return pairs

def unity_text_glslc(x, base):
    """Whole GLSLC outputs that a game keeps in a TextAsset of a serialized file → [(where, stage, control, code)]. FINAL FANTASY CRYSTAL CHRONICLES Remastered Edition (Unity 2018.4.2f1)
    draws its maps and effects with programs of its own, outside Unity's Shader objects: the TextAsset shader.switch.vfxsb in Data/resources.assets (11 MB, header word 0x20160817) holds
    1,160 GLSLC outputs of a vertex and a pixel stage each (1,207 distinct keys), which the game hands to NVN itself; without them its ground tiles and effects were not drawn.
    The bytes are only decoded when the file holds the GLSLC magic, and glslc_shaders keeps only outputs that pass its checks, so files without such TextAssets give what they gave before"""
    import unityfs
    if b'\x91\x68\x86\x19' not in x: return []
    out = []
    for pid, name, b in unityfs.text_assets(x, COMMON):
        if b'\x91\x68\x86\x19' in b: out += glslc_shaders(b, f'{base}#{name}', need=False)
    return out

NNDX_STAGES = {1: 'vs', 2: 'ps', 3: 'gs', 6: 'cs'}
def nndx_shader(d, label):
    """Level-5's NNDXDHSC version 1 object (Inazuma Eleven: Victory Road's base CPK members under data/nx/shader/): binding tables, then one stage's code area and control section, then
    metadata. +0x08 the version, +0x0c the stage tag (vertex 1, pixel 2, geometry 3, compute 6), +0x48 / +0x4c the code area's offset and length, +0x50 / +0x54 the control section's. Both
    ranges are checked, and a graphics stage against its SPH header; scan_blob takes the object by its magic, not its name, and its record (#NNDX) is a program of one stage"""
    version, tag = field(d, '<II', 8, label)
    st = NNDX_STAGES.get(tag)
    if version != 1 or not st: red(f'{label}: unknown NNDXDHSC version {version} or stage {tag}')
    co, cn, so, sn = field(d, '<4I', 0x48, label)
    if co < 0x80 or cn == 0 or co + cn > so: red(f'{label}: invalid NNDXDHSC code range')
    code, ctl = span(d, co, cn, label), span(d, so, sn, label)
    why = check(label, st, ctl, code)
    if why: red(f'{label}: {why}')
    if st != 'cs' and sph_stage(code) != st: red(f'{label}: NNDXDHSC stage differs from the graphics header')
    return (f'{label}#NNDX', st, ctl, code)

NEST = 16   # archives in archives scan_blob opens (SARC, PlatinumGames' DAT): real files nest a few. A damaged or crafted one could nest one per header's length, or have every
            # member point at the same inner archive, its work doubling with each level. Two budgets of NEST times the file bound the work: left[0], the members a file's archives open,
            # each counted by what it takes up in its archive, and left[1], what its Yaz0 members expand to. Counting a Yaz0 member by what it expands to in the first budget paid twice
            # for the same bytes, once for the member and once for its members (GitHub issue #640: Mario Kart 8 Deluxe's UI/<lang>/race.sarc, 204 KB, holds one layout archive
            # that expands 9 times, which then added up to 18 times the file)
def scan_blob(d, label, out, depth=0, left=None):
    if depth > NEST: red(f'{label}: archives nested more than {NEST} deep')
    if d[:8] == b'NNDXDHSC': out.append(nndx_shader(d, label)); return   # a Level-5 single-stage object (nndx_shader)
    if d[:4] == BND4:   # 350: FromSoftware's archives (bnd4_members) and their NVN2 shaders (cgsb_shaders)
        for nm, m in bnd4_members(d, label): scan_blob(m, f'{label}/{nm}', out, depth + 1, left)
        return
    if d[:4] == CGSB: out.extend(cgsb_shaders(d, label)); return
    if d[:4] == b'SHN!': out.extend(shn_shaders(d, label)); return
    if d[:8] == SUMO_MUX:
        members = list(sumo_members(d, label))
        if left is None: left = [NEST * sum(len(member) for _, member in members)] * 2   # as with Yaz0, count decoded bytes, not compressed bytes
        for nm, member in members: scan_blob(member, label + nm, out, depth + 1, left)
        return
    if d[:4] in (b'HCPS', b'xbc1', b'DRSM') or d[:8] == b'cmp\0zlib':
        monolith_shaders(d, label, out)
        return
    if d[:8] == PACX4:   # LZ4 chunks: as with Yaz0, the budget counts decoded bytes
        parts = pacx4_parts(d, label)
        if left is None: left = [NEST * max(len(d), sum(len(p) for _, p in parts))] * 2
        for nm, p in parts: scan_blob(p, f'{label}/{nm}', out, depth + 1, left)
        return
    for m in re.finditer(b'SLCT\x03\x10\0\0', d): out.extend(slct_shaders(d, m.start(), label))
    stored = len(d)   # what the member takes up in its archive
    if d[:4] == b'Yaz0':
        if left is not None:   # charged by its header before it is decoded
            left[1] -= int.from_bytes(d[4:8], 'big')
            if left[1] < 0: red(f'{label}: the Yaz0 archive members expand to more than {NEST} times the file')
        d = yaz0(d, label)
    if left is None: left = [NEST * len(d)] * 2   # the file itself: what its archives' members may add up to, and what their Yaz0 may expand to
    else:
        left[0] -= stored
        if left[0] < 0: red(f'{label}: the archive members add up to more than {NEST} times the file (members that overlap)')
    if d[:4] == b'SARC':
        for nm, m in sarc_members(d, label): scan_blob(m, f'{label}/{nm}', out, depth + 1, left)
        return
    if d[:4] == b'NARC':   # Camelot's containers (cra.py): each member packed by its first byte, so its size says nothing about the budget above
        import cra
        try: members = cra.narc_members(d, label)
        except cra.Error as e: red(str(e))   # a layout cra names: the declared rejection
        for i, m in enumerate(members):   # unpacked one at a time: a NARC's members unpacked together can be many times its size
            try: m = cra.undo(m)
            except cra.Error as e: red(f'{label}/{i}: {e}')
            scan_blob(m, f'{label}/{i}', out, depth + 1)
        return
    if d[:4] == b'BAHS': out.extend(bahs_shaders(d, label)); return
    if d[:4] == b'NDSR': out.extend(ndsr_shaders(d, label)); return
    if d[:4] == b'NDVE': out.extend(ndve_shaders(d, label)); return
    if roulibr_table(d): out.extend(roulibr_networks(d, label, 'ROULIBR')); return
    if d[:4] == b'ROUL': out.extend(rouleau_shaders(d, label)); return
    if shaders := sead_prim_shaders(d, label): out.extend(shaders); return
    if d[:len(TFXO)] == TFXO: out.extend(tfxo_shaders(d, label)); return
    if d[:4] == b'MSHD': out.extend(mshd_shaders(d, label)); return
    if d[:4] == PGDAT and len(d) >= 0x1c and (mem := pgdat_members(d, label)) is not None:   # PlatinumGames
        for nm, m in mem: scan_blob(m, f'{label}/{nm}', out, depth + 1, left)
        return
    if d[:4] in PG_STAGES and len(d) >= 0x18 and d[(o := struct.unpack_from('<I', d, 0xc)[0]):o + 4] == CTL_MAGIC: out.extend(pg_shader(d, label)); return
    if shaders := pg_sized_shader(d, label): out.extend(shaders); return
    if (shaders := viper_shader(d, label)) is not None: out.extend(shaders); return   # Star Fox's shader binaries
    if d[:4] == b'VIPR':   # Star Fox's resource containers: two of them wrap the engine's NDSR upscaler networks (ounce-nvn2-upper_left_ndsr.bin), 40 shaders each, as a file inside
        for m in re.finditer(b'NDSR', d):
            if m.start() + 0x20 <= len(d) and d[m.start() + 4:m.start() + 6] == b'\x00\x01': out.extend(ndsr_shaders(d[m.start():], f'{label}#NDSR@{m.start():#x}'))
        return
    for m in re.finditer(b'BNSH\0\0\0\0', d):
        if m.start() + 0x20 > len(d): continue   # too near the end for a BNSH header
        size = struct.unpack_from('<I', d, m.start() + 0x1c)[0]
        if m.start() + size <= len(d) and d[m.start() + 0x60:m.start() + 0x64] == b'grsc': out.extend(bnsh_shaders(d, m.start(), label))
    if MGFX in d: out.extend(mgfx_shaders(d, label))
    if NEEDLE in d: out.extend(needle_shaders(d, label))
    if SUMO_NX in d or NVNSH in d: out.extend(sumo_shaders(d, label))

def may_hold_shaders(d):
    """Whether scan_blob can find a shader in a loose file's bytes, so that the others are not searched at all. Every shader has a control section, so the file holds its
    magic, unless it is a container whose members are packed (a SARC's Yaz0 members, a NARC's (cra.undo), PACX4's LZ4 chunks, MuxFDMR's zlib streams). The test was a
    list of the readers' own magics, which scan_blob's readers outgrew: sead's NVN2 primitive drawer, PlatinumGames' shader objects and DAT archives, a '.tfxo file'
    and Star Fox's VIPR containers were read inside an archive and left out as files of their own, with no line saying so. A file with one of those magics and no
    control section is still passed on, so that its reader says what is wrong with it (an XNB effect without NVN shaders, mgfx_shaders)"""
    if CTL_MAGIC in d or d[:4] == b'NARC' or d[:8] in (PACX4, SUMO_MUX) or d[:4] == b'SARC' and b'Yaz0' in d: return True
    return (b'BNSH\0\0\0\0' in d or b'BAHS' in d or d[:4] in (b'MSHD', b'NDSR', b'NDVE', b'ROUL') or b'\x91\x68\x86\x19' in d or MGFX in d or NEEDLE in d
            or SUMO_NX in d or NVNSH in d)

# The generic program finder: NVN and NVN2 programs found by their own structure (control sections and the code areas the layout around them gives) in files and in the
# compressed streams inside them, where no reader knows the container. The format readers stay first and exact; the finder covers what they cannot read, so a new engine's
# archive yields its programs without a reader written for it. It looks at:
#   · a whole file whose reader stopped (a layout the reader does not know, as Metroid Prime 4: Beyond's 60-byte ADIR entries were): read by the finder instead (scan_file);
#     the file then counts as read when the finder finished it, with the reader's red line kept, and stays unreadable (Prepare's completeness guard) when it did not
#   · a file read whole that no reader takes, or what its readers left in it (scan_buffer): its streams and the control sections no reader paired
#   · main: its streams (raw_shaders pairs main's loose control sections by the code's own references to them)
#   · a part a reader recognises as programs but cannot parse (snvn_shaders: Metroid Prime 4's MaterialArchive.arc keeps its programs as zstd records in its SNVN and NVN2 chunks)
# It runs for a provisional profile only (a game no curated profile describes, split_android.py): a curated profile's survey stays its readers' alone, so its tables and the
# targeted split's comparison with them do not move. DM_SPLIT_GENERIC=1 / 0 turns it on or off for any profile
GENERIC = os.environ.get('DM_SPLIT_GENERIC', '1' if GAME.get('provisional', '') == '1' else '0') == '1'
GEN_SNIFF = 0x10000   # output bytes of a stream the finder looks at first: in a file a reader took, or none did, only a stream that shows a sign of programs there is decoded
# whole (gen_sign). A file whose reader stopped and a part a reader hands over have every stream decoded whole: a container's programs may lie past its first 64 KB
# (Ocarina of Time's .bfsha and .vsetb files: their BNSH after the header and string tables)
GEN_STREAM = 1 << 30   # the largest stream decoded whole (as ungzip's GZIP_FLOOR): a larger one that shows a sign of programs is a part not finished. Ocarina of Time's
# largest shader archive (Shader/Model.Product.110…bfsha.zs) is one 320 MB frame, which scan_whole decompresses whole too
GEN_NEST = 3   # streams inside streams
GEN_SPACE, GEN_FLOOR = 16, 64 << 20   # what one file's streams may decode to in all, the sniffs included: GEN_SPACE times the file plus GEN_FLOOR (as scan_blob's NEST budget)
GEN_STREAMS = tuple(re.compile(p) for p in (rb'\x28\xb5\x2f\xfd', rb'\x04\x22\x4d\x18', rb'\x78[\x01\x5e\x9c\xda]', rb'\x1f\x8b\x08'))   # zstd and LZ4 frames, zlib and gzip streams,
# by their first bytes: four searches, merged (gen_streams); re searches one of them at about 2.8 GB/s on the Mac and their alternation at 0.38
# Oodle has no frame magic and does not record its size: its streams are read where a reader knows them (the phone's decoder service)
GEN_HEADS = (b'SARC', b'Yaz0', b'NARC', b'BNSH', b'BAHS', b'NDSR', b'NDVE', b'ROUL', b'MSHD', b'SHN!', b'HCPS', b'xbc1', b'DRSM')   # containers scan_blob opens by their first bytes

class GenState:
    """One file's generic scan: what its streams may still decode to (left), the parts it could not finish (short), its control sections with no code area (lost),
    and whether every stream is decoded whole (whole), not only those that show a sign of programs"""
    def __init__(self, size, whole): self.left, self.short, self.lost, self.whole = GEN_SPACE * size + GEN_FLOOR, [], 0, whole

def gen_ctl(d, c):
    """The control section at c, as the generic finder takes one → (its own length, its code area's length), or None. NVN2 (version 0xc9): the code area's length at +0x44
    and its own at +0x30 (0xd8 or 0x108 in BNSH files and in Metroid Prime 4: Beyond's records; 0 in memory and in agl's files, then 0xd8). NVN (version 1): +0x704 and +0x20
    (0x840 on SDK 4, 0x880 on SDK 12), and the data GLSLC puts after the section (+0x7e8 / +0x7ec, as snvn_records)"""
    if c + 0x48 > len(d): return None
    ver, gen = struct.unpack_from('<I', d, c + 4)[0], os.environ.get('DM_SPLIT_NVN')
    if gen in ('1', '2') and (ver == 0xc9) != (gen == '2'): return None   # the other NVN generation's (generic_programs leaves its programs out): not counted as lost either
    if ver == 0xc9:
        own, n = struct.unpack_from('<I', d, c + 0x30)[0] or 0xd8, struct.unpack_from('<I', d, c + 0x44)[0]
        if not 0x68 <= own < 0x10000: return None   # at least to the thread group and shared memory (compute_facts)
    elif ver == 1 and c + 0x7f0 <= len(d):
        own, n = struct.unpack_from('<I', d, c + 0x20)[0], struct.unpack_from('<I', d, c + 0x704)[0]
        if not 0x760 <= own < 0x10000: return None
        x, xn = struct.unpack_from('<II', d, c + 0x7e8)
        if xn and own <= x < 0x10000 and xn < 0x10000: own = x + xn
    else: return None
    return (own, n) if 0 < n < 1 << 24 and c + own <= len(d) else None

def gen_stage(ctl, code, exact):
    """The stage of a control section and the code area the generic finder pairs with it, or None when the code area is not its: check()'s test, no control magic in the code
    area (record_problem), a compute shader's thread group filled (split_tables stops the split on a 0), and an NVN2 vertex or pixel code area (no code header) that starts
    with an SPH of that stage's type (1 vertex, 2 pixel) and version (3, 4), as the control section's stage byte says (+0x56: 0 vertex, 1 pixel). Where the layout does not
    pin the code area down (exact False), the right length is not enough: NVN's code area must start with its code header (a headerless compute area has none), and NVN2
    compute, task and mesh code has no SPH that names its stage, so it is taken only where the layout is exact"""
    st = glslc_stage(ctl, code) if CTL_MAGIC not in code else None
    if not st or check(None, st, ctl, code) or st == 'cs' and not all(compute_facts(ctl)['local']): return None
    if nvn2_ctl(ctl) and st in ('vs', 'ps'):
        w = struct.unpack_from('<I', code)[0] if len(code) >= 0x80 else 0
        if w & 0x1f != 1 + (st == 'ps') or w >> 5 & 0x1f not in (3, 4) or ctl[0x56] != (st == 'ps'): return None
    if exact: return st
    if not nvn2_ctl(ctl): return st if code[:4] in (GFX_MAGIC, CS_MAGIC) else None
    return st if st in ('vs', 'ps') else None

def gen_loose(d, label, known, state):
    """Control sections no reader took (known: their key bytes), each paired with its code area by the layout around it → [(where, stage, control, code)]:
    · a record (Retro Studios' SNVN records, Metroid Prime 4: Beyond's NVN2 ones): two or more control sections back to back, after the code areas of the same stages back to
      back, so the code areas start their lengths' sum before the first control section. The sums pin each code area down, so a record is taken when every stage checks and
      one of them (or, for a lone section, the whole buffer: a decoded stream holding one record) passes the stricter test too (gen_stage). Its stages are one program when
      none repeats (var_pairs)
    · each other control section with its code area right after it (at its own length, or at the next 16 or 256 bytes) or right before it (ending there, or starting at the
      16 or 256 bytes before): the side that pairs more of the buffer's control sections is taken for all of them, so alternating code areas and control sections of equal
      lengths are not read half one way and half the other. On a tie a control section both sides pair is left out: its code area could be either
    A control section neither pairs is counted (state.lost): its program is left out, and a fallback file is then not counted as read"""
    ctls = {}
    for m in re.finditer(re.escape(CTL_MAGIC), d):
        c = m.start()
        if (info := gen_ctl(d, c)) and key_ctl(d[c:c + info[0]]) not in known: ctls[c] = info
    runs, run = [], []
    for c in sorted(ctls):
        if run and c not in (run[-1] + ctls[run[-1]][0], (run[-1] + ctls[run[-1]][0] + 15) & ~15): runs.append(run); run = []
        run.append(c)
    runs += [run] if run else []
    out, rest = [], []
    for run in runs:
        k = base = run[0] - sum(ctls[c][1] for c in run)
        whole = base == 0 and run[-1] + ctls[run[-1]][0] == len(d)
        progs = []
        for c in run:
            if k < 0: break
            progs.append((bytes(d[c:c + ctls[c][0]]), bytes(d[k:k + ctls[c][1]]))); k += ctls[c][1]
        sts = [gen_stage(ctl, code, True) for ctl, code in progs] if len(progs) == len(run) and (len(run) > 1 or whole) else [None]
        if all(sts) and (whole or any(gen_stage(ctl, code, False) for ctl, code in progs)):
            where = f'{label}#FOUND@{run[0]:#x}' + ('#var' if len(set(sts)) == len(sts) > 1 else '')
            out += [(where, st, ctl, code) for st, (ctl, code) in zip(sts, progs)]
        else: rest += run
    sides = []
    for after in (True, False):
        side = {}
        for c in rest:
            own, n = ctls[c]
            for k in ((c + own, (c + own + 15) & ~15, (c + own + 255) & ~255) if after else (c - n, (c - n) & ~15, (c - n) & ~255)):
                if 0 <= k and k + n <= len(d) and (after or k + n <= c) and (st := gen_stage(ctl := bytes(d[c:c + own]), code := bytes(d[k:k + n]), False)):
                    side[c] = (st, ctl, code); break
        sides.append(side)
    after, before = sides
    if len(after) != len(before): pick = max(sides, key=len)
    else: pick = {c: v for s, o in ((after, before), (before, after)) for c, v in s.items() if c not in o}
    out += [(f'{label}#FOUND@{c:#x}', *pick[c]) for c in sorted(pick)]
    state.lost += len(rest) - len(pick)
    return out

def gen_sign(p):
    """Whether a stream's first bytes (GEN_SNIFF of them) show a sign of programs, so that it is decoded whole: a control section or another marker a reader goes by
    (may_hold_shaders), a container scan_blob opens, another stream, or a code area at its start: NVN's header, or an SPH (NVN2 code areas have no header; Metroid Prime 4:
    Beyond's records start with a pixel or vertex shader's: type 2 or 1, version 4, shader type 5 or 1). A record's control sections follow its code areas, and a program
    larger than the sniff shows only its code at first"""
    if CTL_MAGIC in p or may_hold_shaders(p) or p[:4] in GEN_HEADS or p[:8] in (PACX4, SUMO_MUX) or p[:4] in (GFX_MAGIC, CS_MAGIC) or any(r.match(p) for r in GEN_STREAMS): return True
    if len(p) < 4: return False
    w = struct.unpack_from('<I', p)[0]; t, s = w & 0x1f, w >> 10 & 0xf
    return t in (1, 2) and w >> 5 & 0x1f in (3, 4) and 1 <= s <= 5 and (t == 2) == (s == 5)

def gen_decode(mv, limit):
    """The stream mv starts with (a zstd or LZ4 frame, a zlib or gzip stream) decoded up to limit bytes → (the output, the stream's length), or (its first limit bytes, None)
    when it holds more or mv ends first; None when it is no such stream (its first bytes matched by chance); why, when it is one this process cannot decode (a zstd frame
    naming a dictionary ZDICTS does not have, an LZ4 frame without lz4.block), or one whose first 0x80 or more bytes show programs (gen_sign) and that then fails (a bad
    check value, a cut end): a part not finished. Fed in growing pieces, so a chance match costs a few KB"""
    try:
        if mv[:4] == LZ4_FRAME_MAGIC:
            try: import lz4.block   # noqa: F401 (lz4_frame's)
            except ImportError: return 'an LZ4 frame, and this Python has no lz4.block'
            return lz4_frame(mv, limit)
        zs = mv[:4] == ZSTD_MAGIC
        if zs:
            zstd, did = zstd_mod(), zs_dict_id(mv[:32])
            if did and did not in ZDICTS: return f'a zstd frame naming dictionary {did}, which the RomFS does not hold (zs_dicts)' if zs_frame_ok(mv[:32]) else None
            if did and did not in _ZD: _ZD[did] = zstd.ZstdDict(ZDICTS[did])
        new = (lambda: zstd.ZstdDecompressor(zstd_dict=_ZD[did]) if did else zstd.ZstdDecompressor()) if zs else lambda: zlib.decompressobj(31 if mv[0] == 0x1f else 15)
    except Exception: return None   # an LZ4 frame that does not decode, no zstd module: no stream this finder reads here
    out = bytearray()
    try: return gen_feed(new(), zs, mv, limit, 0x4000, out)
    except Exception as e:   # ZstdError, zlib.error: no stream this finder reads here, unless it showed programs
        if len(out) < 0x80 and mv[0] != 0x78:   # the failing call's output is lost: a zstd or gzip stream fed again a byte at a time keeps all but its last byte's (a zlib header is too common by chance)
            out = bytearray()
            try: gen_feed(new(), zs, mv[:0x8000], GEN_SNIFF, 1, out)
            except Exception: pass
        return f'a stream that shows programs and stops decoding ({type(e).__name__}: {e})' if len(out) >= 0x80 and gen_sign(bytes(out[:GEN_SNIFF])) else None

def gen_feed(z, zs, mv, limit, step, out):
    """gen_decode's loop: mv fed to the decompressor z (zstd when zs) in pieces of step bytes (doubling up to 1 MiB unless 1), its output into out → as gen_decode"""
    o = 0
    while not z.eof:
        if zs and not z.needs_input: piece = b''   # output it holds back for max_length
        elif not zs and z.unconsumed_tail: piece = z.unconsumed_tail
        elif o >= len(mv): return bytes(out), None
        else: piece = mv[o:o + step]; o += len(piece); step = min(step * 2, 1 << 20) if step > 1 else 1
        out += z.decompress(piece, max_length=limit + 1 - len(out)) if zs else z.decompress(piece, limit + 1 - len(out))
        if len(out) > limit: return bytes(out[:limit]), None
    return bytes(out), o - len(z.unused_data)

def gen_streams(d, label, state, depth):
    """The programs in d's streams (GEN_STREAMS): each sniffed (GEN_SNIFF bytes), decoded whole when it shows a sign of programs (gen_sign), and searched as a buffer of its
    own (gen_buffer), against the file's budget (state.left): every decode is charged, and a stream is decoded whole only within what is left of it. A candidate inside a
    stream already decoded is skipped"""
    out, past, mv = [], 0, memoryview(d)
    over = f'its streams decode to more than {GEN_SPACE} times the file'
    for i in heapq.merge(*(map(re.Match.start, r.finditer(d)) for r in GEN_STREAMS)):
        if i < past: continue
        r = gen_decode(mv[i:], GEN_SNIFF)
        if r is None: continue
        if isinstance(r, str): state.short.append(f'{label}@{i:#x}: {r}'); continue
        p, n = r; state.left -= len(p)
        if state.left < 0: state.short.append(f'{label}: {over}'); break
        if n is not None: past = i + n
        sign = state.whole or gen_sign(p)
        if sign and n is None:
            cap = min(GEN_STREAM, state.left)
            r = gen_decode(mv[i:], cap)
            if isinstance(r, tuple): state.left -= len(r[0])
            if not isinstance(r, tuple) or r[1] is None:
                state.short.append(f'{label}@{i:#x}: ' + (r if isinstance(r, str) else 'a stream that stops decoding' if r is None else 'a stream that ends before its end' if len(r[0]) < cap
                                                         else f'a stream that decodes to more than {GEN_STREAM >> 20} MiB' if cap == GEN_STREAM else over))
                if state.left <= 0: break
                continue
            p, n = r; past = i + n
        if sign and p: out += gen_buffer(p, f'{label}@{i:#x}', state, depth + 1)
    return out

def gen_buffer(d, label, state, depth, readers=True, loose=True, known=()):
    """The programs the generic finder finds in d: the readers that go by a magic anywhere (scan_blob, whole GLSLC outputs) when readers, then the control sections
    they did not take (gen_loose) when loose, then d's streams (gen_streams). A reader that stops inside it is a part not finished (state.short); what it found stays"""
    if depth > GEN_NEST: state.short.append(f'{label}: streams nested more than {GEN_NEST} deep'); return []
    out = []
    if readers:
        try:
            scan_blob(d, label, out)
            if not out and b'\x91\x68\x86\x19' in d: out += glslc_shaders(d, label, need=False)
        except DecoderServiceError: raise
        except (Exception, SystemExit) as e: state.short.append(unreadable_why(e, label))   # a reader's red line, or what it raised on bytes it does not know
    if loose: out += gen_loose(d, label, set(known) | {key_ctl(c) for _, _, c, _ in out}, state)
    return out + gen_streams(d, label, state, depth)

def generic_programs(d, label, readers=True, loose=True, known=(), whole=False):
    """The generic finder over one file's bytes (or a part a reader gives it) → (programs, why it did not finish or None). A program of the other NVN generation than the
    game's SDK (DM_SPLIT_NVN, set by split from the ExeFS sdk module) is left out: Metroid Prime 4: Beyond's MaterialArchive.arc holds each of its 1,740 programs twice, as
    NVN2 and as the Switch 1's NVN, and the game, built for the Switch 2, asks only for the first; translating both would double what Prepare builds"""
    state = GenState(len(d), whole)
    progs = gen_buffer(d, label, state, 0, readers, loose, known)
    gen = os.environ.get('DM_SPLIT_NVN')
    if gen in ('1', '2'):
        keep = [p for p in progs if nvn2_ctl(p[2]) == (gen == '2')]
        if len(keep) < len(progs): print(f'{label}: the generic program finder left out {len(progs) - len(keep)} NVN{"" if gen == "2" else "2"} program stage(s): the game is built for NVN{"2" if gen == "2" else ""}', flush=True)
        progs = keep
    ok = []
    for p in progs:
        if why := gen_why(*p[1:]): print(f'[RED] {p[0]}: {why}; left out', flush=True); state.short.append(f'{p[0]}: {why}')
        else: ok.append(p)
    progs = ok
    if state.lost: state.short.append(f'{label}: {state.lost} control section(s) with no code area the layout gives')
    short = '; '.join(state.short[:3]) + (f' (and {len(state.short) - 3} more)' if len(state.short) > 3 else '')
    return progs, short or None

def gen_why(st, ctl, code):
    """Why a program the generic finder found (by a reader inside a stream, by its layout, in a Retro part) would stop the split or a later step, or None: a record that
    would not read back (record_problem), a compute shader's thread group of 0 (split_tables), or a graphics, task or mesh code area shorter than 0x80 bytes (NVN's code
    header and SPH, NVN2's SPH: ps_inputs and mesh_facts read them)"""
    if why := record_problem(ctl, code): return why
    if st == 'cs': return None if len(ctl) >= (0x68 if nvn2_ctl(ctl) else 0x758) and all(compute_facts(ctl)['local']) else 'its thread group is 0'
    return None if len(code) >= 0x80 else 'its code area is shorter than its program header'

def gen_add(found, progs):
    """The generic finder's programs added to a scan's (a Shaders or a list), every one, so var_pairs sees each stage of each variation. A copy of a key found with other
    control or code bytes (the finder may take more of an NVN control section than a reader: the data GLSLC puts after it) is left out: the copy found first stands"""
    have = {k: v[4][0] for k, v in found.uniq.items()} if isinstance(found, Shaders) else {skey(c, k): shader_sig(c, k) for _, _, c, k in found}
    for p in progs:
        k, sig = skey(p[2], p[3]), shader_sig(p[2], p[3])
        if have.setdefault(k, sig) != sig: print(f'[RED] {p[0]}: key {k} was found before with other control or code bytes; this copy is left out', flush=True)
        else: found.append(p)
    return found

def gen_more(found, d, label, readers=False, loose=True):
    """What the generic finder adds to a scan of d that its readers made (scan_buffer, main): a part it did not finish is a red line, and the scan still counts, as before (no reader read it then either)"""
    known = {key_ctl(v[2]) for v in found.uniq.values()} if isinstance(found, Shaders) else {key_ctl(c) for _, _, c, _ in found}
    try: progs, short = generic_programs(d, label, readers, loose, known)
    except DecoderServiceError: raise
    except Exception as e: progs, short = [], f'{type(e).__name__}: {e}'   # the readers' result stands, as without the finder
    if short: print(f'[RED] {label}: the generic program finder did not finish: {short}', flush=True)
    return gen_add(found, progs)

def generic_part(d, label):
    """A part a reader recognises as programs but cannot parse (snvn_shaders), read by the generic finder on a provisional profile → its programs ([] otherwise, as before).
    A part the finder could not finish stops the reader (red), so the whole file falls back to the finder and is counted unread if that fails too"""
    if not GENERIC: return []
    progs, short = generic_programs(d, label, whole=True)
    if short and label.startswith('main'): print(f'[RED] {label}: the generic program finder did not finish: {short}', flush=True)   # main has no file to fall back from: what was found stands (gen_more)
    elif short: red(f'{label}: the generic program finder did not finish: {short}')
    return progs

def generic_file(path, rel):
    """scan_file's fallback on a provisional profile: a whole file whose reader stopped, read by the generic finder instead, mapped (Metroid Prime 4's packs reach 3.9 GB)
    → (programs, why it did not finish or None)"""
    if not os.path.getsize(path): return [], None
    from romfs import mapped_bytes
    with open(path, 'rb') as f, mapped_bytes(f) as d:
        try: return generic_programs(d, '/' + rel, whole=True)
        except DecoderServiceError: raise
        except (Exception, SystemExit) as e: why = unreadable_why(e, rel)   # here, so the traceback's views of the map are gone before it closes
    return [], why

def sdk_nvn(mainnso):
    """'2' when the ExeFS's sdk module is built for the Switch 2 (its 'spec: Ounce' marker, as loader.c dm_sdk_ounce and profile_guess.py read it), '1' when not, '' without one"""
    try: return '2' if b'spec: Ounce' in nso_image(os.path.join(os.path.dirname(os.path.abspath(mainnso)), 'sdk')) else '1'
    except (OSError, ValueError, ImportError): return ''   # ImportError: a compressed segment and no lz4 module

def group(label):
    """source group (second half of the package file name)"""
    if label.startswith('main'): return 'main'
    for k, g in GROUPS:   # the profile's shader_groups, first match wins
        if k in label: return g
    return 'other'

def ps_inputs(code):
    """Generic attributes a pixel shader reads: SPH words 6–13 are the input map, 8 bits for each of the 32 attributes (the SPH's ImapTypes), non-zero = read; the translated MSL inputs are exactly user(locn<attribute>).
    The SPH follows NVN's 0x30-byte code header; NVN2 code has no header, so its SPH starts the code area (as mesh_facts reads its pixel shaders' input map from byte 0x18)"""
    sph = 0x30 if code[:4] == GFX_MAGIC else 0
    return {i for i in range(32) if struct.unpack_from('<I', code, sph + 4 * (6 + (i >> 2)))[0] >> ((i & 3) * 8) & 0xff}

def pixel_input_cover(shaders):
    """{pixel key: code} → a deterministic greedy cover of their generic inputs; ties take the smaller key."""
    ins = {k: ps_inputs(code) for k, code in shaders.items()}
    left, cover = set().union(*ins.values()) if ins else set(), []
    while left:
        k = min(ins, key=lambda k: (-len(ins[k] & left), k)); cover.append(k); left -= ins[k]
    return cover

SINGLE_STAGE = ('#CGSB', '#FOUND@', '#NNDX', '#GLSLC@', '#VIPER', '#UE', '#MTSPK@', '#MGFX@', '#NLG', '#PGSO', '#RAW@', '#TFXO@', '#NEEDLE@', '#SNOWDROP@', '#PHYRE@', '#SUMO@', '#NVNSH@', '#RDHS4@', '#RDHS5@', '#SDC@')   # sources whose every shader is a program of one stage: GLSLC outputs, Unreal's shader records, MT Framework's shader package (BNSH variations, Unity programs, MSHD and SDF pair theirs);
# Unreal Engine 3's shader caches (ue3_shaders, '#UE3@'); MonoGame's effects, whose passes may name no vertex shader and keep the one bound (Celeste: 10 of its 13 effects draw through SpriteBatch's vertex shader, which is in main); Next Level Games'
# archives (Luigi's Mansion 3 makes 5,317 programs of one stage each at boot); PlatinumGames' shader objects (Bayonetta 3: one stage each, pg_shader); control sections loose in main
# (Advance Wars 1+2: Re-Boot Camp's Bink shaders, raw_shaders), which no file pairs; YEBIS's effect file (tfxo_shaders); and Sumo's Ninty_NX descriptors and NVNsh records, one stage
# each (Team Sonic Racing: 2,116 vertex and 2,399 pixel programs, sumo_shaders); the generic finder's lone control sections ('#FOUND@', gen_loose: a record of
# several stages is '#var'); and Level-5's NNDXDHSC objects, one stage each (nndx_shader)
def separable_pairs(keys):
    """Single-stage programs (13 Sentinels: each GLSLC output becomes a program with one stage, and BindProgram's stage bits combine vertex and pixel programs per draw; Unreal combines its shaders per draw
    from the pipeline state) have their real pairs only at draw time. vs_pad uses only the union of the locations the paired pixel shaders read, so every single-stage vertex shader is paired with
    a "cover": the fewest pixel shaders whose read locations together equal those of all pixel shaders (greedy, ties go to the smaller key); padded that way, a vertex shader links with any pixel shader.
    All pairs would be 376 × 375 rows; the cover needs a few rows × 376. No single-stage vertex shader, no cover"""
    single = [v for v in keys if keys[v][1] == 'vs' and any(s in keys[v][0] for s in SINGLE_STAGE) and '#var' not in keys[v][0]]   # '#var': a GLSLC output of several stages (glslc_program)
    if not single: return set(), []
    cover = pixel_input_cover({k: v[3] for k, v in keys.items() if v[1] == 'ps'})
    return {(v, p) for v in single for p in cover}, cover

SMASH_ARC = struct.pack('<Q', 0xABCDEF9876543210)   # smash_arc.MAGIC (scan_file reads only the first bytes, without importing the reader)
BND2 = b'bnd2'
DRP = struct.pack('<I', 0x7F0E5359)   # drp.MAGIC, Crc32("DRPF") (scan_file reads only the first bytes, without importing the reader)

def bnd2_resources(d, label):
    """Criterion Bundle 2 resources → [(resource ID, type, block, data)]. Burnout Paradise Remastered's v2 uses three block slots and 0x40-byte entries;
    Hot Pursuit Remastered's v3 uses four slots and 0x50-byte entries. The header stores one data offset per slot, followed by flags (bit 0: zlib).
    Each entry stores an ID and import hash, then three arrays of u32 (unpacked size, stored size, block-relative offset), the import offset and the type."""
    ver, _, _, cnt, eoff = field(d, '<5I', 4, f'{label}: bnd2 header')
    slots, stride = (3, 0x40) if ver == 2 else (4, 0x50)
    table_end = eoff + cnt * stride
    if ver not in (2, 3) or eoff < 0x30 or table_end > len(d): red(f'{label}: bnd2 version {ver} with {cnt} entries at {eoff:#x} is not a layout this reader knows')
    *datoff, flags = field(d, f'<{slots + 1}I', 0x18, f'{label}: bnd2 header')
    fields = struct.Struct(f'<{slots}I')
    out = []
    for i in range(cnt):
        e = eoff + i * stride
        rid, = struct.unpack_from('<Q', d, e); typ, = struct.unpack_from('<I', d, e + 0x14 + 12 * slots)
        unpacked = fields.unpack_from(d, e + 0x10)
        sizes = fields.unpack_from(d, e + 0x10 + fields.size); offs = fields.unpack_from(d, e + 0x10 + 2 * fields.size)
        for k in range(slots):
            n = sizes[k] & 0x0FFFFFFF; expected = unpacked[k] & 0x0FFFFFFF
            where = f'{label}: bnd2 resource {rid:016x} block {k}'
            if not n:
                if expected: red(f'{where}: declares {expected} bytes and has none stored')
                continue
            start = datoff[k] + offs[k]
            if start < table_end: red(f'{where}: its data at {start:#x} starts inside the resource table')
            raw = span(d, start, n, where)
            if flags & 1:
                dec = zlib.decompressobj()
                try: raw = dec.decompress(raw, expected + 1)
                except zlib.error as e: red(f'{where}: damaged zlib stream ({e})')
                if not dec.eof or len(raw) != expected: red(f'{where}: incomplete zlib stream or decompressed size differs from declared size {expected}')
            elif len(raw) != expected: red(f'{where}: stored size differs from declared size {expected}')
            out.append((rid, typ, k, raw))
    return out

def bnd2_shaders(d, label):
    """GLSLC outputs in the resources of a Criterion Bundle 2 (bnd2_resources), each resource block scanned with glslc_shaders. Bundles without shaders (tracks, vehicles, UI) cost one
    inflate of each resource; the outputs' magic decides, not the resource type, whose numbering is per game"""
    found = []
    for rid, typ, k, r in bnd2_resources(d, label):
        if b'\x91\x68\x86\x19' in r: found += glslc_shaders(r, f'{label}/{rid:016x}.{typ:x}.{k}', need=False)
    return found

HEAPS_CACHE = 'shaders.cache.nx'

def heaps_pak_files(f):
    """The files of a Heaps PAK archive, open at +0 → [(path, offset in the archive, size)], or None when it is not one (other engines' .pak files share the magic's first bytes).
    'PAK', a version byte, i32 header size (it counts these bytes, and the file data starts there), i32 data size; version 1 then holds a 64-character hash. The root entry follows, then 'DATA'.
    An entry: u8 name length, name, u8 flags; a folder (bit 0) has i32 child count and its children, a file has its position in the data (f64 with bit 1, else i32), i32 size, i32 checksum"""
    head = f.read(12)
    if len(head) < 12 or head[:3] != b'PAK' or head[3] > 1: return None
    size, dsize = struct.unpack_from('<ii', head, 4)
    if not 12 < size <= 1 << 28 or dsize < 0: return None
    h = f.read(size - 12); out = []
    def entry(p, path):
        n = h[p]; name = h[p + 1:p + 1 + n].decode('utf-8'); fl = h[p + 1 + n]; p += n + 2
        path = f'{path}/{name}' if name else path
        if fl & 1:
            cnt, = struct.unpack_from('<i', h, p); p += 4
            for _ in range(cnt): p = entry(p, path)
            return p
        pos = struct.unpack_from('<d', h, p)[0] if fl & 2 else struct.unpack_from('<i', h, p)[0]; p += 8 if fl & 2 else 4
        n, _ = struct.unpack_from('<iI', h, p)
        out.append((path, size + int(pos), n))
        return p + 8
    try: end = entry(64 if head[3] else 0, '')
    except (IndexError, struct.error, UnicodeDecodeError, RecursionError): return None
    return out if h[end:end + 4] == b'DATA' else None

def heaps_shaders(d, label):
    """Heaps' hxsl.CacheFile for the Switch (Dead Cells' shaders.cache.nx): a table of programs, then each stage's GLSL; a GLSL that was compiled ends with a comment holding the base64 of its
    GLSLC output, //BIN=<base64>#. Dead Cells: 1,222 of its 1,271 sources have one, the others are vertex shaders the outputs already hold, since an output is the whole program"""
    found = []
    for m in re.finditer(rb'//BIN=([A-Za-z0-9+/]+={0,2})#', d):
        found += glslc_shaders(base64.b64decode(m[1]), f'{label}@{m.start():#x}', need=False)
    if not found: red(f'{label}: no GLSLC output in //BIN= comments')
    return found

# Alchemy's igArchive (iga_entries, iga_member, iga_shaders), first met on Crash Team Racing Nitro-Fueled
IGA = b'IGA\x1a'
IGA_BLOCK = 0x8000

def iga_entries(f):
    """The files of an Alchemy igArchive version 13 (Vicarious Visions, Crash Team Racing Nitro-Fueled: 401 .pak files, 9.6 GB), open at +0 → (sector size, [(name, offset, length, blocks)]).
    Header: 'IGA\x1a', u32 version, u32 table size, u32 file count, u32 sector size (0x800), two hash search words, u32 counts of the large, medium and small block tables,
    u64 name table offset, u32 name table size, u32 flags. Then a u32 hash per file, a 16-byte record per file {u32 offset, u32 ordinal, u32 length, u32 mode}, the large (u32),
    medium (u16) and small (u8) block tables, and at the name table offset a u32 offset per file to its two names (the build path, then the path in the archive).
    mode 0xFFFFFFFF: the file is stored as it is (blocks None). Else its top 4 bits name the compression (2 = LZMA, the only one this game has) and the rest is the index of the
    file's first entry in a block table: the small one for a file of at most 0x7F sectors, the medium one up to 0x7FFF sectors, else the large one (none in this game: read by the
    same rule, not checked on a file). A file has one entry per 0x8000 bytes: the top bit says the block is compressed, the other bits are its sector from the file's offset.
    Checked on all 74,311 files of the game's 401 archives: every block decodes to its length"""
    h = f.read(0x38)
    if len(h) < 0x38 or h[:4] != IGA: return None
    ver, _, nf, sector, _, _, nl, nm, ns = struct.unpack_from('<9I', h, 4)
    noff, nsz = struct.unpack_from('<QI', h, 0x28)
    if ver != 13: red(f'igArchive version {ver}: only 13 is known')
    if not sector or nf > 1 << 24 or max(nl, nm, ns) > 1 << 26 or nsz > 1 << 28: red('igArchive: a header count out of range')
    base = 0x38 + 4 * nf; tl = base + 16 * nf; tm = tl + 4 * nl; ts = tm + 2 * nm
    f.seek(0); t = f.read(ts + ns); f.seek(noff); names = f.read(nsz)
    if len(t) < ts + ns or len(names) < 4 * nf: red('igArchive: its tables end past the file')
    tabs = ((ts, 1, ns), (tm, 2, nm), (tl, 4, nl)); out = []
    for i in range(nf):
        off, _, length, mode = struct.unpack_from('<4I', t, base + 16 * i)
        a = struct.unpack_from('<I', names, 4 * i)[0]; a = names.find(b'\0', a) + 1; b = names.find(b'\0', a)
        if a <= 0 or b < 0: red(f'igArchive: file {i} has no name')
        name = names[a:b].decode('utf-8', 'replace')
        if mode == 0xFFFFFFFF: out.append((name, off, length, None)); continue
        if mode >> 28 != 2: red(f'igArchive: {name}: compression {mode >> 28} is not known (2, LZMA, is)')
        n = -(-length // IGA_BLOCK); at, w, cnt = tabs[0 if length <= 0x7f * sector else 1 if length <= 0x7fff * sector else 2]
        first = mode & 0xfffffff
        if first + n > cnt: red(f'igArchive: {name}: its blocks end past the block table')
        vals = struct.unpack_from('<' + ' BH I'[w] * n, t, at + w * first); top = 1 << 8 * w - 1
        out.append((name, off, length, tuple((v & top - 1, bool(v & top)) for v in vals)))
    return sector, out

def iga_member(f, sector, off, length, blocks):
    """A file of an igArchive (iga_entries), decoded. A compressed block: u32 stored length, the 5 LZMA property bytes, then the raw LZMA stream of at most 0x8000 bytes"""
    if blocks is None: f.seek(off); return f.read(length)
    import lzma
    out = bytearray()
    for sec, packed in blocks:
        want = min(IGA_BLOCK, length - len(out)); f.seek(off + sec * sector)
        if not packed: out += f.read(want); continue
        h = f.read(9)
        if len(h) < 9: red('igArchive: a block ends past the file')
        n, = struct.unpack_from('<I', h); pr = h[4]
        if pr >= 9 * 5 * 5: red('igArchive: a block with LZMA properties out of range')
        flt = dict(id=lzma.FILTER_LZMA1, dict_size=max(struct.unpack_from('<I', h, 5)[0], 4096), lc=pr % 9, lp=pr // 9 % 5, pb=pr // 45)
        try: d = lzma.LZMADecompressor(lzma.FORMAT_RAW, filters=[flt]).decompress(f.read(n), max_length=want)
        except lzma.LZMAError as e: red(f'igArchive: a block does not decode ({e})')
        if len(d) != want: red(f'igArchive: a block decodes to {len(d)} bytes, not {want}')
        out += d
    if len(out) != length: red(f'igArchive: {len(out)} bytes read of a file of {length}')
    return bytes(out)

def iga_shaders(path, rel, found):
    """Whole GLSLC outputs in the files of an igArchive (Crash Team Racing Nitro-Fueled: 2,582 in the 86 shader .igz files of archives/shaders_nx.pak, one stage each; its other
    400 archives hold none). Every file is decoded and looked at, by no name"""
    with open(path, 'rb') as f:
        sector, ents = iga_entries(f)
        for name, off, length, blocks in ents:
            d = iga_member(f, sector, off, length, blocks)
            if b'\x91\x68\x86\x19' in d: found += glslc_shaders(d, f'/{rel}/{name}', need=False)

UE_TAG ={'SV': 'vs', 'SH': 'hs', 'SD': 'ds', 'SG': 'gs', 'SP': 'ps', 'SC': 'cs'}
UE_RT_TAG = {'S3': 6, 'S2': 7, 'S1': 8}   # LSLG ray generation, miss and hit group records (Stellar Blade)
# EShaderFrequency of an archive's NVN2 records: Unreal Engine 5's, or Unreal Engine 4 with mesh and amplification ahead of hull and domain (FINAL FANTASY VII REBIRTH, 4.26.1)
UE_NVN2_FREQ = {'ue5': {0: 'vs', 1: 'ms', 2: 'ts', 3: 'ps', 4: 'gs', 5: 'cs'}, 'ue4 mesh': {0: 'vs', 1: 'ms', 2: 'ts', 3: 'hs', 4: 'ds', 5: 'ps', 6: 'gs', 7: 'cs'}}
_ue_numbering = {}   # archive label -> the numberings every record so far agrees with
def ue_nvn2_freq(label, fr, st):
    """Whether a record's own stage fits the archive's numbering: one numbering has to fit every record of the archive"""
    fits = {n for n in _ue_numbering.get(label, UE_NVN2_FREQ) if UE_NVN2_FREQ[n].get(fr) == st}
    if fits: _ue_numbering[label] = fits
    return bool(fits)
def main_imports(img):   # the names main imports (its dynamic symbols)
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../tools')); import nso_syms
    return {s for s, defined, _ in nso_syms.dynsyms(img) if not defined}

def glslc_module(exefs):   # a module of the profile's that defines glslcCompile, beside main in its ExeFS (profile_guess.py build_sources); None: main's import is never bound
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../tools')); import nso_syms
    for m in GAME.words('modules', 'main'):
        p = os.path.join(exefs, m)
        if m != 'main' and os.path.exists(p) and any(s == 'glslcCompile' and defined for s, defined, _ in nso_syms.dynsyms(nso_image(p))): return m
    return None

def ue_shaders(d, label, decode=None):
    return list(ue_records(d, label, decode))

def ue_records(d, label, decode=None, *, src=None):
    for _, rec in ue_entries(label, ue_archive_rows(d, label, decode, src=src)):
        yield rec

def ue_archive_rows(d, label, decode=None, *, src=None):
    """An Unreal Engine shader code archive with every shader decoded (Octopath Traveler 0: the two .ushaderbytecode files of its pak, whose shaders are Oodle-compressed; the NSP script decodes them
    on the Mac with the game's own Oodle, uepak.py): each shader is an LSLG record holding one stage's code area and control section (uepak.lslg); the stage is the record's tag (SV vertex,
    SP pixel, SC compute), checked against the archive entry's frequency. The engine combines vertex and pixel shaders per draw, so they are paired as single-stage programs (separable_pairs).
    Unreal Engine 5.6 for the Switch 2 (Orbitals: SF_GLSL_SWITCH2 / SP_GLSL_SWITCH2) keeps NVN2 records with no LSLG in the archives, as 5.4's cooked packages do (uepak.sage_record): the stage is
    then the record's own (nvn2_stage), checked against the frequency in Unreal Engine 5's numbering, where 1 and 2 are mesh and amplification (task) instead of hull and domain"""
    tables, code = uepak.archive_layout(d, label)
    for i, at in enumerate(tables[3]):
        off, size, raw, fr = uepak.shader_entry(d, at, label, i)
        start = code + off
        if src is not None and size:
            # Only the tables use the mapping. Read payload pages through the file, one row at a time.
            if start + size > len(d): red(f'{label}: shader {i} ends early')
            src.seek(start)
            s = src.read(size)
        else:
            s = d[start:start + size]
        if len(s) != size: red(f'{label}: shader {i} ends early')
        if size != raw:
            if not decode: red(f'{label}: shader {i} is still compressed (an archive the NSP script has not decoded)')
            s = uepak.lz4_shader(s, raw, nvn2=True) or decode(s, raw)
        yield i, fr, s

def ue_entries(label, rows):
    """Keep original shader indices for precedence across interleaved IoStore groups."""
    for i, fr, s in rows:
        rec = ue_record(label, i, fr, s)
        if rec is not None: yield i, rec

def ue_record(label, i, fr, s):
    rec = uepak.lslg(s)
    if not rec:
        sage = uepak.sage_record(s)
        if not sage and fr in UE_RAY:   # Stellar Blade: a ray tracing entry of another layout stopped the whole split; the host has no ray tracing, as ue_ray_module's
            print(f'[RED] {label}: shader {i}: {UE_RAY[fr]} shader (frequency {fr}) of an unknown layout, left out', flush=True)
            return None
        if not sage: red(f'{label}: shader {i} is neither an LSLG record nor an NVN2 one (frequency {fr}, {len(s)} bytes, starts {bytes(s[:16]).hex()})')
        _, ctl, code = sage
        if ue_ray_module(f'{label}: shader {i}', fr, ctl, code): return None
        st = nvn2_stage(ctl, code)
        if not ue_nvn2_freq(label, fr, st): red(f'{label}: shader {i} is a {st} shader but has frequency {fr}')
        why = check(label, st, ctl, code)
        if why: red(f'{label}: shader {i} ({st}): {why}')
        return f'{label}#UE{i}', st, bytes(ctl), bytes(code)
    tag, ctl, code = rec; st = UE_TAG.get(tag)
    if fr in UE_RAY and UE_RT_TAG.get(tag) == fr:   # the host has no ray tracing
        print(f'[RED] {label}: shader {i}: {UE_RAY[fr]} shader (tag {tag}, frequency {fr}), left out', flush=True)
        return None
    if not st or uepak.FREQ.get(fr) != st: red(f'{label}: shader {i} has tag {tag} but frequency {fr}')
    why = check(label, st, ctl, code)
    if why: red(f'{label}: shader {i} ({st}): {why}')
    return f'{label}#UE{i}', st, ctl, code

def shared_shaders(romfs, main, files, ued, prefix, uniq, results=None):
    """Prepare's per-root archive view. Libraries override main in name order, and the last
    archive index wins within a library, even when two groups interleave in the shader table."""
    import tempfile
    from romfs import mapped_bytes
    keys, taken = uepak.Keys([main]), set()
    paths = [p for p, _ in files if p.endswith('.pak')]
    toc_paths = [p for p, _ in files if p.endswith('.utoc')]
    if paths or toc_paths: stage('checking Unreal shader archives')
    tocs = uepak.read_tocs(toc_paths, strict=True)
    sources = uepak.mounted_libraries(romfs, tocs, paths, keys, taken, strict=True)
    suppliers = set()
    for t in tocs:
        shader_chunks = t.of_type(uepak.IO_SHADER_CODE) + t.of_type(uepak.IO_SHADER_LIBRARY)
        if shader_chunks:
            suppliers.update([t.path, *t.ucas_paths()])
            if len(shader_chunks) == len(t.ids): taken.update([t.path, *t.ucas_paths()])
    if ued and (sources or not prefix) and os.path.isdir(ued):
        copies = [n for n in os.listdir(ued) if n.lower().endswith('.ushaderbytecode') and not n.startswith('._')]
        stamps = {}
        managed = os.path.isfile(os.path.join(ued, 'stamp')) or os.path.isfile(os.path.join(ued, 'sources.json'))
        if sources and copies:
            try:
                with open(os.path.join(ued, 'sources.json')) as f: stamps = json.load(f)
            except (FileNotFoundError, ValueError): pass
        for name in (sources.keys() & copies if sources or managed else copies):
            path = os.path.join(ued, name)
            if name in sources:
                stamp = stamps.get(name) if isinstance(stamps, dict) else None
                if not isinstance(stamp, dict) or not isinstance(stamp.get('groups'), list): continue
                try: current = uepak.source_digest(romfs, sources[name], stamp['groups'])
                except (TypeError, ValueError): continue
                if not current or current != stamp.get('source'): continue
                with open(path, 'rb') as f:
                    if hashlib.file_digest(f, 'sha256').hexdigest() != stamp.get('decoded'): continue
            sources[name] = (path,)
    def unlock(t):
        if t.encrypted and not t.key:
            path = t.path[:-5] + '.pak'
            if os.path.isfile(path): t.key = keys(path)
        return t

    def unreadable(error, label):
        if results is None: raise error
        restart_decoder(error)
        results.append((label, {}, set(), ('unreadable', unreadable_why(error, label))))

    rd = os.environ.get('DM_SPLIT_RESUME')
    if rd and sources:
        # Include the complete mount set: a new group-only patch can change a library
        # without touching its TOC. Virtual inputs include their enclosing package's identity.
        inputs = suppliers.union(paths, [main], (v[0] for v in sources.values() if len(v) == 1))
        digest = scan_digest([romfs, prefix, sorted(sources)], [(p,) for p in sorted(inputs)])
    for name, source in sorted(sources.items()):
        stage(f'reading {name}')
        label = f'{prefix}/ue_shaders/{name}'
        header, latest = None, {}
        def merge(job, result):
            nonlocal header
            if job == 0:
                header = result[1]
                return
            for key, (i, value) in result[1].items():
                if key not in latest or i > latest[key][0]: latest[key] = (i, value)   # noqa: B023  # called within this iteration
        cache = ScanCache(os.path.join(rd, 'shared', hashlib.sha256((romfs + '\0' + name).encode()).hexdigest()),
                          digest, restore=merge) if rd else ScanCache(None)
        def save(job, records, label=label):
            # This is last_entries' precedence with KEEP applied before the next record.
            batch = {}
            for i, (where, st, ctl, code) in ue_entries(label, records):
                key = skey(ctl, code)
                if i >= batch.get(key, (-1,))[0]: batch[key] = i, entry(where, st, ctl, code, key)
            result = (label, batch, set(), {})
            merge(job, result)
            cache.add(job, [result])   # noqa: B023  # called within this iteration
        try:
            if len(source) < 3:
                if 1 not in cache.have:
                    packed = len(source) == 2
                    with tempfile.TemporaryFile() if packed else open(source[0], 'rb') as src:
                        if packed:
                            source[0].copy_to(source[1], src, decode=oodle)
                            src.flush()
                        with mapped_bytes(src) as tables:
                            save(1, ue_archive_rows(tables, label, oodle if packed else None, src=src))
            else:
                t, i, lookup = source
                if header is None:
                    header = unlock(t).read(i, oodle)
                    cache.add(0, [(label, header, set(), {})])
                _, _, _, ents, idx, groups = uepak.io_tables(t, i, header)
                def owner(gid):
                    pair = lookup(gid)   # noqa: B023  # called within this iteration
                    return (unlock(pair[0]), pair[1]) if pair else None
                seen = set()
                for g, group in enumerate(groups):
                    first, count = group[1][:2]
                    indices = idx[first:first + count]
                    if any(s >= len(ents) or (ents[s] >> 4) & 0x3fffffff != g for s in indices):
                        red(f'{label}: invalid indices in shader group {g}')
                    seen.update(indices)
                    if g + 1 in cache.have: continue
                    records = uepak.io_group(t, g, group, ents, idx, oodle, owner)
                    try: save(g + 1, records)
                    except DecoderServiceError as e: unreadable(e, f'{label} group {g}')
                if len(seen) != len(ents): red(f'{label}: {len(ents) - len(seen)} shaders in no group')
        except DecoderServiceError as e: unreadable(e, label)
        finally:
            cache.flush()
        for key, (_, value) in sorted(latest.items(), key=lambda item: item[1][0]):
            uniq[key] = value
    return taken

def mesh_facts(key, st, ctl, code, keys, mesh_pairs):
    """The translator's layout of an NVN2 task / mesh program (dmsh_xlate job "mesh", Ryujinx StructuredIr/MeshShaderInfo.cs; after azmasm/switch2mac nx2_split.py, MIT):
    "local" the workgroup (control +0x58 threads), "mesh" [max vertices (+0x60), max primitives (+0x62), task memory bytes (+0x5a), the per-vertex planes, then -1 and the
    per-primitive values]. The planes come from the SPH's output map in attribute order (byte 0x35 bit 3 the point size, bits 4..7 position x y z w, from byte 0x36 the
    generic vectors, 4 bits each): code 132 the point size, 0..3 position, 4 + 4 g + c generic g component c. "mesh_topology" the vertices per output primitive
    (control +0x5f) when it is not 3 (triangles, the translator's default): 1 for points (Zelda: Ocarina of Time's five point meshes, one index byte per primitive;
    lines are not seen and refused). The per-primitive values are the output map of the program's second header, at control +0x64 in the code area (0: none;
    a geometry-type header, which NVK reads as a passthrough geometry stage's for per-primitive attributes; after pahorema/kartnative docs/reference/shaders-sm86.md, MIT).
    The flat inputs (pixel SPH from byte 0x18, 2 bits per component, 1 = flat) of the pixel shaders its BAHS variation draws it with (var_pairs) that the mesh does not write
    per vertex must be those values: Mario Kart World 1.8.0's 19 mesh programs agree; a difference is a red line. A task program has [0, 0, task memory bytes].
    "pair": the mesh's pixel shaders / the task's mesh programs, for the library build"""
    def warn(why):   # one program's layout not understood: a red line, and no layout (the translator then refuses it), not the end of the split
        print(f'[RED] {st} program {key}: {why}', flush=True); return {'local': [max(threads, 1), 1, 1], 'shared': 0, 'pair': pairs}
    threads, payload = struct.unpack_from('<HH', ctl, 0x58); maxv, maxp = struct.unpack_from('<HH', ctl, 0x60)
    pairs = sorted(b for a, b, t in mesh_pairs if a == key)
    if not threads: return warn('control +0x58 thread count is 0')
    if st == 'ts': return {'local': [threads, 1, 1], 'shared': 0, 'mesh': [0, 0, payload], 'pair': pairs}
    # the planes follow the output map in attribute order, one plane per output component: the point size (byte 0x35 bit 3, attribute 0x6c: Ocarina of Time's
    # point meshes store it in plane 0, before position), position and the generic vectors. Any other output-map bit (the other system values before position at
    # 0x30..0x35 bits 0..2, colours / clip distances after the generics) would be a plane whose meaning is not known and shift every one after it: none in Mario
    # Kart World 1.8.0's 19 mesh programs or Ocarina of Time's 500
    # The eight distance slots (byte 0x48, after the generics) are cull distances by the control section's mask at +0x91, codes 144 + slot (Final Fantasy VII Rebirth: 1,069
    # programs; after Swap2-Native 80d7f77, MIT); clip distances (the mask at +0x90) are not served
    if any(code[0x30:0x35]) or code[0x35] & 0x7 or any(code[0x46:0x48]) or any(code[0x49:0x50]): return warn('its SPH output map has outputs besides the point size, position, the generic vectors and the clip / cull distances, whose planes are not known')
    dist = [i for i in range(8) if code[0x48] >> i & 1]
    if any(not ctl[0x91] >> i & 1 or ctl[0x90] >> i & 1 for i in dist): return warn(f'distance slots {dist} are not all cull distances (control +0x90 {ctl[0x90]:#04x}, +0x91 {ctl[0x91]:#04x})')
    topology = ctl[0x5f]
    if topology not in (1, 3): return warn(f'control +0x5f output topology {topology} (vertices per primitive) is neither points (1) nor triangles (3)')
    planes = [132] * (code[0x35] >> 3 & 1) + [c for c in range(4) if code[0x35] >> (4 + c) & 1] + [4 + i for i in range(128) if code[0x36 + i // 8] >> (i % 8) & 1] + [144 + i for i in dist]
    layout = [maxv, maxp, payload, *planes]
    second = struct.unpack_from('<I', ctl, 0x64)[0]
    if second and len(code) < second + 0x50: return warn(f'control +0x64 {second:#x} is past its code area ({len(code):#x} bytes)')
    h = code[second:second + 0x50] if second else bytes(0x50)
    # The system values come before the generics: the primitive id (byte 0x35 bit 0, attribute 0x60) is value 133, the pixel shader's gl_PrimitiveID (Fast Fusion's 31 mesh
    # programs write it and nothing else per primitive); the layer, viewport and the rest are not known from any mesh program
    # The viewport mask (byte 0x4f bit 0, attribute 0x3a0) comes after the generics: value 134 (Final Fantasy VII Rebirth: 306 programs)
    if any(h[0x30:0x35]) or h[0x35] & 0xe or any(h[0x46:0x4f]) or h[0x4f] & 0xfe: return warn('its per-primitive header has outputs besides the primitive id, position, the generic vectors and the viewport mask')
    if topology == 1 and (dist or h[0x4f] & 1): return warn('a point mesh program with a cull distance or a viewport mask is not known')
    prim = (133,) * (h[0x35] & 1) + tuple(c for c in range(4) if h[0x35] >> (4 + c) & 1) + tuple(4 + i for i in range(128) if h[0x36 + i // 8] >> (i % 8) & 1) + (134,) * (h[0x4f] & 1)
    # PerPrimitiveEXT applies to a whole location. Flat alone does not say per primitive: per-vertex values and the defaults at unwritten locations can be flat too, and the
    # pixel shaders of one mesh may read different subsets of its outputs (Jamboree TV). So check only what each one reads at a per-primitive location
    primitive_locations = {(c - 4) // 4 for c in prim if 4 <= c < 132}
    reads = set()
    for ps in pairs:
        pcode = keys[ps][3] if ps in keys else b''
        if len(pcode) < 0x38: continue
        for loc, modes in enumerate(pcode[0x18:0x38]):   # two bits per component: 0 unused, 1 flat, 2 or 3 interpolated
            if not modes: continue
            reads.add(loc)
            if loc in primitive_locations and modes & 0xaa: print(f'[RED] mesh program {key}: pixel shader {ps} interpolates per-primitive location {loc}', flush=True)
    if prim: layout += [-1, *prim]
    # -2: generic vectors the pixel shaders read that the mesh writes neither per vertex nor per primitive, given as (0, 0, 0, 1) like a vertex shader's padded outputs
    have = {(c - 4) // 4 for c in planes + list(prim) if 4 <= c < 132}
    pad = sorted(reads - have)
    if pad: layout += [-2, *pad]
    return {'local': [threads, 1, 1], 'shared': 0, 'mesh': layout, **({'mesh_topology': topology} if topology != 3 else {}), 'pair': pairs}

def var_pairs(found):
    """(vertex key, pixel key) within the same BNSH variation; (vertex key, pixel key, 'bahs') within the same BAHS program variation (bahs_variations).
    The tables stay separate; dmsh_build.py pads against both, as the pipeline prebuild uses both. found: a list of (where, stage, control, code), or a Shaders"""
    var = collections.defaultdict(dict)
    for where, st, key in (found.seen if isinstance(found, Shaders) else ((w, s, skey(c, k)) for w, s, c, k in found)):
        g = where if '#var' in where else BAHS_VAR.get(where)
        if g: var[g][st] = key
    out = {(v['vs'], v['ps']) + (('bahs',) if '#BAHS#prog' in g else ()) for g, v in var.items() if 'vs' in v and 'ps' in v}
    out |= {(v['ms'], v['ps'], 'mesh') for v in var.values() if 'ms' in v and 'ps' in v}   # NVN2 mesh -> pixel, task -> mesh (kept out of the vertex tables: mesh_facts)
    return out | {(v['ts'], v['ms'], 'task') for v in var.values() if 'ts' in v and 'ms' in v}

def unreadable_why(e, name):
    why = str(e).removeprefix('[RED] ') if isinstance(e, SystemExit) else f'{type(e).__name__}: {e}'
    return why if why.lstrip('/').startswith(name.lstrip('/')) else f'{name}: {why}'   # most red lines name the file already

def scan_file(args, decoded=None):
    """→ (relative path, {key: …}, pairs, extra); extra = this file's Unity type trees, 'defer' (no type tree, scanned again in the second pass), or ('unreadable', why).
    A file no reader can read (a format revision the reader does not know: its red line, or the exception it raised) is left out, and the split goes on: one such
    archive used to end the whole split with nothing written (PR #282: one of Mario Strikers: Battle League's 879 Next Level Games archives). main reports them"""
    try:
        if decoded is not None:
            return PREPARE_SCAN.buffer(decoded, *args, ZSTD_MAGIC, Shaders(), {})
        return scan_file_in(args)
    except MemoryError: raise   # out of memory is no file format: left out as unreadable, the scan went on short of its shaders
    except (Exception, SystemExit) as e:   # red() is a SystemExit
        why = unreadable_why(e, args[1])
        if isinstance(e, DecoderServiceError): restart_decoder(e)
        elif GENERIC and len(args) == 2:   # a whole file (not a range of an archive's entries): the generic finder reads it instead, and it counts as read when the finder finished it
            try: progs, short = generic_file(*args)
            except (Exception, SystemExit) as g:
                if isinstance(g, DecoderServiceError): restart_decoder(g)
                progs, short = [], unreadable_why(g, args[1])
            if not short:
                print(f'[RED] {why} (read by the generic program finder instead: {len(progs)} program stage(s))', flush=True)
                found = gen_add(Shaders(), progs)
                return args[1], uniq_keys(found), var_pairs(found), ('generic', why)
            why += f'; the generic program finder did not finish it either: {short}'
        print(f'[RED] {why} (its shaders are left out)', flush=True)
        return args[1], {}, set(), ('unreadable', why)

# REDengine 3 and 4 shader caches, from nxnative (seedds/nxnative, 72977b8)
RDHS, FZLC = b'RDHS', b'FZLC'
RDHS_SWITCH2 = RDHS + struct.pack('<I', 5)
RDHS_MATERIAL = RDHS + struct.pack('<I', 10)
RDHS_STATIC = RDHS + struct.pack('<I', 8)

def rdhs_nvn2_payload(d, payload, end, where):
    code_at = payload + 0x30
    if code_at > end: red(f'{where}: truncated shader descriptor')
    nk, nc = struct.unpack_from('<II', d, payload + 8)
    entries, = struct.unpack_from('<I', d, payload + 0x2c)
    if nc < NVN2_KEY_CTL or nk < 4 or end - code_at != nk + nc + 3 * entries:
        red(f'{where}: inconsistent payload, code, control or metadata lengths')
    c = code_at + nk
    code, ctl = d[code_at:c], d[c:c + nc]
    if not nvn2_ctl(ctl) or struct.unpack_from('<I', ctl, 0x30)[0] != nc:
        red(f'{where}: invalid NVN2 control section')
    st = nvn2_stage(ctl, code)
    if not st: red(f'{where}: unrecognized NVN2 shader stage')
    if st in ('vs', 'hs', 'ds', 'gs', 'ps') and nk < 0x80: red(f'{where}: truncated NVN2 graphics header')
    if why := check(where, st, ctl, code): red(f'{where}: {why}')
    return c, st, ctl, code

def rdhs_switch2_shaders(d, label, out):
    """Version 5 keeps the same NVN2 descriptor in two different record streams. The material cache repeats its index offset in its footer and zlib-compresses each payload.
    The static cache stores payloads as they are and gives the record count in its 28-byte footer."""
    index, = field(d, '<Q', len(d) - 16, label)
    material = len(d) >= 32 and index == struct.unpack_from('<Q', d, len(d) - 32)[0]
    if material:
        if not 0 < index <= len(d) - 32: red(f'{label}: invalid material index offset {index:#x}')
        end = index
    else:
        end = len(d) - 28
        count, = field(d, '<I', end, label)
        if count > end // 20: red(f'{label}: invalid static shader count {count}')
    at = n = 0; seen = InFile(label, len(d))
    while at < end:
        where = f'{label} RDHS record at {at:#x}'; seen.now(at)
        if material:
            pos = at + 17
            if pos > end: red(f'{where}: truncated material record header')
            flag, raw, size = struct.unpack_from('<BII', d, at + 8)
            if flag != 1 or not 0 < size <= end - pos: red(f'{where}: invalid compressed record flag {flag} or length {size}')
            decoder = zlib.decompressobj()
            try: body = decoder.decompress(d[pos:pos + size], raw + 1)
            except zlib.error as e: red(f'{where}: invalid zlib stream ({e})')
            if not decoder.eof or decoder.unused_data or len(body) != raw:
                red(f'{where}: zlib stream does not match the declared lengths')
            _, st, ctl, code = rdhs_nvn2_payload(body, 0, raw, where)
        else:
            pos = at + 20
            if pos > end: red(f'{where}: truncated static record header')
            size, = struct.unpack_from('<I', d, at + 16)
            if size > end - pos: red(f'{where}: payload runs past the static footer')
            _, st, ctl, code = rdhs_nvn2_payload(d, pos, pos + size, where)
        out.append((f'{label}#RDHS5@{at:#x}', st, ctl, code)); n += 1
        at = pos + size
    if not material and n != count: red(f'{label}: read {n} static shaders, expected {count}')

def rdhs_nvn2_shaders(d, label, static, out):
    """REDengine 4's Switch 2 shader caches. Each record has a key (8 bytes for static, 16 for material), a u32 payload length, then a 0x30-byte descriptor,
    the NVN2 code and control bytes, and three-byte metadata entries. The descriptor has the two GPU lengths at +8 and the entry count at +0x2c.
    The version 10 material footer points at the index after the shaders. Version 8 static caches put metadata before the shaders and give their count in the footer."""
    if static:
        end = len(d) - 32
        count, = field(d, '<I', end + 4, label)
        if not 0 < count <= end // (0x3c + NVN2_KEY_CTL + 4): red(f'{label}: invalid static shader count {count}')
        # The static footer gives no shader start. Find the first control section with a matching record header, then walk every record to the footer.
        at = 0
        magic = CTL_MAGIC + b'\xc9\0\0\0'
        while (c := d.find(magic, at, end - NVN2_KEY_CTL + len(magic))) >= 0:
            at = c + len(magic)
            nc, nk = struct.unpack('<I16xI', d[c + 0x30:c + 0x48])
            start = c - nk - 0x3c
            if start < 0 or nc < NVN2_KEY_CTL or nk < 4: continue
            size, _, code_len, ctl_size = struct.unpack('<IQII', d[start + 8:start + 28])
            if (nk, nc) == (code_len, ctl_size) and c + nc <= start + 12 + size <= end:
                at = start
                break
        else:
            red(f'{label}: cannot find the first static shader record')
        key_size = 8
    else:
        footer = len(d) - 48
        end, = field(d, '<Q', footer + 8, label)
        if not 0 < end <= footer: red(f'{label}: invalid material index offset {end:#x}')
        at, key_size = 0, 16
    n, seen = 0, InFile(label, len(d))
    while at < end:
        where = f'{label} RDHS record at {at:#x}'; seen.now(at)
        payload = at + key_size + 4
        if payload + 0x30 > end: red(f'{where}: truncated shader descriptor')
        size, = struct.unpack('<I', d[payload - 4:payload])
        nxt = payload + size
        if nxt > end or size < 0x30:
            red(f'{where}: inconsistent payload, code, control or metadata lengths')
        c, st, ctl, code = rdhs_nvn2_payload(d, payload, nxt, where)
        out.append((f'{label}#RDHS4@{c:#x}', st, ctl, code)); n += 1
        at = nxt
    if static and n != count: red(f'{label}: read {n} static shaders, expected {count}')

def rdhs_shaders(path, label):
    """REDengine 3's shader caches (The Witcher 3: Wild Hunt — Complete Edition, shadernx.cache in content/content0, content/patch0 and each DLC's content/: 28,491 material shaders).
    From +0, records {u64 hash, u8 1, u32 raw length, u32 stored length, then one zstd frame of the stored length}; each frame is one whole GLSLC output. The records end where the index
    (material and technique names with their record hashes) begins: the 16-byte footer is {u64 index offset, 'RDHS', u32 version 3}. The records must end exactly at the index"""
    zstd = zstd_mod(); out = []
    with open(path, 'rb') as f:
        size = f.seek(0, 2); f.seek(size - 16); idx, magic, ver = struct.unpack('<Q4sI', f.read(16))
        if magic != RDHS or ver != 3 or not 0 <= idx <= size - 16: red(f'{label}: footer {magic!r} version {ver}, index {idx:#x}: not a version 3 RDHS shader cache')
        f.seek(0); d = f.read(idx)
    pos = n = 0
    while pos < idx:
        where = f'{label}: record {n} at {pos:#x}'
        if pos + 17 > idx: red(f'{where}: header runs past the index at {idx:#x}')
        flag, raw, stored = struct.unpack_from('<BII', d, pos + 8)
        start, end = pos + 17, pos + 17 + stored
        if flag != 1 or stored < 4 or end > idx or d[start:start + 4] != ZSTD_MAGIC:
            red(f'{where}: flag {flag}, stored {stored}, not a zstd frame inside the records')
        try: blob = zstd.decompress(d[start:end])
        except zstd.ZstdError as e: red(f'{where}: invalid zstd frame ({e})')
        if len(blob) != raw: red(f'{where} decompresses to {len(blob)} bytes, its header says {raw}')
        got = glslc_shaders(blob, f'{label}@{pos:#x}', need=False)
        if not got: red(f'{where} holds no whole GLSLC output')
        out += got; pos = end; n += 1
    return out

def fzlc_shaders(path, label):
    """REDengine 3's static shader cache (staticshadernx.cache in content/content0: the 619 engine shaders, lighting, post-processing and all 46 compute shaders; the DLC copies are empty 804-byte
    stubs). Header {'FZLC', u32 chunk count, u32 first chunk's offset}, then per chunk {u32 stored length, u32 raw length, u32 next chunk's offset}; each chunk is one zstd frame of at most 1 MiB.
    The GLSLC outputs run across chunk boundaries, so the chunks are joined before the outputs are read"""
    zstd = zstd_mod()
    with open(path, 'rb') as f: d = f.read()
    count, at = field(d, '<II', 4, label)
    if 12 + 12 * count > at or at > len(d): red(f'{label}: {count} chunks with data at {at:#x} in {len(d)} bytes')
    parts = []
    for i in range(count):
        stored, raw, nxt = struct.unpack_from('<3I', d, 12 + 12 * i)
        where = f'{label}: chunk {i} at {at:#x}'
        if not stored:
            if raw: red(f'{where}: {raw} decoded bytes but no stored data')
            continue
        # a chunk whose stored length equals its raw length is kept uncompressed (the DLC stubs: one 28-byte chunk, next offset 0)
        end = at + stored
        if end > len(d) or i + 1 < count and nxt != end: red(f'{where}: stored {stored}, next {nxt:#x}: inconsistent')
        p = d[at:end]
        if stored != raw:
            if not p.startswith(ZSTD_MAGIC): red(f'{where}: compressed data has no zstd frame header')
            try: p = zstd.decompress(p)
            except zstd.ZstdError as e: red(f'{where}: invalid zstd frame ({e})')
        if len(p) != raw: red(f'{where} decompresses to {len(p)} bytes, its entry says {raw}')
        parts.append(p); at = end
    return glslc_shaders(b''.join(parts), label, need=False)

def scan_file_in(args):
    path, rel = args[:2]
    # The jobs of each pak are contiguous. Release its file (including a possible
    # expanded NUP extent) before the next archive or the ordinary file scan.
    if _PAKS and (path not in _PAKS or len(args) == 2):
        close_paks()
    if len(args) > 2 and args[2][0] == 'unreadable': return rel, {}, set(), args[2]
    stem, ext = os.path.splitext(path)
    if ext in ('.data', '.patch', '.debug', '.nxpc') and os.path.exists(stem + '.dict'): return rel, {}, set(), {}   # read through its Next Level Games index (nlg_shaders)
    with open(path, 'rb') as f: head = f.read(16)
    if (ext == '.archive' and head[:8] == b'RDAR\x0c\0\0\0' or ext == '.bundle' and head[:8] == b'POTATO70' or ext == '.cache' and head[:4] in (b'CC3W', b'CS3W')
            or ext == '.w3speech' and head[:4] in (b'CPSW', b'CSPW')):
        return rel, {}, set(), {}   # REDengine's cooked assets, collision, sound and speech: its GPU programs are in the RDHS caches
    found = Shaders(); trees = {}
    if len(args) > 2 and args[2][0] == 'IDRK':   # a range of a large IDRK file (idrk_jobs)
        idrk_shaders(path, '/' + rel, found, *args[2][1:])
        return rel, uniq_keys(found), var_pairs(found), {}
    if head and ext.lower() == '.ucas' and len(args) == 2:
        # A physical partition may start with a block from any member. Keep its offsets and map its bytes.
        from romfs import mapped_bytes
        with open(path, 'rb') as f, mapped_bytes(f) as d:
            return scan_buffer(d, path, rel, head, found, trees)
    if len(args) > 2 and args[2][0] == b'ARH':   # ARH1 and ARH2 share archive jobs
        arh_shaders(path, rel, args[2][1], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if len(args) > 2 and args[2][0] == TTDAT:   # files of a TT Games DAT archive (ttdat_jobs), told by the job's tag: the archive's first bytes are its index's place, not a magic
        ttdat_shaders(path, rel, args[2][1], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if len(args) > 2 and head[:4] == MVGL and args[2][0] == MVGL:   # 'shad' entries of a 64-bit MVGL archive (mvgl_jobs)
        mvgl_shaders(path, rel, args[2][1], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] == NLG_DICT:
        nlg_shaders(path, '/' + rel, found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:8] in (IDRK, PDRK):
        idrk_shaders(path, '/' + rel, found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if len(args) > 2 and head[:8] == ONEPACK:   # a range of Trinity packs (trpfs_jobs)
        lost = trinity_shaders(path, rel, args[2], found)
        return rel, uniq_keys(found), var_pairs(found), lost or trees
    if len(args) > 2 and head[:4] == PDAT:   # a byte range of a phx archive (pdat_jobs)
        pdat_shaders(path, rel, args[2][1], args[2][2], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if len(args) > 2 and head[:4] in (ZIP, VZIP) and args[2][0] == ZIP:   # members of a zip archive (zip_jobs)
        zip_shaders(path, rel, args[2][1], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if len(args) > 2 and args[2][0] == UE_LEGACY:   # files of a legacy Unreal pak (ue_legacy_jobs)
        lost = ue_legacy_shaders(path, rel, args[2][1], found, *args[2][2:])
        return rel, uniq_keys(found), var_pairs(found), lost or trees
    if len(args) > 2 and args[2][0] == UE_IO:   # export bundles of an IoStore container beside such a pak (ue_legacy_jobs)
        lost = ue_io_shaders(path, rel, args[2][1], found, *args[2][2:])
        return rel, uniq_keys(found), var_pairs(found), lost or trees
    if len(args) > 2 and args[2][0] == FB_CAS:   # CompiledBytecode resources of a Frostbite cas file (frostbite_jobs)
        frostbite_shaders(path, rel, args[2][1], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if len(args) > 2 and head[:4] == PKZL:   # entries of a PlatinumGames PKZ (pkz_jobs)
        pkz_shaders(path, rel, args[2], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if len(args) > 2 and head[:4] == CRA:   # files of Camelot's archive (cra_jobs)
        cra_shaders(path, rel, args[2], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if len(args) > 2 and head[:4] == CPK:   # entries of a CRI CPK (cpk_jobs)
        cpk_shaders(path, rel, args[2], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if len(args) > 2 and head[:4] == KPKA:   # entries of an RE Engine PAK (kpka_jobs)
        kpka_shaders(path, rel, args[2], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if len(args) > 2 and head[:8] == SMASH_ARC:   # files of Super Smash Bros. Ultimate's data.arc (smash_arc_jobs)
        smash_arc_shaders(path, rel, args[2], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if len(args) > 2 and head[:4] == b'BDF3':   # entries of a FromSoftware dvdbnd archive (bdt_jobs)
        bdt_shaders(path, rel, args[2], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if len(args) > 2:   # a range of LINKDATA entries (linkdata_jobs)
        linkdata_shaders(path, rel, args[2], found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:12] == VFS3:   # a Level-5 VFS3 archive (vfs3_members): its shader members, each one GLSLC output whose stage is its extension's
        with open(path, 'rb') as f:
            for name, data in vfs3_members(f, rel):
                label = f'/{rel}/{name}'; shaders = glslc_shaders(data, label)
                if len(shaders) != 1 or shaders[0][1] != VFS3_STAGES[os.path.splitext(name)[1].lower()]: red(f'{label}: VFS3 shader stage mismatch')
                found.extend(shaders)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] == DRP:   # a DRPF archive (New Pokémon Snap, drp.py): each entry decrypted and decoded (its Oodle payload by the game's own decoder, oodle), then scanned as a file of its own
        from romfs import mmap
        import drp
        with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as d:
            for nm, m in drp.entries(d, '/' + rel, oodle):
                n = len(found)
                scan_blob(m, f'/{rel}#{nm}', found)
                if len(found) == n and b'\x91\x68\x86\x19' in m: found += glslc_shaders(m, f'/{rel}#{nm}', need=False)   # a .nushdb holds GLSLC outputs, as Smash's data.arc's do
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] == BND2:   # a Criterion Bundle 2 (Need for Speed: Hot Pursuit Remastered's SHADERS.BNDL): GLSLC outputs in its zlib resources (bnd2_shaders)
        found += bnd2_shaders(open(path, 'rb').read(), '/' + rel)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] == IGA:   # an Alchemy igArchive (Crash Team Racing Nitro-Fueled's .pak files): GLSLC outputs in its LZMA files (iga_shaders)
        iga_shaders(path, rel, found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:3] == b'PAK':   # a Heaps PAK archive (Dead Cells): only its shader cache is read, not its 2 GB of other files (heaps_pak_files, heaps_shaders)
        with open(path, 'rb') as f:
            members = heaps_pak_files(f)
            if members is not None:
                for nm, off, n in members:
                    if nm.endswith('/' + HEAPS_CACHE):
                        f.seek(off); found += heaps_shaders(f.read(n), f'/{rel}{nm}')
                return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] == SPKG or head[:4] == b'\0\0\1\0' and path.endswith('.gz'):   # Three Houses' loose shader packages and chunked zlib files (kt_shaders)
        kt_shaders(open(path, 'rb').read(), '/' + rel, found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] == b'BMSG' or ue3_package(head):   # an Unreal Engine 3 global shader cache or package (ue3_body, ue3_shaders)
        with open(path, 'rb') as f: d = f.read()
        found += ue3_shaders(ue3_body(d, '/' + rel) if d[:4] == UE3_TAG else d, '/' + rel)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] == RFRM:   # a Retro Studios form or pack (rfrm_shaders)
        from romfs import mmap   # mapped, not read: Metroid Prime 4's packs reach 3.9 GB and only their MTRL resources are looked at
        with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as d: found += rfrm_shaders(d, '/' + rel)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] == b'BERG':   # Snowdrop's SDF data slices: shader objects in individual compressed records
        with open(path, 'rb') as f: found += snowdrop_shaders(f.read(), '/' + rel)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] == MTARC:   # an MT Framework archive (mtarc_members): its shader package
        mtarc_shaders(open(path, 'rb').read(), '/' + rel, found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] == SCNE:   # a Bezel Engine archive (bea_members): each entry scanned as a file of its own (the shaders are BNSH in its .bfsha entries)
        for nm, m in bea_members(open(path, 'rb').read(), '/' + rel): scan_blob(m, f'/{rel}/{nm}', found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:8] == GFPAK:   # a Game Freak archive (gfpak_members): each entry scanned as a file of its own (the shaders are BNSH entries)
        for nm, m in gfpak_members(open(path, 'rb').read(), '/' + rel): scan_blob(m, f'/{rel}{nm}', found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] == b'SRYK':
        import vbf
        with open(path, 'rb') as f:
            for entry in vbf.entries(path):
                # Compiled effects and loose GPU programs; texture and sound members carry no shader programs.
                if '.fx' in entry[0] or '/shaders/' in entry[0] or entry[0].endswith(('.vs.bin', '.ps.bin', '.fs.bin')):
                    found += phyre_shaders(vbf_read(f, entry), f'/{rel}/{entry[0]}')   # zlib blocks as vbf.read reads them, and FFXII's LZ4 blocks
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] == FZLC:   # REDengine 3's static shader cache (fzlc_shaders)
        found += fzlc_shaders(path, '/' + rel)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[8:9] == b'\x01' or rel.lower().endswith('.cache'):   # the footer tells the RDHS versions from each other and from other caches
        with open(path, 'rb') as f:
            f.seek(max(0, os.path.getsize(path) - 48)); tail = f.read()
        if ext == '.cache' and tail[-8:-4] == b'HCXT': return rel, {}, set(), {}   # REDengine 3's texture cache, up to 22 GB
        material, static = tail[-8:] == RDHS_MATERIAL, tail[-16:-8] == RDHS_STATIC
        if tail[-8:] == RDHS_SWITCH2 or material or static:
            if len(tail) < (48 if material else 32): red(f'/{rel}: truncated RDHS footer')
            from romfs import mmap
            with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as d:
                if tail[-8:] == RDHS_SWITCH2: rdhs_switch2_shaders(d, '/' + rel, found)
                else: rdhs_nvn2_shaders(d, '/' + rel, static, found)
            return rel, uniq_keys(found), set(), trees
        if tail[-8:-4] == RDHS and (head[8:9] == b'\x01' or os.path.basename(rel) == 'shadernx.cache'):
            found += rdhs_shaders(path, '/' + rel)
            return rel, uniq_keys(found), var_pairs(found), trees
    # a file read whole: one of LARGE_FILE bytes or more is read by one worker at a time (LARGE_LOCK). Orbitals Deluxe Edition has a 6.4 GB IoStore container and
    # 0.1 to 0.9 GB videos; with every worker holding one, its full scan ran a 32 GB PC out of memory. Their shader markers occur in them by chance, so they are read
    large = head[:4] != ZSTD_MAGIC and LARGE_LOCK is not None and os.path.getsize(path) >= LARGE_FILE
    if large: LARGE_LOCK.acquire()
    try: return scan_whole(path, rel, head, found, trees)
    finally:
        if large: LARGE_LOCK.release()

STREAM_FILE = int(os.environ.get('DM_SPLIT_STREAM', 64 << 20))   # bytes: a plain file this large is searched for a control section in pieces before it is read whole
WHOLE_MAX = int(os.environ.get('DM_SPLIT_WHOLE', 2 << 30))   # bytes: a file this large is mapped, never read into memory
PACKED_HEADS = (b'SHN!', b'HCPS', b'xbc1', b'DRSM', b'cmp\0', b'Yaz0', b'SARC', b'NARC', b'PACx', b'MuxF', b'BND4', b'CGSB', b'DCX\0', b'NNDX', b'MSHD', b'NDSR', b'NDVE', b'ROUL', b'BAHS',
                b'VIPR', b'DAT\0', b'Unit', b'XNBn', b'.tfx')   # first bytes of the files scan_buffer opens by their format: packed members, or a reader that must say what is wrong

def plain_head(path, head):
    """Whether no reader opens the file by its first bytes: a program in it then lies there as it is, with its control section"""
    return not (head[:4] in PACKED_HEADS or head[:3] in (b'XNB', b'\x1f\x8b\x08') or head[4:8] in (ZSTD_MAGIC, LZ4_FRAME_MAGIC) or path.endswith('.gz')
                or 17 <= int.from_bytes(head[8:12], 'big') <= 22)   # the last: a Unity serialized file (unityfs.is_serialized)

def holds_control(path, rel):
    """Whether a file holds a control section: its magic, then its version (0xc9 in NVN2, 1 in NVN; any below 0x100 is taken, as the magic alone occurs by chance in some GB of
    textures). Read in pieces: The Witcher 3's 22 GB texture.cache and 19 GB buffers.bundle were read whole and ended the phone's split with MemoryError"""
    keep, pos, at = b'', 0, InFile('/' + rel, os.path.getsize(path))
    with open(path, 'rb') as f:
        while b := f.read(8 << 20):
            d = keep + b; i = d.find(CTL_MAGIC)
            while 0 <= i <= len(d) - 8:
                if struct.unpack_from('<I', d, i + 4)[0] < 0x100: return True
                i = d.find(CTL_MAGIC, i + 4)
            keep = d[-7:]; pos += len(b); at.now(pos)
    return False

def whole_bytes(path):
    """A file's bytes: read, or mapped when it is WHOLE_MAX or larger or memory does not take it (a compressed .nup file then goes through a temporary file)"""
    from romfs import mapped_bytes
    with open(path, 'rb') as f:
        if os.path.getsize(path) < WHOLE_MAX:
            try: return f.read()
            except MemoryError: pass
        return mapped_bytes(f)

def scan_whole(path, rel, head, found, trees):   # scan_file_in for a file no archive reader took: read whole, decoded by its first bytes, then scanned
    if head and path.lower().endswith('.pak') and head[:4] != ZSTD_MAGIC:
        from romfs import mapped_bytes
        with open(path, 'rb') as f, mapped_bytes(f) as d:
            return scan_buffer(d, path, rel, head, found, trees)
    if not GENERIC and head[:4] != ZSTD_MAGIC and os.path.getsize(path) >= STREAM_FILE and plain_head(path, head) and not holds_control(path, rel): return rel, {}, set(), {}
    if head[:4] == ZSTD_MAGIC: d = unzs(path)   # by the magic: Paper Mario: The Thousand-Year Door names its zstd files .zst (8,726, its shaders among them)
    else: d = whole_bytes(path)
    if PREPARE_SCAN is not None: return PREPARE_SCAN.buffer(d, path, rel, head, found, trees)
    return scan_buffer(d, path, rel, head, found, trees)

def scan_buffer(d, path, rel, head, found, trees):
    if d[:4] == DCX and rel.startswith('shader/'):   # 350: FromSoftware's shader archives (ELDEN RING, The Duskbloods: shader/*.shaderbnd.dcx, *.shaderbdlebnd.dcx), undcx then BND4 / CGSB
        scan_blob(undcx(d, '/' + rel), '/' + rel, found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if d[:4] == b'SHN!':
        found += shn_shaders(d, '/' + rel)
        return rel, uniq_keys(found), var_pairs(found), trees
    if d[:3] == b'\x1f\x8b\x08':   # standard gzip: Skyward Sword HD's Shaders.arc.gz wraps paired GLSLC outputs
        d = ungzip(d, '/' + rel); head = d[:16]   # later format probes inspect decoded bytes, not the gzip timestamp
    if head[4:5] == b'\x78' and path.endswith('.gz') and (z := gust_gz(d)) is not None: d = z   # Gust's chunked zlib (gust_gz)
    # Monolith also ships these containers loose, without an ARH/ARD archive
    # (Xenoblade DE). The generic prefilter below otherwise drops even HCPS.
    # DRSM model streams contain several embedded XBC1 resources.
    if d[:4] in (b'HCPS', b'xbc1', b'DRSM') or d[:8] == b'cmp\0zlib':
        scan_blob(d, '/' + rel, found)
        return rel, uniq_keys(found), var_pairs(found), trees
    if d[:4] == b'RYHP' or d[8:12] == GFX_MAGIC:
        found += phyre_shaders(d, '/' + rel)
        return rel, uniq_keys(found), var_pairs(found), trees
    if head[:4] != ZSTD_MAGIC and head[4:8] in (ZSTD_MAGIC, LZ4_FRAME_MAGIC): d = unsized(d, '/' + rel)   # HAL's .cmp containers (Kirby and the Forgotten Land: 7,201 of them, 5,121 zstd frames with 19,364 BNSH inside and 2,080 LZ4 frames). Read raw, the split found 121 shaders and the game asked for 900 it did not have ("[RED] shader ... is not in the shader map")
    if d[:4] == b'Yaz0': d = yaz0(d, '/' + rel)
    if d[:3] == b'XNB' and d[4] == 5 and d[5] & 0xC0 and len(d) > 14:   # a compressed XNB (Stardew Valley: 3,535 LZ4 files, 8 LZX): only effects (EffectReader) carry MGFX shaders, and for LZX the reader names sit in the first block, so it decides whether the rest is worth decoding
        if d[5] & 0x80:
            head_d = xnb_decompress(d, first_block=True)
            if b'EffectReader' not in head_d: return rel, {}, set(), {}
            d = head_d if len(head_d) >= struct.unpack_from('<I', d, 10)[0] else xnb_decompress(d)
        else:
            d = xnb_decompress(d)
    if d[:8] == b'UnityFS\0' or (d[8:11] == b'\0\0\0' and __import__('unityfs').is_serialized(d)):
        import unityfs
        try: pairs = unity_shaders(d, '/' + rel, found, trees if not TREES else dict(TREES))
        except unityfs.NoTree: return rel, {}, set(), 'defer'
        return rel, uniq_keys(found), var_pairs(found) | {(a, b, 'prog') for a, b in pairs}, trees
    elif not may_hold_shaders(d):
        if not GENERIC: return rel, {}, set(), {}
        gen_more(found, d, '/' + rel)   # no marker in its bytes: its streams may hold programs
    else:
        scan_blob(d, '/' + rel, found)
        # whole GLSLC outputs in a file no other reader takes (FINAL FANTASY TACTICS - The Ivalice Chronicles: its engine's technique files, resources_nx/…/shader/*.tec, 261 outputs beside
        # main's 49). Metroid Dread's MSHD files hold GLSLC outputs too, which mshd_shaders already reads; no other profile's loose files hold any
        if not found and d[:4] != b'MSHD' and b'\x91\x68\x86\x19' in d: found += glslc_shaders(d, '/' + rel, need=False)
        if GENERIC: gen_more(found, d, '/' + rel)   # the control sections and streams its readers left
    return rel, uniq_keys(found), var_pairs(found), trees

def uniq_keys(found):
    """{key: entry} of the first copy of each key (a Shaders, or a list of (where, stage, control, code))"""
    if isinstance(found, Shaders): return found.uniq
    s = Shaders(); s.extend(found); return s.uniq

def last_entries(found):   # {key: entry} of the last copy of each key, unchecked (main's and the host's saved shaders, as before)
    return {k: entry(w, s, c, code, k) for w, s, c, code in found for k in [skey(c, code)]}

def nso_image(path):   # an NSO's image (dm/tools/nso.py); nso.Error (a ValueError) on a damaged file
    import nso
    with open(path, 'rb') as f: return bytes(nso.load(f.read(), path).image)

def posix_rel(path, root):   # a file's path in the RomFS, with '/' on every system (Windows' relpath gives '\\'): the readers match these, and the map's source column records them
    r = os.path.relpath(path, root)
    return r.replace(os.sep, '/') if os.sep != '/' else r

PREPARE_SCAN = None   # scoped to the full Prepare split

def scan_batch(jobs):   # scan_file over a batch of jobs, in a pool worker
    if PREPARE_SCAN is not None: return PREPARE_SCAN.batch(jobs)
    return [scan_file(j) for j in jobs]

SPILL = int(os.environ.get('DM_SPLIT_SPILL', 32 << 20))   # bytes: a worker's pickled result larger than this comes back through a file (scan_batch_spilled)

def scan_batch_spilled(jobs, scan=None):
    """scan_batch in a pool worker, its result pickled here: ('b', bytes) when small, ('f', path) of a temporary file holding it when larger than SPILL.
    The pool sends a worker's result back through a pipe in one write; on Windows a write of a very large result (one archive's shaders, hundreds of MB)
    fails with WinError 87 (ERROR_INVALID_PARAMETER) in multiprocessing's PipeConnection, and the split stopped (Pokemon Pokopia, issue #202).
    unspill reads it back in the parent and deletes the file"""
    data = pickle.dumps([scan(j) for j in jobs] if scan else scan_batch(jobs), protocol=pickle.HIGHEST_PROTOCOL)
    if len(data) <= SPILL: return 'b', data
    import tempfile
    fd, path = tempfile.mkstemp(prefix='dm_split_', suffix='.pkl')
    try:
        with os.fdopen(fd, 'wb') as f: f.write(data)
    except BaseException:
        _remove(path); raise
    return 'f', path

def discard_spill(path):
    try: os.unlink(path)
    except FileNotFoundError: pass   # the app cache may already have evicted it
    except OSError as e: print(f'[RED] split could not remove a temporary result: {e}', flush=True)

def discard_pending(pending):
    """Release unconsumed results even when a worker finishes after the caller stops."""
    def discard(f):
        if f.cancelled() or f.exception() is not None: return
        kind, data = f.result()
        if kind == 'f': discard_spill(data)
    for f in pending:
        f.add_done_callback(discard)
        f.cancel()

def unspill(v):   # scan_batch_spilled's value → scan_batch's result; a file is deleted once read. Read with ResultUnpickler: only the types a scan result holds
    kind, x = v
    if kind == 'f':
        try:
            with open(x, 'rb') as f: return ResultUnpickler(f).load()
        finally: discard_spill(x)
    return ResultUnpickler(__import__('io').BytesIO(x)).load()


class InProcess:
    """J=1: the pool's jobs run in this process, one after the other, no worker processes (the phone's packer runs in the app's process, which must not
    fork: android/ONDEVICE.md); submit computes at once, map lazily"""
    def __init__(self, initializer, initargs): initializer(*initargs)
    def __enter__(self): return self
    def __exit__(self, *exc): pass
    def submit(self, fn, *a):
        f = cf.Future()
        try: f.set_result(fn(*a))
        except BaseException as e: f.set_exception(e)
        return f
    def map(self, fn, it): return map(fn, it)

WORKER = '''if 1:
    import json, os, sys
    sys.argv, sys.path[:] = json.loads(argv), json.loads(path)
    _env = json.loads(env)   # the parent's os.environ, which the phone's runner sets (a new interpreter's os reads the C environment)
    for _k in set(os.environ) - set(_env): del os.environ[_k]
    for _k, _v in _env.items():
        if os.environ.get(_k) != _v: os.environ[_k] = _v
'''

class Interpreters:
    """J > 1 on Android, where the app may neither fork nor start programs (android/ONDEVICE.md): J worker interpreters of this process (concurrent.interpreters, each
    with its own GIL; vk_android_build.py's Pool has the same reason), started at the first submit. The interface of the executor pooled_results uses. What a worker
    could not do (a file it could not read, a batch it failed on, workers that did not start) comes back as None for each such job, which rescue scans in this
    interpreter: the split's results never depend on what a worker interpreter lacks. A file the game's archive decoder must read is such a file"""
    def __init__(self, n, common, trees, zdicts):
        self.n, self.init, self.interps, self.threads, self.waiting, self.sent, self.stop, self.collector = n, (common, trees, zdicts), [], [], {}, 0, None, None
        self.lock, self.started, self.ended = threading.Lock(), False, False
        _pool_init(common, trees, zdicts)
    def __enter__(self): return self
    def __exit__(self, *exc): self.close()

    def start(self):
        self.started = True   # even a stop before the collector starts must release the pipe and interpreters
        try:
            from concurrent import interpreters as ci
            self.jobs, self.results, self.large, self.stop = (ci.create_queue() for _ in range(4))
            self.large.put(1)
            # rescue() can be reading a whole file while workers scan the next batch.
            _pool_init(*self.init, Token(self.large))
            env, argv, path = json.dumps(dict(os.environ)), json.dumps(sys.argv), json.dumps([os.path.dirname(os.path.abspath(__file__)), *sys.path])
            for _ in range(self.n):
                it = ci.create(); self.interps.append(it)
                it.prepare_main(argv=argv, path=path, env=env, init=pickle.dumps(self.init), jobs=self.jobs, results=self.results, large=self.large, stop=self.stop)
                it.exec(WORKER)   # one at a time: the environment is the process's
            self.threads = [threading.Thread(target=self.serve, args=(it,)) for it in self.interps]
            for t in self.threads: t.start()
            self.collector = threading.Thread(target=self.collect); self.collector.start()
        except Exception as e:
            self.close()
            self.ended = True
            print(f'[RED] split workers did not start ({type(e).__name__}: {e}): one interpreter only', flush=True)

    def serve(self, it):
        try: it.exec('import shader_split; shader_split.serve(init, jobs, results, large, stop)')
        except BaseException as e: print(f'[RED] a split worker ended: {type(e).__name__}: {e}'.rstrip(), flush=True)

    def collect(self):
        """The workers' results into their futures, and their lines printed, until every worker has ended; then None for what is left"""
        if self.threads:
            from concurrent.interpreters import QueueEmpty
            while True:
                alive = any(t.is_alive() for t in self.threads)   # (asked before the queue: what a worker put last is still taken)
                try: kind, n, v = self.results.get_nowait()
                except QueueEmpty:
                    if not alive: break
                    time.sleep(0.005); continue
                if kind == 'at':
                    if AT and time.monotonic() - PROGRESS[0] >= 2: print(f'progress: {AT[0]}/{AT[1]} {v}', flush=True); PROGRESS[0] = time.monotonic()
                    continue
                if v[2]: print(v[2], end='', flush=True)
                f, jobs = self.waiting.pop(n)
                if f.set_running_or_notify_cancel():
                    f.set_result(v[:2] if kind == 'done' else self.nothing(jobs))
                elif kind == 'done' and v[0] == 'f': discard_spill(v[1])
        with self.lock:
            for f, jobs in self.waiting.values():
                if f.set_running_or_notify_cancel(): f.set_result(self.nothing(jobs))
            self.waiting, self.ended = {}, True

    @staticmethod
    def nothing(jobs): return 'b', pickle.dumps([None] * jobs)

    def submit(self, fn, todo):
        assert fn is scan_batch_spilled
        if not self.started and not self.ended: self.start()
        f = cf.Future()
        with self.lock:
            if self.ended: f.set_result(self.nothing(len(todo))); return f
            self.waiting[self.sent] = f, len(todo)
        self.jobs.put((self.sent, pickle.dumps(todo))); self.sent += 1
        return f

    def close(self):
        if not self.started: return
        if self.threads: self.stop.put(1)
        for t in self.threads + ([self.collector] if self.collector else []):
            while t.is_alive(): t.join(0.1)
        for it in self.interps:
            try: it.close()
            except Exception as e: print(f'[RED] split worker interpreter not closed: {type(e).__name__}: {e}', flush=True)
        _pool_init(*self.init)
        self.interps, self.threads, self.collector, self.started, self.ended = [], [], None, False, False

def rescue(todo, results):
    """A batch's results (unspill), with the jobs a worker interpreter could not do (None: Interpreters) scanned here"""
    return [scan_file(job) if r is None else r for job, r in zip(todo, results)]

PROGRESS = [0.0]   # when the last progress line was printed (time.monotonic)

class Token:
    """A lock shared by the worker interpreters: a queue that holds one item while it is free"""
    def __init__(self, q): self.q = q
    def acquire(self):
        from concurrent.interpreters import QueueEmpty
        while True:
            try: self.q.get_nowait(); return
            except QueueEmpty:
                if STOPPED and STOPPED(): raise KeyboardInterrupt from None
                time.sleep(0.01)
    def release(self): self.q.put(1)

def worker_lz4():
    """python-lz4 for a worker interpreter, which cannot load its modules (they do not support sub-interpreters): lz4.block.decompress and LZ4BlockError, all the readers
    use, through ctypes from the LZ4 its library holds. A failure to set it up ends the worker, and the parent scans what it would have (Interpreters)"""
    import importlib.util, types
    at = importlib.util.find_spec('lz4').submodule_search_locations[0]
    decode = ctypes.CDLL(sorted(glob.glob(os.path.join(glob.escape(at), 'block', '_block.*')))[0]).LZ4_decompress_safe_usingDict
    decode.restype, decode.argtypes = ctypes.c_int, (ctypes.c_char_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_char_p, ctypes.c_int)
    class LZ4BlockError(Exception): pass
    def decompress(source, uncompressed_size, dict=b''):
        source, dict = bytes(source), bytes(dict)
        if max(uncompressed_size, len(source), len(dict)) > 0x7fffffff: raise OverflowError('LZ4 block larger than INT_MAX')
        if uncompressed_size < 0: raise ValueError('the size of an LZ4 block is needed')
        out = ctypes.create_string_buffer(max(1, uncompressed_size))
        n = decode(source, out, len(source), uncompressed_size, dict, len(dict))
        if n < 0: raise LZ4BlockError(f'Decompression failed: corrupt input or insufficient space in destination buffer. Error code: {-n}')
        return out.raw[:n] if n != len(out) else out.raw
    lz4, block = types.ModuleType('lz4'), types.ModuleType('lz4.block')
    block.decompress, block.LZ4BlockError, lz4.block = decompress, LZ4BlockError, block
    sys.modules['lz4'], sys.modules['lz4.block'] = lz4, block

class Lines(io.TextIOBase):
    """A worker interpreter's stdout: its lines are kept for the batch's result, its progress inside a large file (InFile) goes to the parent at once"""
    def __init__(self, results): self.results, self.text = results, []
    def writable(self): return True
    def write(self, t):
        if t.startswith('progress: 0/0 '): self.results.put(('at', -1, t[14:].strip()))
        elif t.strip() or self.text: self.text.append(t)
        return len(t)

def serve(init, jobs, results, large, stop):
    """A worker interpreter's loop: batches from jobs, (number, a pickled list of jobs) → results ('done', number, (*scan_batch_spilled's value, the lines printed)) or
    ('none', ...) for a batch that failed, until stop holds something. A file this interpreter could not read gives None, and its lines are dropped: the parent scans
    it again and says what is wrong"""
    global STOPPED, AT
    from concurrent.interpreters import QueueEmpty
    STOPPED, AT = (lambda: not stop.empty()), (0, 0)
    _pool_init(*pickle.loads(init), Token(large))
    worker_lz4()   # without it this worker ends: a reader that finds no lz4 can call its file one without shaders
    out = sys.stdout = sys.stderr = Lines(results)
    def scan(job):
        if STOPPED(): raise KeyboardInterrupt
        n = len(out.text)
        try: r = scan_file(job)
        except Exception: r = None   # (no memory, the archive decoder)
        if r is None or isinstance(r[3], tuple) and r[3][:1] in (('unreadable',), ('generic',)): del out.text[n:]; return None
        return r
    try:
        while not STOPPED():
            try: n, todo = jobs.get_nowait()
            except QueueEmpty: time.sleep(0.005); continue
            out.text = []
            try: result = 'done', n, (*scan_batch_spilled(pickle.loads(todo), scan), ''.join(out.text))
            except Exception: result = 'none', n, ('', b'', '')   # (no memory, no room for a spilled result)
            results.put(result)
    except KeyboardInterrupt: pass   # the parent stopped: it raised its own
    finally: close_paks()

def split_workers(J):
    """The worker interpreters of an Android split: J, fewer when memory is short (each holds the tools, the archive's index and the file in hand)"""
    try:
        with open('/proc/meminfo') as f: free = next(int(ln.split()[1]) >> 10 for ln in f if ln.startswith('MemAvailable'))
    except (OSError, StopIteration, ValueError): return J
    return max(1, min(J, (free - 1024) // 512))

def pool(J, common, trees, zdicts):
    """The scan's workers: J processes sharing one lock for the large files read whole (LARGE_LOCK), worker interpreters on Android, whose embedded Python has no
    multiprocessing, or this process when J is 1 (InProcess)"""
    if J > 1 and PREPARE_SCAN is None and (sys.platform == 'android' or os.environ.get('DM_SPLIT_INTERP') == '1'):
        J = split_workers(J)
        if J > 1: return Interpreters(J, common, trees, zdicts)
        J = 1
    if J <= 1 or sys.platform == 'android': return InProcess(_pool_init, (common, trees, zdicts))
    import multiprocessing
    return cf.ProcessPoolExecutor(J, initializer=_pool_init, initargs=(common, trees, zdicts, multiprocessing.Lock()))

class ScanCache:
    """The scan's finished jobs kept in a folder (DM_SPLIT_RESUME), so a split stopped part way scans only the jobs it had not finished. The phone's split runs
    for half an hour and is stopped often (thermal and battery pauses, Android ending the app, a reboot); without this, every stop started it over from 0.
    Each flush writes the results finished since the last one as <n>.pkl ({job index: scan_file's result}) to a temporary name, synced, then renamed: a file is
    there whole or not at all, and one that still does not load (a reboot before the rename reached the disk) is dropped and its jobs are scanned again. Files
    are read back with ResultUnpickler, which builds only the types a scan result holds, so a file someone else put there cannot run code. The folder's 'digest'
    names the inputs (scan_digest); another digest empties the folder first. The caller deletes the folder once the split's outputs are in place. With no folder
    (d None), nothing is kept. The cache is a help, never a reason to fail: a folder that cannot be written (full, an I/O error) gives one red line, and the
    split goes on without it"""
    EVERY = 2.0   # seconds between flushes: a kill loses the results finished since the last flush (about 2 s of scanning, plus the batches in progress); an interrupt flushes first
    CHECK_MAX = 64 << 20   # bytes: the allow-list check reads back the first flush at most this large. Metroid Prime 4's DuplicateData.pak gives a 1.3 GB result, and
                           # pickled in memory and read back it was held three times (4.6 GB, ended by Android). A larger flush goes in unchecked; a refused type then
                           # costs only a rescan (_open drops the file with a red line)

    def __init__(self, d, digest='', restore=None):
        # Shared libraries reduce saved groups as each part loads. Keep only their job numbers.
        self.restore = restore
        self.d, self.have, self.new, self.seq, self.last, self.checked = d, {}, {}, 0, time.monotonic(), False
        if not d: return
        try: self._open(d, digest)
        except OSError as e: self._off(e)
        if self.have: print(f'resuming the split: {len(self.have)} file(s) already scanned ({d})', flush=True)

    def _open(self, d, digest):
        os.makedirs(d, exist_ok=True)
        dg = os.path.join(d, 'digest')
        old = None
        if os.path.isfile(dg):
            with open(dg) as f: old = f.read().strip()
        if old != digest:
            for f in os.listdir(d): _remove(os.path.join(d, f))
            self._write('digest', digest.encode())
            return
        for f in os.listdir(d):
            stem, ext = os.path.splitext(f)
            if ext != '.pkl' or not stem.isdigit():
                if f != 'digest': _remove(os.path.join(d, f))   # a temporary file a stop left
                continue
            try:
                with open(os.path.join(d, f), 'rb') as fh: part = ResultUnpickler(fh).load()
                if not isinstance(part, dict) or not all(isinstance(k, int) for k in part): raise ValueError('not {job index: result}')
            except Refused as e:   # a class the allow-list does not know: a planted file, or a result type ResultUnpickler must learn. Said, never silent
                print(f'[RED] {os.path.join(d, f)}: {e}; the file is dropped and its files are scanned again', flush=True)
                _remove(os.path.join(d, f)); continue
            except Exception:   # cut by a reboot: its jobs are scanned again
                _remove(os.path.join(d, f)); continue
            if self.restore:
                for k, result in part.items(): self.restore(k, result)
                self.have.update(dict.fromkeys(part))
            else: share_bytes(part.values()); self.have.update(part)   # one copy of the bytes several checkpoints hold
            self.seq = max(self.seq, int(stem) + 1)

    def _off(self, e):
        print(f'[RED] the split cannot keep its results in {self.d} ({e}): it goes on, but a stop will start it over', flush=True)
        self.d, self.new = None, {}

    def _write(self, name, data):   # bytes as they are, anything else pickled straight into the file (no copy in memory) → the file's size
        tmp = os.path.join(self.d, name + '.tmp')
        with open(tmp, 'wb') as f:
            f.write(data) if isinstance(data, bytes) else pickle.dump(data, f, pickle.HIGHEST_PROTOCOL)
            f.flush(); os.fsync(f.fileno()); n = f.tell()
        os.replace(tmp, os.path.join(self.d, name))
        return n

    def add(self, first, results):   # the results of jobs first, first + 1, ...
        if not self.d: return
        for i, r in enumerate(results):
            # A decoder or file read can fail mid-split. Retry needs to run this job again.
            if not (isinstance(r[3], tuple) and r[3][0] == 'unreadable'): self.new[first + i] = r
        if time.monotonic() - self.last >= self.EVERY: self.flush()

    def flush(self):
        if self.d and self.new:
            name = os.path.join(self.d, f'{self.seq}.pkl')
            try: n = self._write(f'{self.seq}.pkl', self.new)
            except OSError as e: self._off(e); return
            if not self.checked and n <= self.CHECK_MAX:   # the first small write: a result type the allow-list refuses would make every kept file useless on reading; say which, keep nothing
                try:
                    with open(name, 'rb') as f: ResultUnpickler(f).load()
                except Refused as e: _remove(name); self._off(f'{e}: ResultUnpickler.ALLOWED must take it'); return
                self.checked = True
            self.have.update(dict.fromkeys(self.new) if self.restore else self.new)
            self.new, self.seq = {}, self.seq + 1
        self.last = time.monotonic()

    def cached(self, first, n):   # the results of jobs first .. first + n - 1 when all of them are kept, else None
        if not all(first + i in self.have for i in range(n)): return None
        return [self.have[first + i] for i in range(n)]

def _remove(p):   # a file, or a folder with what is in it
    if os.path.isdir(p) and not os.path.islink(p): __import__('shutil').rmtree(p)
    else: os.unlink(p)

class Refused(pickle.UnpicklingError): pass   # ResultUnpickler: a class not on its allow-list

class ResultUnpickler(pickle.Unpickler):
    """Reads ScanCache's files, which may sit on shared storage (the phone's /storage/emulated/0) where other apps can write: it builds only the types a scan
    result holds (dicts, tuples, sets, bytes, strings and numbers need no class; Unity type trees are unityfs.Node) and refuses any other, so a planted file
    cannot name a function to call"""
    ALLOWED = {('builtins', 'set'), ('builtins', 'frozenset'), ('builtins', 'bytearray'), ('unityfs', 'Node')}
    def find_class(self, module, name):
        if (module, name) not in self.ALLOWED: raise Refused(f'{module}.{name} is not a type a scan result holds')
        return getattr(__import__(module), name)

def digest_sources():
    """The files a scan's results depend on besides the inputs: the Python of this folder, dm/tools and dm/games (shader_split.py and every module it can import:
    romfs, unityfs, uepak, cpk, frostbite, smash_arc, profile_guess, game, nso, ...) and what the scan reads of the game's profile: game.tsv (the shader_* keys:
    source groups, key skip; modules) and the profile's Python. Not its other tables: the split writes those (shader_map.tsv ...) or never reads them (README,
    c1_full.tsv, cb_extent.tsv, the shader build's tables); shader_facts_manual.tsv is merged into the outputs after the scan"""
    here = os.path.dirname(os.path.abspath(__file__))
    out = []
    for d in (here, os.path.join(here, '../../tools'), os.path.join(here, '../../games')):
        if os.path.isdir(d): out += [os.path.join(d, f) for f in sorted(os.listdir(d)) if f.endswith('.py')]
    prof = str(GAME.dir)
    out += [os.path.join(prof, f) for f in sorted(os.listdir(prof)) if f == 'game.tsv' or f.endswith('.py')]
    return out

def scan_digest(argv, jobs, sources=None):
    """ScanCache's digest: the split's arguments and environment (with DM_PACKER_COMMIT, the app's commit on the phone), every job with its
    supplier identity and the content of the tools and the profile (digest_sources)"""
    h = hashlib.sha256()
    if _OOZ: h.update(b'ooz\0' + os.fsencode(_OOZ.library))
    h.update(repr((argv, [os.environ.get(k) for k in ('DM_GAME', 'DM_GLSLC_CAPTURE', 'DM_UE_SHADERS', 'DM_PACKER_COMMIT', 'DM_NRO_DIR')])).encode())
    if GENERIC: h.update(f'\0generic\0{os.environ.get("DM_SPLIT_NVN", "")}'.encode())   # the generic program finder's results, and the NVN generation it keeps
    inline_tocs = {j[0] for j in jobs if len(j) > 2 and j[2][0] == UE_IO}
    partitions = [(p,) for toc in sorted(inline_tocs) for p in uepak.Toc(toc).ucas_paths()]
    identities = {}
    for j in itertools.chain(jobs, partitions):
        path = j[0]
        if path not in identities:
            try: identities[path] = file_identity(path)
            except FileNotFoundError: identities[path] = None
        h.update(repr((j, identities[path])).encode())
    if KEEP is not None: h.update(('\0keep\0' + ','.join(sorted(KEEP))).encode())   # DM_SPLIT_SELECTED: which shaders' code the results hold
    # Progress-only changes can retain the fingerprint of the exact source they were compared with.
    tools = os.path.dirname(os.path.abspath(__file__))
    with open(os.path.join(tools, 'split_scan_same.tsv')) as f:
        same = {(name, bytes.fromhex(current)): bytes.fromhex(previous)
                for name, current, previous in (line.split() for line in f if line.strip() and not line.startswith('#'))}
    for p in digest_sources() if sources is None else sources:
        name = os.path.basename(p)
        h.update(f'\0{name}\0'.encode())
        with open(p, 'rb') as f: digest = hashlib.sha256(f.read()).digest()
        h.update(same.get((name, digest), digest) if os.path.dirname(p) == tools else digest)
    return h.hexdigest()

class ArchiveProgress:
    """Logical bytes covered in mounted Unreal members, including skipped spans and cached jobs."""
    def __init__(self, jobs, sizes, kept):
        self.sizes = sizes
        paths = dict.fromkeys(j[0] for j in jobs if id(j) in sizes)
        self.indices = {p: i for i, p in enumerate(paths, 1)}
        self.total = sum(sizes.get(id(j), 0) for j in jobs)
        self.done = sum(sizes.get(id(j), 0) for j in kept)
        self.shown = float('-inf')

    def begin(self, job):
        self.name = os.path.basename(job[0]).replace('\r', ' ').replace('\n', ' ')
        self.index = self.indices[job[0]]
        self.end = self.done + self.sizes[id(job)]
        self.advance(0)

    def advance(self, n):
        self.done = min(self.end, self.done + n)
        now = time.monotonic()
        if now - self.shown >= 0.5:
            print(f'progress {self.done} {self.total} archives {self.index} {len(self.indices)} {self.name}', flush=True)
            self.shown = now


_BYTES = {}   # share_bytes' control sections and code areas, each once for the process (the phone's runner drops this module after each run)

def share_bytes(results):
    """results (scan_file's, in place) with each control section and code area an earlier result holds replaced by that same object: bytes found in many files are
    held once. Metroid Prime 4's packs repeat their material programs (2.0 GB held file by file over its 14 raw packs, 0.95 GB once), and the phone's split keeps
    every result in one process until the package is written (Android ended it at 3.3 and 4.1 GB)"""
    for r in results:
        uniq = r[1] if isinstance(r, tuple) and len(r) > 1 else None
        if isinstance(uniq, dict):
            for k, v in uniq.items():
                if len(v) > 3: uniq[k] = (v[0], v[1], _BYTES.setdefault(v[2], v[2]), _BYTES.setdefault(v[3], v[3]), *v[4:])
    return results

def pooled(ex, jobs, total, start=0, chunk=1, cache=None, archive_sizes=None, after_archives=False):
    """scan_file over jobs in the pool, the results in job order, with a 'progress: <done>/<total>' line at most twice a second (the NSP script shows it as
    the stage's count). The count is of the jobs finished in any order: counted in order it would stall behind one slow archive range while the others finish.
    start is the index of the first job among all the split's jobs (the count's start and ScanCache's keys); batches the cache holds whole are not scanned again"""
    cache = cache or ScanCache(None)
    batches, ranged = [], lambda job: isinstance(job, tuple) and len(job) > 2
    for i, job in enumerate(jobs):
        if not batches or len(batches[-1][1]) == chunk or ranged(job) or ranged(batches[-1][1][-1]): batches.append((start + i, []))   # (a range of a large archive goes alone)
        batches[-1][1].append(job)
    kept = {first: share_bytes(r) for first, b in batches if (r := cache.cached(first, len(b))) is not None}
    done, shown = start + sum(len(r) for r in kept.values()), 0.0
    todo = [(first, b) for first, b in batches if first not in kept]
    archive = ArchiveProgress(jobs, archive_sizes, (j for first, b in batches if first in kept for j in b)) if archive_sizes else None
    if archive and not archive.total: archive = None
    def show():
        if after_archives: print(f'progress {done - start} {len(jobs)} archive-files', flush=True)
        else: print(f'progress: {done}/{total}', flush=True)
    if jobs and (after_archives or kept and not archive): show(); shown = time.monotonic()
    global AT, _archive_progress
    futures = {}   # those whose results are not taken yet
    try:
        if isinstance(ex, InProcess):
            for first, b in todo:
                AT = None if archive or after_archives else (done, total)
                if archive and id(b[0]) in archive.sizes:   # the archive pass uses one job per batch
                    _archive_progress = archive
                    archive.begin(b[0])
                kept[first] = r = share_bytes(scan_batch(b)); cache.add(first, r); done += len(b)
                if _archive_progress:
                    archive.advance(archive.end - archive.done)
                    _archive_progress = None
                if not archive and (done == start + len(jobs) or time.monotonic() - shown >= 0.5): show(); shown = time.monotonic()
        else:
            pending = set()
            for first, b in todo:
                x = ex.submit(scan_batch_spilled, b); futures[x] = first, b; pending.add(x)
            AT = (done, total)
            while pending:   # a timed wait, not as_completed: the count is shown every half second even while one slow range is all that is left
                finished, pending = cf.wait(pending, timeout=0.5, return_when=cf.FIRST_COMPLETED)
                for f in finished:   # each result into the cache as it comes
                    first, b = futures.pop(f)
                    kept[first] = r = share_bytes(rescue(b, unspill(f.result()))); cache.add(first, r); done += len(r)
                AT = (done, total)
                if not pending or time.monotonic() - shown >= 0.5: print(f'progress: {done}/{total}', flush=True); shown = PROGRESS[0] = time.monotonic()
    finally:
        discard_pending(futures)
        AT = _archive_progress = None
        cache.flush()   # also on an interrupt (KeyboardInterrupt): what finished is kept
    return [r for first, _ in batches for r in kept[first]]


# A list argument (RomFS, main, DLC) whose paths may hold a comma. The lists were parted at every ',', so one game file named with a comma ("Yoru, Tomosu
# [0100C2901153C000].nup", or a folder above it) became two paths that do not exist and the split stopped with FileNotFoundError.
LIST_SEP = '\x1f'   # ASCII unit separator: not a character of a Windows file name, and not one anybody types into a POSIX one

def path_list(arg):
    """The paths of a list argument: parted at LIST_SEP when it has one; else the argument whole when it names something that is there (a file, a folder, a
    node of a .nup: what the phone's split and pack_android.py pass, one path each); else parted at ',' as before (scripts/build_ipa_from_nsp.py's lists)"""
    if LIST_SEP in arg: return arg.split(LIST_SEP)
    try: there = os.path.exists(arg)
    except ValueError: there = False   # a list whose first part names a file that is no .nup
    return [arg] if there else arg.split(',')


def finish_decoder(interrupted):
    global _OODLE
    if sys.platform == 'android' and _OODLE:
        (proc, log), _OODLE = _OODLE, None
        with log:
            try: proc.close(interrupted=interrupted)
            except (OSError, ValueError) as e: raise DecoderServiceError(f'[RED] archive decoder service: {e}') from e
            finally:
                print(f'archive scan: AES {uepak.aes_bytes} bytes in {uepak.aes_seconds:.2f} s, '
                      f'decoder {proc.requests} replies, {proc.input_bytes} bytes in, {proc.output_bytes} bytes out '
                      f'in {proc.request_seconds:.2f} s including transfer', flush=True)
                log.seek(0)
                verbose = os.environ.get('DM_LOG') == 'all'
                for line in log:
                    if verbose or b'DM_OODLE_SERVE:' in line:
                        print(line.decode(errors='replace').rstrip(), flush=True)

class UnverifiedCheckpoints(Exception): pass

def restart_decoder(error):
    """Try anyway drops the decoder that lost this stream. The next request opens a new one."""
    global _decoder_restarts
    if sys.platform != 'android' or os.environ.get('DM_SPLIT_INCOMPLETE') != '1' or not _OODLE or (_OOZ and _OOZ.used) or _decoder_restarts >= DECODER_RESTART_LIMIT: raise error   # the native attempt's errors go to main's fallback
    if rd := os.environ.get('DM_SPLIT_RESUME'):
        # This host cannot verify its earlier replies. Retry must discard these checkpoints even if a later host finishes cleanly.
        os.replace(os.path.join(rd, 'decoder.active'), os.path.join(rd, 'decoder.pending'))
    finish_decoder(interrupted=True)
    _decoder_restarts += 1

def drop_decoder_checkpoints(rd):
    # Remove the markers last. An interrupted cleanup must run again on Retry.
    for name in ('full', 'targeted', 'shared', 'targeted.failed', 'ooz.used', 'decoder.active', 'decoder.pending'):
        path = os.path.join(rd, name)
        if os.path.exists(path): _remove(path)

def main(require_complete=False):
    global _OOZ, _decoder_restarts
    _decoder_restarts = 0
    close_paks()   # cached file descriptors belong to one mount
    if sys.platform == 'android': refresh_mounts()
    uepak.aes_bytes, uepak.aes_seconds = 0, 0.0
    rd = os.environ.get('DM_SPLIT_RESUME')
    if sys.platform == 'android' and rd and os.path.isfile(os.path.join(rd, 'decoder.pending')):
        drop_decoder_checkpoints(rd)
    if sys.platform == 'android':
        import ooz_split
        _OOZ = ooz_split.begin(GAME, path_list(sys.argv[2]), rd, PREPARE_SCAN.cache if PREPARE_SCAN else None)
    try:
        try:
            try:
                return resume_split(require_complete, rd)
            except (Exception, SystemExit) as e:
                if not (_OOZ and _OOZ.used): raise
                remember = not isinstance(e, UnverifiedCheckpoints)
                print(f"split: retrying with the game's archive decoder ({e})", flush=True)
            finish_decoder(interrupted=True)
            attempt, _OOZ = _OOZ, None
            close_paks()
            _BYTES.clear()
            BAHS_VAR.clear()
            if rd: drop_decoder_checkpoints(rd)
            uepak.aes_bytes, uepak.aes_seconds = 0, 0.0
            bad = split(require_complete)
            if remember: attempt.remember()
            return bad
        except DecoderServiceError:
            # A later service's reply count cannot verify checkpoints from this failed session.
            if sys.platform == 'android' and rd and os.path.isfile(active := os.path.join(rd, 'decoder.active')):
                os.replace(active, os.path.join(rd, 'decoder.pending'))
            raise
    finally:
        close_paks()
        _OOZ = None
        finish_decoder(interrupted=sys.exc_info()[0] is not None)


def resume_split(require_complete, rd):
    try: return split(require_complete)
    except UnverifiedCheckpoints:
        if _OOZ and _OOZ.used: raise
        drop_decoder_checkpoints(rd)
        return split(require_complete)


def program_romfs(roots, mains):
    """A paired program mounts both the original content and its own RomFS beside ExeFS.
    A flattened dump can already name the latter as its only root."""
    dump = os.environ.get('DM_SPLIT_DUMP')
    if not dump or GAME.get('provisional', '') != '1' or not (index := GAME.title_id & 0xff): return {}
    import pack_dump
    paired = pack_dump.program_dir(pack_dump.Path(dump), index)
    if not paired: return {}
    package = paired[1]
    # A data-only update can still run the base executable. Only add a mount
    # for the separate program selected by the packer.
    if os.path.abspath(package / 'exefs/main') not in {os.path.abspath(m) for m in mains}: return {}
    own = package / 'romfs'
    if not own.is_dir() or os.path.abspath(own) in {os.path.abspath(r) for r in roots}: return {}
    return {str(own): f'program/{index}'}


def split(require_complete):
    global _PROBE_DECODER, _OOZ
    romfs_l, main_l, pkg, mapout, factsout = sys.argv[1:6]
    pairsout = sys.argv[6] if len(sys.argv) > 6 else None
    psopairsout = sys.argv[7] if len(sys.argv) > 7 else None   # pso_pairs.tsv: supplemental BAHS program variations and legacy Unity pass-input covers
    dlc_v = path_list(sys.argv[8]) if len(sys.argv) > 8 and sys.argv[8] else []   # extra content has no ExeFS; each root is the extracted DLC index
    # Several versions (base game + update): the RomFS and main arguments are lists (path_list: LIST_SEP, or ',' when the argument names nothing that is there) paired one to one; the output is their union (keys are content hashes, shaders shared by versions appear once).
    # The first version's source column is unchanged; later versions are prefixed with their workspace directory name (e.g. v327680): /v327680/Shader/…, main@v327680. They sort after the first version, so existing rows keep their package indices.
    romfs_v, main_v = [nup.default_romfs(r) for r in path_list(romfs_l)], path_list(main_l)
    addon_ids = {}
    dump_aoc = [] if dlc_v else dump_addons(os.environ.get('DM_SPLIT_DUMP'), addon_ids)
    dlc_v = [nup.default_romfs(r) for r in dlc_v] + dump_aoc
    programs = program_romfs(romfs_v + dlc_v, main_v)
    dlc_v.extend(programs)
    if len(romfs_v) != len(main_v): red(f'{len(romfs_v)} RomFS and {len(main_v)} main: they must pair one to one')
    files, results, common, dumps, nros = [], [], None, [], []
    for i, (romfs, mainnso) in enumerate(zip(romfs_v, main_v)):
        tag = os.path.basename(os.path.dirname(os.path.abspath(romfs))) if i else ''
        stage('listing the game\'s files')
        root_files = sorted(((os.path.join(dp, f), (tag + '/' if tag else '') + posix_rel(os.path.join(dp, f), romfs)) for dp, _, fs in os.walk(romfs) for f in fs), key=lambda t: t[1])   # by the '/' path: the same order on every system
        stage('reading the game\'s program')
        img = nso_image(mainnso)
        if not i and sys.platform == 'android':
            has_packages = dlc_v or len(romfs_v) > 1 or any(p.endswith(('.pak', '.utoc')) for p, _ in root_files)
            _PROBE_DECODER = bool(has_packages) and possible_decoder(img)
        stage('looking for shaders in the game\'s program')
        if not i:
            import unityfs
            try: common = unityfs.common_strings(img)
            except ValueError: common = None   # not a Unity game
        if GENERIC and not i: os.environ['DM_SPLIT_NVN'] = sdk_nvn(mainnso)   # the game's NVN generation before main's readers: the generic finder keeps only its programs
        found = []; scan_blob(img, 'main' + ('@' + tag if tag else ''), found)
        found += glslc_shaders(img, 'main' + ('@' + tag if tag else ''), need=False)
        found += tfxo_streams(img, 'main' + ('@' + tag if tag else ''))   # YEBIS's effect file, a zlib stream in main (Pokémon Sword)
        if CGSB in img: found += cgsb_scan(img, 'main' + ('@' + tag if tag else ''))   # 350, BananaNative PR #958: FromSoftware's embedded CGSB shaders (ELDEN RING Tarnished Edition)
        found += retro_main_forms(img, 'main' + ('@' + tag if tag else ''))   # Retro's startup material archive, LZSS in main (Donkey Kong Country: Tropical Freeze)
        found += raw_shaders(img, 'main' + ('@' + tag if tag else ''), {c[:struct.unpack_from('<I', c, 0x20)[0]] for _, _, c, _ in found})   # compared at their own length, as raw_shaders reads them
        if GENERIC:   # main's streams (generic_programs; raw_shaders paired its loose control sections)
            gen_more(found, img, 'main' + ('@' + tag if tag else ''), loose=False)
        # NROs the game decodes at run time (Mario Tennis Fever: main is a boot stub, and the real code's data holds 11 shaders the game draws its UI and sky with): scanned like main, as no RomFS file holds them
        if not i:
            nros = runtime_nros(romfs, mainnso)
            for n, body in nros: scan_blob(body, f'main/{n}', found)
        # GLSLC outputs the game compiles at run time, captured on the Mac (hle_glslc.c): <version dir>/glslc_capture, or DM_GLSLC_CAPTURE. A game needs them when main holds GLSL sources and
        # calls glslcCompile in a module it loads (Fire Emblem: Three Houses; profile_guess.py shader_sources). Captain Toad: Treasure Tracker imports it with agl's GLSL sources, but no module defines it
        cap = os.environ.get('DM_GLSLC_CAPTURE') or os.path.join(os.path.dirname(os.path.abspath(romfs)), 'glslc_capture')
        captures = sys.argv[9:]   # profile-driven Prepare supplies the validated files after the DLC argument
        if not captures and os.path.isdir(cap):
            captures = sorted(os.path.join(cap, f) for f in os.listdir(cap) if f.endswith('.glslc') and not f.startswith('._'))
        if not captures and glsl_sources(img) and 'glslcCompile' in main_imports(img) and glslc_module(os.path.dirname(os.path.abspath(mainnso))):
            print(f'[RED] main holds GLSL sources and imports glslcCompile, but there are no captured GLSLC outputs in {cap}: the shaders the game compiles at run time will have no translation', flush=True)
        for path in captures:
            with open(path, 'rb') as f: found += glslc_shaders(f.read(), f'/glslc_capture/{os.path.basename(path)}')
        # Shaders the host saved because the map did not have them (DM_NVN_SHDUMP, nvn_dumps): <version dir>/nvn_shdump, or DM_NVN_SHDUMP_DIR. Taken last, after every
        # file (below): a saved copy has only the control bytes the host keeps, so a shader a file also holds takes the file's copy
        dumps += nvn_dumps(os.environ.get('DM_NVN_SHDUMP_DIR') or os.path.join(os.path.dirname(os.path.abspath(romfs)), 'nvn_shdump'))
        # Unreal Engine shader code archives decoded on the Mac (uepak.py): <version dir>/ue_shaders, or DM_UE_SHADERS; needed when the RomFS has Unreal paks
        ued = os.environ.get('DM_UE_SHADERS') or os.path.join(os.path.dirname(os.path.abspath(romfs)), 'ue_shaders')
        if sys.platform == 'android':
            uniq, pairs = last_entries(found), var_pairs(found)
            del found
            taken = shared_shaders(romfs, mainnso, root_files, ued, '', uniq, results)
            files.extend((p, r) for p, r in root_files if p not in taken)
            results.append(('main', uniq, pairs, {}))
        else:
            names = sorted(f for f in os.listdir(ued) if f.endswith('.ushaderbytecode') and not f.startswith('._')) if os.path.isdir(ued) else []
            if names and os.path.isfile(os.path.join(ued, 'sources.json')):
                paths = [p for p, _ in root_files if p.endswith('.pak')]
                if any(uepak.mount_order(p)[0] for p in paths):
                    # A patch may remove the last library, so the build skips predecode
                    # and leaves the previous managed copies on disk.
                    current = uepak.mounted_libraries(romfs, uepak.io_tocs(romfs), paths, uepak.Keys([mainnso]), set(), strict=True)
                    names = [name for name in names if name in current]
            if not names and uepak.unreal_paks(romfs, inline=False, mains=[mainnso]): red(f'the RomFS has Unreal paks, but there are no decoded shader code archives in {ued} (the NSP script writes them)')
            for nm in names: found.extend(ue_shaders(open(os.path.join(ued, nm), 'rb').read(), f'/ue_shaders/{nm}'))
            results.append(('main', last_entries(found), var_pairs(found), {}))
            files.extend(root_files)
    for romfs in dlc_v:
        name = os.path.basename(os.path.normpath(romfs))
        tag = programs.get(romfs) or 'aoc/' + (name.removesuffix('.img') if is_image(romfs) else name)
        root_files = sorted(((os.path.join(dp, f), tag + '/' + posix_rel(os.path.join(dp, f), romfs)) for dp, _, fs in os.walk(romfs) for f in fs), key=lambda t: t[1])   # by the '/' path: the same order on every system
        taken = set()
        if sys.platform == 'android':
            uniq = {}
            parent = os.path.dirname(os.path.abspath(romfs))
            # A sibling ue_shaders directory belongs to this mount only when it has its own version folder.
            own_folder = all(r == romfs or os.path.dirname(os.path.abspath(r)) != parent for r in romfs_v + dlc_v)
            ued = os.path.join(parent, 'ue_shaders') if own_folder else None
            # Explicit dump-layout roots have the same basename, including patched program subfolders.
            match = re.search(r'(?:(?:^|/)(?:dlc|addons)/|:addon/)([0-9a-fA-F]{16})(?:/|$)', romfs)
            identity = addon_ids.get(romfs) or (match[1].upper() if match and name.lower() in ('romfs', 'romfs.img') else None)
            taken = shared_shaders(romfs, main_v[0], root_files, ued, '/aoc/' + identity if identity else '/' + tag, uniq, results)
            results.append((tag, uniq, set(), {}))
        files.extend((p, r) for p, r in root_files if p not in taken)
    zdicts = {k: v for r in romfs_v + dlc_v for k, v in zs_dicts(r).items()}   # Tears of the Kingdom's zstd dictionaries (zs_dicts)
    J = int(os.environ.get('J', '8'))
    if J > 1 and sys.platform == 'android' and (_PROBE_DECODER or _OOZ or any(p.lower().endswith(('.pak', '.utoc', '.ucas')) for p, _ in files)):
        # Unreal packages and the archives of the game's own decoder: one stream of the decoder, one mount and one count of bytes serve them all
        print('split: one interpreter, for this game\'s archives', flush=True); J = 1
    rd = os.environ.get('DM_SPLIT_RESUME')   # the phone's split (PackService): kept results from a stopped run
    inputs = sys.argv[1:3] + sys.argv[8:] + dump_aoc + list(programs)   # RomFS, main, DLC and explicit captures. The jobs below also include main, which supplies Unity's common strings.
    mains = [(m, 'main') for m in main_v]
    targeted = os.environ.get('DM_SPLIT_TARGETED') == '1'
    archive_sizes = {} if sys.platform == 'android' and J == 1 else None
    out = None
    if targeted:
        want, why = profile_files(files, main_v)
        if rd:   # the targeted and the full scan keep their results apart, so a full scan the targeted one fell back to resumes as the full scan
            os.makedirs(rd, exist_ok=True)
            for f in os.listdir(rd):
                if f not in ('targeted', 'full', 'targeted.failed', 'shared', 'decoder.active', 'decoder.pending', 'ooz.used', 'ooz.refused'): _remove(os.path.join(rd, f))   # an older split's results, kept in the folder itself
        if want is not None:
            big, todo = scan_jobs(files, want, main_v, nros, archive_sizes)
            dg = scan_digest(inputs, big + todo + mains)
            failed = os.path.join(rd, 'targeted.failed') if rd else None
            if failed and os.path.isfile(failed) and open(failed).read().strip() == dg: why = 'an earlier run on these inputs found the targeted scan\'s tables differ from the profile\'s'
            else:
                print(f'targeted split: {len(want):,} of {len(files):,} RomFS files hold the shaders of the profile\'s shader_map.tsv (main build {", ".join(build_id(m) for m in main_v)}); only these are scanned', flush=True)
                stage(f'reading the {len(want):,} files that hold shaders')
                try:
                    out = split_tables(list(results), big, todo, dumps, J, common, zdicts, ScanCache(os.path.join(rd, 'targeted'), dg) if rd else None,
                                       targeted=True, archive_sizes=archive_sizes)
                    stage('comparing the shaders found with the app\'s list')
                    why = profile_differs(out, pairsout, psopairsout)
                except Fallback as e: why = str(e)
                if why:
                    if _OOZ and _OOZ.used: raise DecoderServiceError('the targeted scan ' + why)
                    out = None; why = 'the targeted scan ' + why
                    if failed:
                        with open(failed, 'w') as f: f.write(dg + '\n')
                else: print('targeted split: its tables are the profile\'s, byte for byte', flush=True)
        if out is None: print(f'targeted split: not taken, {why}: every file is scanned', flush=True)
    if out is None:
        print(f'split: looking for archives among {len(files):,} RomFS files', flush=True)   # each file is opened (zip_jobs): a minute or more on a large RomFS, before the first progress line
        stage(f'looking for archives among {len(files):,} files')
        if archive_sizes is not None: archive_sizes.clear()
        big, todo = scan_jobs(files, mains=main_v, nros=nros, archive_sizes=archive_sizes)
        stage(f'reading every file of the game ({len(files):,})')
        cd = (os.path.join(rd, 'full') if targeted or sys.platform == 'android' else rd) if rd else None
        out = split_tables(list(results), big, todo, dumps, J, common, zdicts, ScanCache(cd, scan_digest(inputs, big + todo + mains)) if cd else None,
                           archive_sizes=archive_sizes)
        if _OOZ and _OOZ.used:
            why = profile_differs(out, pairsout, psopairsout)
            if why: raise DecoderServiceError('the native split ' + why)
    pending = os.path.join(rd, 'decoder.pending') if rd and sys.platform == 'android' and _OODLE else None
    if rd and sys.platform == 'android':
        active = os.path.join(rd, 'decoder.active')
        if pending: os.replace(active, pending)
        elif os.path.isfile(active):
            # Killed after the last checkpoint but before the handshake. A partial resume
            # with more decoder work can finish normally. A wholly cached session cannot.
            raise UnverifiedCheckpoints('the decoder did not verify its completed checkpoints')
    finish_decoder(interrupted=False)
    short = (f'cannot publish a complete shader survey: {len(out["bad"])} unreadable file(s), first: {out["bad"][0]}'
             if require_complete and out['bad'] and os.environ.get('DM_SPLIT_INCOMPLETE') != '1' else '')
    if short and _OOZ and _OOZ.used: red(short)   # main retries with the game's decoder, which may read them
    if _OOZ and _OOZ.used: print("split: native decoder's shader tables match the profile", flush=True)
    _OOZ = None   # Decoder and tables verified. A publication error belongs to the output.
    if rd and _decoder_restarts: drop_decoder_checkpoints(rd)
    elif pending: os.unlink(pending)
    if short: red(short)   # after the decoder verified its checkpoints: Try anyway resumes from them
    stage('writing the shaders found')
    write_outputs(out, pkg, mapout, factsout, pairsout, psopairsout, report_bad=not require_complete)
    return len(out['bad'])

def dump_addons(dump, identities=None):
    """DM_SPLIT_DUMP (the phone's split step, PackService): the dump folder or .nup the RomFS argument is of → the add-on RomFS roots its program's split reads,
    as pack_android.py passes them (scripts/pack_dump.py split_addons: a program n > 0, a Switch 2 Edition's program 1, keeps its shaders in its application's
    add-ons; none for program 0). [] when unset"""
    if not dump: return []
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..', 'scripts'))
    import pack_dump
    try: app, _, dlc = pack_dump.scan(pack_dump.Path(dump))
    except pack_dump.Error as e: red(f'DM_SPLIT_DUMP: {e}')
    job = os.environ.get('DM_GAME', '')   # the phone's job (PackService): program n > 0 of this application when it prepares a Switch 2 Edition's program 1, for which scan gives program 0
    if re.fullmatch(r'[0-9A-Fa-f]{16}', job) and int(job, 16) & pack_dump.TITLE_NUMBER & ~0xFF == app & pack_dump.TITLE_NUMBER & ~0xFF: app = int(job, 16)
    roots = [str(r) for r in pack_dump.split_addons(app, dlc)]
    if identities is not None:
        identities.update({str(root): f'{tid:016X}' for tid, root in dlc.items()})
    if roots: print(f'split: program {app:016X} keeps shaders in its application\'s add-ons: {", ".join(roots)}', flush=True)
    return roots

class Fallback(Exception): pass   # the targeted scan cannot give the full scan's outputs (split_tables)

def build_id(path):
    """An NSO's build ID as game.tsv's build rows write it: the first 16 of the 32 bytes at header +0x40, in hex; None when it is not an NSO"""
    with open(path, 'rb') as f: h = f.read(0x60)
    return h[0x40:0x50].hex() if len(h) >= 0x60 and h[:4] == b'NSO0' else None

NOT_ROMFS = ('/glslc_capture/', '/ue_shaders/', '/nvn_shdump')   # map sources that are no RomFS file (main's have no leading '/'): main() reads them on every run

def profile_files(files, main_v):
    """DM_SPLIT_TARGETED=1 (the phone's split, pack_android.py's): the RomFS files that hold the shaders of the profile's shader_map.tsv, when each main's build is one
    of the profile's build rows. A map row's source names where its key first appears: a RomFS file, or a member inside one ('/Lib/agl/agl_resource.sarc.zs/agl_technique_pfx.sharcb#BAHS@...'
    is in the RomFS file Lib/agl/agl_resource.sarc.zs), with the scan's version tags (v327680/..., aoc/...). Its file is the prefix of the source, ending at a '/', '#' or ':'
    or the end, that is a file of the dump (source_file). With them the files of the profile's shader_files.tsv, when it has one. → ({relative path}, None), or (None, why the
    targeted scan is not taken)"""
    m = GAME.table('shader_map.tsv')
    if not os.path.isfile(m): return None, 'the profile has no shader_map.tsv'
    builds = {b.get('main') for b in GAME.builds().values()} - {None}
    for p in main_v:
        b = build_id(p)
        if b not in builds: return None, f'main\'s build {b} is not one the profile was made from ({", ".join(sorted(builds)) or "it has no build rows"})'
    rels, want = {r for _, r in files}, set()
    for s in map_sources():
        r = source_file(s, rels)
        if r is None: return None, f'the profile\'s shader_map.tsv names /{s}, and the dump has no such file'
        want.add(r)
    # the files that hold only copies of shaders found earlier name no row's source, but their variations can pair them anew (Donkey Kong Bananza: 42 of its 15,576
    # pairs): the profile's shader_files.tsv (a full split's, DM_SPLIT_FILES) lists every file a shader was found in. One it names that the dump lacks is passed over:
    # the comparison with the profile's tables decides
    fl = GAME.table('shader_files.tsv')
    if os.path.isfile(fl):
        with open(fl, encoding='utf-8') as f: want |= {r for ln in f if not ln.startswith('#') and (r := ln.rstrip('\n')) in rels}
    return want, None

def map_sources():
    """The RomFS sources of the profile's shader_map.tsv, without their leading '/' (main's and the captures' are not RomFS files: NOT_ROMFS)"""
    srcs = set()
    with open(GAME.table('shader_map.tsv'), encoding='utf-8') as f:
        for ln in f:
            c = ln.rstrip('\n').split('\t')
            if len(c) > 4 and c[0].endswith('.bin') and c[4].startswith('/') and not c[4].startswith(NOT_ROMFS): srcs.add(c[4][1:])
    return srcs

def source_file(s, rels):
    """The RomFS file of a map source (without its leading '/'): the shortest prefix ending at a '/', '#' or ':' or the end that is a file of the dump (rels), or None.
    ':' ends a Unity bundle's file before its member ('/Data/data.unity3d:Resources/...'): without it Fire Emblem Engage, Castlevania: Belmont's Curse and Pokémon
    Brilliant Diamond found no file for such a source, and the targeted scan was not taken"""
    return next((s[:i] for i in [i for i, ch in enumerate(s) if ch in '/#:'] + [len(s)] if s[:i] in rels), None)

def cpk_map_entries(files):
    """The targeted scan's CPK entries (cpk_jobs' names): {rel of a .cpk of files: {entry names}} from the map's sources '/<cpk>/<entry>#…' (cpk_shaders labels each
    shader '/<rel>/<entry name>' and its container), the entry being the source between the CPK's path and its first '#'"""
    cpks = {r for _, r in files if r.lower().endswith('.cpk')}
    if not cpks: return {}
    out = {}
    for s in map_sources():
        r = source_file(s, cpks)
        if r and len(s) > len(r) + 1 and s[len(r)] == '/': out.setdefault(r, set()).add(s[len(r) + 1:].split('#', 1)[0])
    return out

def ue_map_entries(files):
    """Map pak paths to member labels from shader_map.tsv."""
    paks = {r for _, r in files if r.endswith('.pak')}
    if not paks: return {}
    out = {}
    for source in map_sources():
        rel = source_file(source, paks)
        if rel and source[len(rel):].startswith('#'):
            member, _, record = source[len(rel) + 1:].rpartition('#')
            if member and re.fullmatch(r'UE[0-9a-f]+', record): out.setdefault(rel, set()).add(member)
    return out

def profile_differs(t, pairsout, psopairsout):
    """None when each table the targeted scan made is the profile's byte for byte (the profile's tables are a full scan's of the same build), else which is not.
    A file that holds only shaders found earlier is named in no row's source, but its variations can still pair them (var_pairs, mesh_facts): unless the profile's
    shader_files.tsv lists it, the targeted scan leaves it out, and this comparison sends such a dump to the full scan. A table the profile does not have is not compared.
    A registered build may lack keys of the map (shader_optional.tsv: Mario Kart World 1.8.0 as update 917504 lacks one agl compute program). The targeted scan reads the
    file each such key's row names, so a key it did not find is not in the dump: the profile's tables less those keys (absent_tables) are what a full scan of it makes"""
    have = {r[3] for r in t['rows']}
    absent = optional_keys() & (map_keys(GAME.table('shader_map.tsv')) - have)
    for name, text in (('shader_map.tsv', t['map']), ('shader_facts.tsv', t['facts']), ('shader_pairs.tsv', t['pairs'] if pairsout else None), ('pso_pairs.tsv', t['pso'] if psopairsout else None)):
        p = GAME.table(name)
        if text is None or not os.path.isfile(p): continue
        with open(p, encoding='utf-8', newline='') as f: want = absent_tables(name, f.read(), absent)
        # the comment lines are left out: they name the game and the split's wording at the time, which a newer split or a renamed profile changes
        # (Orbitals Deluxe Edition: its map's first line named the title ID, the split now writes the game's name, and every file was scanned in full)
        if tables_data(want) != tables_data(text): return f'made a {name} that differs from the profile\'s'
    if absent: print(f'targeted split: compared with the profile\'s tables less the {len(absent)} shader(s) of shader_optional.tsv this dump does not have ({", ".join(sorted(absent)[:3])})', flush=True)
    return None

def tables_data(text):   # a table's lines less its comment lines ('#')
    return [ln for ln in text.splitlines() if not ln.startswith('#')]

def optional_keys():
    """The keys of the profile's shader_map.tsv that only some of its registered builds have (shader_optional.tsv; scripts/pack_android.py optional_keys)"""
    p = GAME.table('shader_optional.tsv')
    if not os.path.isfile(p): return set()
    with open(p, encoding='utf-8') as f: return {ln.split('\t')[0] for ln in f.read().splitlines() if ln and not ln.startswith('#')}

def map_keys(path):
    """The keys of a shader_map.tsv's package rows (column 4)"""
    with open(path, encoding='utf-8') as f: return {c[3] for c in (ln.rstrip('\n').split('\t') for ln in f) if len(c) > 4 and c[0].endswith('.bin')}

def absent_tables(name, text, absent):
    """A profile table as the split of a dump without the keys absent writes it: their rows left out, and in shader_map.tsv the later rows of each package
    renumbered (split_tables counts a package's rows as it writes them). The comment and header lines stay"""
    if not absent: return text
    out, idx = [], collections.Counter()
    for ln in text.splitlines(keepends=True):
        c = ln.rstrip('\n').split('\t')
        if ln.startswith('#') or len(c) < 2: out.append(ln); continue
        if name == 'shader_map.tsv':
            if len(c) <= 4 or not c[0].endswith('.bin'): out.append(ln); continue   # the column header
            if c[3] in absent: continue
            c[1] = str(idx[c[0]]); idx[c[0]] += 1; out.append('\t'.join(c) + '\n')
        elif not absent.intersection(c): out.append(ln)
    return ''.join(out)

def scan_jobs(files, want=None, mains=(), nros=(), archive_sizes=None):
    """The scan's jobs: (archive ranges, the other files). Each archive kind's index sees every file (a PAK's newest copy of a path, an index beside its data); with
    want, only the jobs of those files are kept, in the full scan's order. nros: the game's runtime NROs (runtime_nros), where Camelot's archive keeps its file table"""
    big = [j for p, r in files for j in (linkdata_jobs(p, r) or [])]   # Three Houses' 6.9 GB DATA1.bin: one job per range of entries, not one read of the whole file
    pak_jobs, paks = kpka_jobs(files)   # Monster Hunter Rise's PAKs: the newest copy of each path, in ranges of entries
    tr_jobs, trp = trpfs_jobs(files)   # Pokémon Legends: Z-A's Trinity packs (data.trpfs and its index data.trpfd), decoded by the game's own Oodle in the Mac host
    ue_jobs, uep = ue_legacy_jobs(files, mains=mains, sizes=archive_sizes,
                                 names=ue_map_entries(files) if want is not None else None)
    bd_jobs, bdts = bdt_jobs(files)   # Dark Souls Remastered's dvdbnd archives: the entries of each .bdt by its .bhd5 index, in ranges
    arc_jobs, arcs = smash_arc_jobs(files)   # Super Smash Bros. Ultimate's data.arc: its current files, in ranges
    pz_jobs, pkzs = pkz_jobs(files)   # Bayonetta 3's PKZ archives, Oodle Kraken decoded by the game's own decoder in the Mac host
    ck_jobs, cpks = cpk_jobs(files, names=cpk_map_entries(files) if want is not None else None)   # Bayonetta 2's CRI CPK archives (CRILAYLA entries); targeted, the map's entries only
    # Portal's game.zip (Deflate members), Mario Tennis Fever's CRA archive, and Kirby Air Riders' PDAT archives. Each is found by its first bytes, so this opens each
    # file it is given: only the wanted ones, since none of them needs another file (Mario Kart World's 206,326 RomFS files took 29 s here on a Mac and minutes on a
    # Windows PC before the targeted scan had printed anything)
    by_head = files if want is None else [f for f in files if f[1] in want]
    cr_jobs, cras = cra_jobs(by_head, nros=nros)
    zp_jobs, zips = zip_jobs(by_head)
    ah_jobs, arhs = arh_jobs(files)   # Monolith's ARH1/ARD archives and embedded XBC1/HCPS programs
    fb_jobs, fbs = frostbite_jobs(files)   # EA SPORTS FC 27's Frostbite bundles, Oodle Leviathan decoded by the game's own decoder in the Mac host
    pd_jobs, pdats = pdat_jobs(by_head)
    big += pak_jobs + tr_jobs + ue_jobs + bd_jobs + arc_jobs + pz_jobs + ck_jobs + cr_jobs + zp_jobs + ah_jobs + fb_jobs + pd_jobs
    files = [(p, r) for p, r in files if not linkdata_jobs(p, r) and p not in paks and p not in trp and p not in uep and p not in bdts and p not in arcs and p not in pkzs and p not in cpks and p not in cras and p not in zips and p not in arhs and p not in fbs and p not in pdats]
    # Digimon Story Time Stranger's 64-bit MVGL archives and LEGO CITY UNDERCOVER's TT Games DAT archives, among the files no reader above took (so none of theirs changes hands), and
    # only the wanted ones, as by_head: each is opened for its first bytes. Their jobs come after the others', which keep their places
    rest = files if want is None else [f for f in files if f[1] in want]
    mv_jobs, mvgls = mvgl_jobs(rest)
    tt_jobs, tts = ttdat_jobs(rest)
    big += mv_jobs + tt_jobs
    files = [(p, r) for p, r in files if p not in mvgls and p not in tts]
    if want is not None: big, files = [j for j in big if j[1] in want], [f for f in files if f[1] in want]
    return big, idrk_jobs(files)

def split_tables(results, big, files, dumps, J, common, zdicts, cache, targeted=False, archive_sizes=None):
    """Scans the jobs (results: main's, which come first) → the split's outputs, the tables as text: {'keys', 'order', 'rows', 'map', 'facts', 'pairs', 'pso', 'files', 'npairs', 'bad', 'summary'}.
    targeted: Fallback when a Unity serialized file wants a type tree, which a bundle the scan left out may lend"""
    keys = {}
    # First pass: every file; Unity bundles carry type trees, and the Shader trees are collected on the way. Second pass: Unity serialized files without type trees are scanned again with the borrowed trees
    with pool(J, common, {}, zdicts) as ex:
        n = len(big) + len(files)
        has_archives = archive_sizes and any(archive_sizes.get(id(j), 0) for j in big)
        results += pooled(ex, big, n, cache=cache, archive_sizes=archive_sizes)
        results += pooled(ex, files, n, len(big), chunk=8 if isinstance(ex, Interpreters) else 16, cache=cache, after_archives=has_archives)
    stage('sorting the shaders found')
    trees, defer = {}, []
    for rel, uniq, pr, extra in results:
        if extra == 'defer': defer.append(rel)
        elif isinstance(extra, dict): trees.update(extra)
    # targeted, the second pass is tried too (Fire Emblem Engage's Unity default resources borrow a tree the targeted bundles or KNOWN_TREES hold: the targeted scan used to be
    # abandoned for all 206,874 files); only a file still without a tree falls back, and the tables are compared with the profile's afterwards as always (profile_differs)
    if defer:
        # a hash no bundle supplied takes the layout unityfs.py has for it (KNOWN_TREES); only here, so files a bundle lends a tree to keep their place in the tables (Ace Attorney's built-ins)
        import unityfs
        for k in unityfs.KNOWN_TREES: trees.setdefault(k, unityfs.known_tree(*k))
        byrel = {r: p for p, r, *_ in files}
        with pool(1 if sys.platform == 'android' else J, common, trees, zdicts) as ex: again = ([scan_file((byrel[r], r)) for r in defer] if isinstance(ex, InProcess) else   # workers' large results through a file (scan_batch_spilled)
                     [x for v in ex.map(scan_batch_spilled, [[(byrel[r], r)] for r in defer]) for x in unspill(v)])
        for rel, uniq, pr, extra in again:
            if extra == 'defer' and targeted: raise Fallback(f'found Unity serialized files without type trees ({rel}), whose trees may come from files it left out')
            if extra == 'defer': red(f'{rel}: Unity serialized file without type trees, and no bundle has a Shader type tree of the same hash to borrow')
        results = [r for r in results if r[3] != 'defer'] + again
    if dumps:
        have = {k for _, uniq, _, _ in results for k in uniq}
        dumps = [d for d in dumps if skey(d[2], d[3]) not in have]
        results.append(('nvn_shdump', last_entries(dumps), var_pairs(dumps), {}))
    bad = [extra[1] for *_, extra in results if isinstance(extra, tuple) and extra[0] == 'unreadable' for _ in range(extra[2] if len(extra) > 2 else 1)]
    generic = [extra[1] for *_, extra in results if isinstance(extra, tuple) and extra[0] == 'generic']   # files whose reader stopped, read by the generic finder instead (scan_file)
    scanned = {r for _, r, *_ in big + files}
    holding = list(dict.fromkeys(rel for rel, uniq, pr, _ in results if (uniq or pr) and rel in scanned))   # the files any shader was found in (DM_SPLIT_FILES), in scan order
    per_src = collections.Counter(); pairs = set()
    source_pairs = collections.Counter()
    # One archive may have several scan jobs. Count each file once for a pair.
    # Only stages observed together inside a decoded variation can warm a layout.
    for _, parts in itertools.groupby(sorted(results, key=lambda r: r[0]), key=lambda r: r[0]):
        source_pairs.update({p[:2] for _, _, pr, _ in parts for p in pr if len(p) == 2 or p[2:] == ('bahs',)})
    for rel, uniq, pr, _ in results:
        pairs |= pr
        for key, v in uniq.items():
            if key in keys:
                old = keys[key]
                if old[4][0] != v[4][0]:
                    if not GENERIC or not ('#FOUND@' in old[0] or '#FOUND@' in v[0]): red(f'key {key} is the same but the control section or code area differs ({v[0]} / {old[0]})')
                    print(f'[RED] key {key}: found by its layout with other control or code bytes ({v[0]} / {old[0]}); that copy is left out', flush=True)   # gen_add's rule, across files
                    if '#FOUND@' in old[0] and '#FOUND@' not in v[0]: per_src[group(old[0])] -= 1; keys[key] = v; per_src[group(v[0])] += 1
                    continue
                if old[0].startswith('/aoc/') and not v[0].startswith('/aoc/'): per_src[group(old[0])] -= 1; keys[key] = v; per_src[group(v[0])] += 1
                continue
            keys[key] = v; per_src[group(v[0])] += 1
    del results
    mesh_pairs = {x for x in pairs if x[2:] in (('mesh',), ('task',))}; pairs -= mesh_pairs
    prog = {(a, b) for a, b, *t in pairs if t} - pairs; pairs = {x for x in pairs if len(x) == 2}
    sp, cover = separable_pairs(keys); pairs |= sp
    if cover: print(f'single-stage programs: {len({v for v, _ in sp}):,} vertex shaders are paired with a cover of {len(cover)} pixel shader(s) ({" ".join(cover)})')
    order = sorted(keys, key=lambda k: (group(keys[k][0]), keys[k][0], k))   # the same input gives byte-identical output
    for key in order:
        if keys[key][4][1]: red(f'key {key}: {keys[key][4][1]}')
    recs = collections.Counter(); rows = []; facts = {}; stat = collections.Counter()
    for key in order:
        where, st, ctl, code, _ = keys[key]
        name = f'{st}_{group(where)}.bin'
        rows.append((name, recs[name], STAGE_NAME[st], key, where)); recs[name] += 1; stat[st] += 1
        if st == 'cs':
            # NVN2: the thread group at +0x58 (32 1 1 in Donkey Kong Bananza's effects); shared memory taken from +0x64, not yet seen nonzero (unverified)
            facts[key] = compute_facts(ctl)
            if not all(facts[key]['local']): red(f'compute shader {key}: control +{0x58 if nvn2_ctl(ctl) else 0x748:#x} thread group is 0 ({where})')
        if st in ('ts', 'ms'): facts[key] = mesh_facts(key, st, ctl, code, keys, mesh_pairs)
    kinds = ' / '.join(k for k, hit in (('BNSH / BAHS', any('#BNSH@' in r[4] or '#BAHS@' in r[4] for r in rows)), ('Unity Shader', any('#var' in r[4] and '#PMAP@' not in r[4] and '#BNSH@' not in r[4] and '#MSHD#' not in r[4] and '#SDF#' not in r[4] and '#GLSLC@' not in r[4] and '#SNVN@' not in r[4] and '#FOUND@' not in r[4] for r in rows)),
                                        ('Retro Studios SNVN', any('#SNVN@' in r[4] for r in rows)), ('generic program finder', any('#FOUND@' in r[4] for r in rows)),
                                        ('phx PMAP', any('#PMAP@' in r[4] for r in rows)), ('MSHD', any('#MSHD#' in r[4] for r in rows)), ('GLSLC', any('#GLSLC@' in r[4] for r in rows)), ('RE Engine SDF', any('#SDF#' in r[4] for r in rows)),
                                        ('MT Framework SPK', any('#MTSPK@' in r[4] for r in rows)), ('MonoGame MGFX', any('#MGFX@' in r[4] for r in rows)),
                                        ('PlatinumGames shader objects', any('#PGSO' in r[4] for r in rows)),
                                        ('Snowdrop shader objects', any('#SNOWDROP@' in r[4] for r in rows)),
                                        ('Needle', any('#NEEDLE@' in r[4] for r in rows)),
                                        ('Unreal Engine shader code archives', any('#UE' in r[4] for r in rows))) if hit)
    tmap = (f'# kind: evidence  {NOTE} ({kinds} in RomFS + main) → control section + code area keys (dm/gfx/tools/shader_split.py)\n'
            '# column 5 records where each key first appears; no PC shader pairing supplied\n'
            'package\tindex\tstage\tdm_ctl_sha16\tsource\n' + ''.join('\t'.join(map(str, r)) + '\n' for r in rows))
    # Hand-written facts the machine code cannot give (the profile's shader_facts_manual.tsv, same row format) are merged over the generated ones, so the table stays reproducible
    manual = GAME.table('shader_facts_manual.tsv')
    if os.path.exists(manual):
        for ln in open(manual):
            if ln.strip() and not ln.startswith('#'): k, v = ln.rstrip('\n').split('\t', 1); facts[k] = {**facts.get(k, {}), **json.loads(v)}
    tfacts = ('# Answer table for translation queries (generated by dm/gfx/tools/shader_split.py, do not edit): key <TAB> fact JSON. No PC shader pairing supplied: only the thread group / shared memory of compute shaders (taken from the control section); other queries get the translator defaults\n'
              + ''.join(k + '\t' + json.dumps(facts[k], sort_keys=True, separators=(',', ':')) + '\n' for k in sorted(facts)))
    tpairs = ('# kind: evidence  vertex / pixel shader pairs within BNSH variations (generated by dm/gfx/tools/shader_split.py, do not edit): vertex key <TAB> pixel key\n'
              + ''.join(f'{a}\t{b}\n' for a, b in sorted(pairs)))
    tpso = ('# kind: evidence  supplemental vertex / pixel shader pairs (BAHS program variations and legacy Unity pass-input covers) for vertex output padding and the pipeline prebuild (generated by dm/gfx/tools/shader_split.py, do not edit): vertex key <TAB> pixel key\n'
            + ''.join(f'{a}\t{b}\n' for a, b in sorted(prog - pairs)))
    summary = (f'shaders: {len(rows)} (' + ', '.join(f'{STAGE_NAME[s]} {n}' for s, n in sorted(stat.items())) + '); sources ' + ', '.join(f'{g} {n}' for g, n in per_src.most_common())
               + f'; compute shader answers {len(facts)} rows')
    tfiles = ('# kind: evidence  the RomFS files the split found shaders in, first appearances or not (generated by dm/gfx/tools/shader_split.py with DM_SPLIT_FILES, do not edit): '
              'the targeted split reads these and the files shader_map.tsv names\n' + ''.join(r + '\n' for r in holding))
    return {'keys': keys, 'order': order, 'rows': rows, 'map': tmap, 'facts': tfacts, 'pairs': tpairs, 'pso': tpso, 'source_pairs': source_pairs, 'files': tfiles, 'npairs': len(pairs), 'bad': bad, 'generic': generic, 'summary': summary}

def write_outputs(t, pkg, mapout, factsout, pairsout, psopairsout, report_bad=True):
    """The package (each record written as it is made: the package is never in memory whole) and the tables of split_tables"""
    bad = t['bad']
    if bad and report_bad: print(f'[RED] {len(bad)} file(s) could not be read, their shaders are left out (first: {bad[0]})', flush=True)   # build_ipa_from_nsp.py reads this line
    for why in bad: print(f'unreadable: {why}', flush=True)
    if t.get('generic'): print(f'[RED] {len(t["generic"])} file(s) whose reader stopped were read by the generic program finder instead (first: {t["generic"][0]})', flush=True)   # each one, also those a resumed split kept: the phone's shaders step says why the map differs (PackService.splitMatchesProfile)
    keys = t['keys']
    os.makedirs(pkg, exist_ok=True)
    for f in os.listdir(pkg):
        if f.endswith('.bin'): os.unlink(os.path.join(pkg, f))
    outs = {}; kept = 0
    try:
        for (name, *_), key in zip(t['rows'], t['order']):
            _, _, ctl, code, (_, _, whole) = keys[key]
            if name not in outs: outs[name] = open(os.path.join(pkg, name), 'wb')
            outs[name].write(package_record(ctl, code) if whole else EMPTY_RECORD); kept += whole
    finally:
        for f in outs.values(): f.close()
    # Bound startup work and keep ties in deterministic order across parallel splits.
    programs = sorted(((pair, count) for pair, count in t['source_pairs'].items()
                       if all(keys[key][4][2] for key in pair)), key=lambda item: (-item[1], item[0]))
    with open(os.path.join(pkg, 'source-programs.tsv'), 'w', encoding='ascii', newline='\n') as f:
        for (vs, fs), files in programs[:128]: f.write(f'{vs}\t{fs}\t{files}\n')
    sel = os.path.join(pkg, 'selected.txt')   # the keys whose code the package holds (DM_SPLIT_SELECTED): the phone's shaders step splits again when its selection needs others
    if KEEP is not None:
        with open(sel, 'w', encoding='utf-8', newline='\n') as f: f.write(''.join(k + '\n' for k in sorted(KEEP)))
    elif os.path.exists(sel): os.unlink(sel)
    if KEEP is not None: print(f'package: the code of {kept:,} of {len(t["rows"]):,} shaders (DM_SPLIT_SELECTED: the profile\'s shader_seen.tsv and their pixel shaders); the others are empty records', flush=True)
    for path, text in ((mapout, t['map']), (factsout, t['facts']), (pairsout, t['pairs']), (psopairsout, t['pso']), (os.environ.get('DM_SPLIT_FILES'), t['files'])):
        if path:
            with open(path, 'w', encoding='utf-8', newline='\n') as f: f.write(text)   # the same bytes on every system (Windows: no CR LF, no cp1252)
    print(t['summary'] + (f'; variation pairs {t["npairs"]}' if pairsout else ''))

if __name__ == '__main__':
    import nso
    try: main()
    except nso.Error as e: red(str(e))   # a damaged code module
