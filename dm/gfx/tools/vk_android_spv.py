"""SPIR-V reading and the few rewrites the Android Vulkan library needs (vk_android_build.py): the descriptor set / binding renumbering into the Vulkan ABI
(dm/gfx/nvn/dmsh_abi_vk.h), vertex outputs that start as (0, 0, 0, 1), the GL depth and alpha test constants, the integer-output and dual-source variants, the
viewport mask of an emulated passthrough geometry shader, and the facts the reflection reads (resources, vertex inputs, colour outputs, capabilities). The translator's modules are taken as they come; every rewrite keeps the module valid for spirv-val --target-env vulkan1.3."""
import array, collections, itertools, operator, re, struct, sys

MAGIC = 0x07230203
# opcodes
OP_NAME, OP_EXTENSION, OP_EXT_INST_IMPORT, OP_EXT_INST, OP_ENTRY_POINT, OP_EXECUTION_MODE, OP_CAPABILITY = 5, 10, 11, 12, 15, 16, 17
OP_TYPE_VOID, OP_TYPE_BOOL, OP_TYPE_INT, OP_TYPE_FLOAT, OP_TYPE_VECTOR, OP_TYPE_IMAGE, OP_TYPE_SAMPLER, OP_TYPE_SAMPLED_IMAGE = 19, 20, 21, 22, 23, 25, 26, 27
OP_TYPE_ARRAY, OP_TYPE_RUNTIME_ARRAY, OP_TYPE_STRUCT, OP_TYPE_POINTER = 28, 29, 30, 32
OP_CONSTANT, OP_CONSTANT_COMPOSITE, OP_FUNCTION, OP_FUNCTION_END, OP_VARIABLE, OP_LOAD, OP_STORE = 43, 44, 54, 56, 59, 61, 62
OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_DECORATE, OP_MEMBER_DECORATE = 65, 66, 71, 72
OP_SAMPLED_IMAGE, OP_IMAGE, DEC_NON_UNIFORM = 86, 100, 5300
OP_COMPOSITE_EXTRACT, OP_COMPOSITE_INSERT, OP_COPY_OBJECT, OP_BITCAST, OP_FADD, OP_FMUL = 81, 82, 83, 124, 129, 133
OP_EMIT_VERTEX, OP_EMIT_STREAM_VERTEX, OP_LABEL, OP_RETURN, OP_RETURN_VALUE, OP_IMAGE_TEXEL_POINTER = 218, 220, 248, 253, 254, 60
OP_SPEC_CONSTANT_FALSE, OP_SELECT, OP_IMAGE_READ, OP_IMAGE_WRITE = 49, 169, 98, 99
VARIABLE_HEADS = {4 << 16 | OP_VARIABLE, 5 << 16 | OP_VARIABLE}   # first words (word count and opcode): an OpVariable without and with an initializer
LOCAL_HEAD, STORE_HEAD, LOAD_HEAD, LABEL_HEAD = 4 << 16 | OP_VARIABLE, 3 << 16 | OP_STORE, 4 << 16 | OP_LOAD, 2 << 16 | OP_LABEL   # without initializer or memory operands
FUNCTION_HEAD, FUNCTION_END_HEAD = 5 << 16 | OP_FUNCTION, 1 << 16 | OP_FUNCTION_END
# decorations, storage classes, builtins
DEC_SPEC_ID, DEC_BLOCK, DEC_BUFFER_BLOCK, DEC_BUILTIN, DEC_LOCATION, DEC_BINDING, DEC_SET = 1, 2, 3, 11, 30, 33, 34
SC_UNIFORM_CONSTANT, SC_INPUT, SC_UNIFORM, SC_OUTPUT, SC_FUNCTION, SC_PUSH_CONSTANT, SC_STORAGE_BUFFER = 0, 1, 2, 3, 7, 9, 12
BUILTIN_POSITION = 0
# VkDescriptorType
VK_SAMPLER, VK_COMBINED, VK_SAMPLED_IMAGE, VK_STORAGE_IMAGE, VK_UNIFORM_TEXEL, VK_STORAGE_TEXEL, VK_UNIFORM_BUFFER, VK_STORAGE_BUFFER = 0, 1, 2, 3, 4, 5, 6, 7
DIM_BUFFER = 5
EXEC_MODELS = {0: 'vs', 1: 'hs', 2: 'ds', 3: 'gs', 4: 'ps', 5: 'cs', 5364: 'ts', 5365: 'ms'}
CAPS = {1: 'Shader', 2: 'Geometry', 3: 'Tessellation', 25: 'ImageGatherExtended', 27: 'StorageImageMultisample', 34: 'ImageCubeArray', 35: 'SampleRateShading',
        43: 'Sampled1D', 44: 'Image1D', 45: 'SampledCubeArray', 46: 'SampledBuffer', 47: 'ImageBuffer', 48: 'ImageMSArray', 49: 'StorageImageExtendedFormats', 50: 'ImageQuery',
        51: 'DerivativeControl', 52: 'InterpolationFunction', 54: 'GeometryStreams', 4427: 'DrawParameters', 9: 'Float16', 10: 'Float64', 11: 'Int64', 12: 'Int64Atomics', 22: 'Int16', 39: 'Int8', 32: 'ClipDistance', 33: 'CullDistance', 53: 'TransformFeedback',
        55: 'StorageImageReadWithoutFormat', 56: 'StorageImageWriteWithoutFormat', 57: 'MultiViewport', 61: 'GroupNonUniform', 62: 'GroupNonUniformVote',
        63: 'GroupNonUniformArithmetic', 64: 'GroupNonUniformBallot', 65: 'GroupNonUniformShuffle', 66: 'GroupNonUniformShuffleRelative', 67: 'GroupNonUniformClustered',
        68: 'GroupNonUniformQuad', 4423: 'SubgroupBallotKHR', 4431: 'SubgroupVoteKHR', 5251: 'GeometryShaderPassthroughNV', 5254: 'ShaderViewportIndexLayerEXT',
        5255: 'ShaderViewportMaskNV', 5347: 'PhysicalStorageBufferAddresses', 5363: 'FragmentShaderSampleInterlockEXT', 5372: 'FragmentShaderShadingRateInterlockEXT',
        5378: 'FragmentShaderPixelInterlockEXT', 5379: 'DemoteToHelperInvocation', 6022: 'CooperativeMatrixKHR', 6033: 'AtomicFloat32AddEXT',
        5016: 'Int64ImageEXT', 5013: 'ImageGatherBiasLodAMD', 5568: 'IntegerFunctions2INTEL', 5283: 'MeshShadingEXT', 5284: 'FragmentBarycentricKHR'}


def string_at(words, i):
    """A nul-terminated literal string starting at words[i] → (text, index of the word after it)"""
    b = struct.pack('<%dI' % (len(words) - i), *words[i:]); n = b.find(0)
    return (b.decode('utf-8', 'replace'), len(words)) if n < 0 else (b[:n].decode('utf-8', 'replace'), i + n // 4 + 1)


def lit_string(text):
    b = text.encode() + b'\0'
    b += b'\0' * (-len(b) % 4)
    return list(struct.unpack('<%dI' % (len(b) // 4), b))


class Module:
    def __init__(self, data):
        if len(data) % 4 or len(data) < 20: raise ValueError('not a SPIR-V module (length)')
        w = list(struct.unpack('<%dI' % (len(data) // 4), data))
        if w[0] != MAGIC: raise ValueError('not a SPIR-V module (magic)')
        self.header, self.ins, i = w[:5], [], 5
        add, end = self.ins.append, len(w)
        while i < end:
            j = i + (w[i] >> 16)
            if j == i or j > end: raise ValueError('malformed SPIR-V instruction at word %d' % i)
            add(w[i:j]); i = j
        self.index()

    def index(self):
        self.names, self.decos, self.types, self.consts, self.vars, self.caps, self.exts = {}, {}, {}, {}, {}, [], []
        self.entry = None; self.modes = []
        k = 0
        for k, x in enumerate(self.ins):   # the declarations; after the first OpFunction only the functions' own variables are left to find
            op = x[0] & 0xffff
            if op == OP_FUNCTION: break
            if op == OP_NAME: self.names[x[1]] = string_at(x, 2)[0]
            elif op == OP_DECORATE: self.decos.setdefault(x[1], {})[x[2]] = x[3:]
            elif op == OP_CAPABILITY: self.caps.append(x[1])
            elif op == OP_EXTENSION: self.exts.append(string_at(x, 1)[0])
            elif op == OP_ENTRY_POINT: self.entry = x
            elif op == OP_EXECUTION_MODE: self.modes.append(x[2:])
            elif 19 <= op <= 39: self.types[x[1]] = x
            elif op == OP_CONSTANT: self.consts[x[2]] = (x[1], x[3:])
            elif op == OP_VARIABLE and len(x) >= 4: self.vars[x[2]] = (x[1], x[3])
        self.vars.update([(x[2], (x[1], x[3])) for x in self.ins[k:] if x[0] in VARIABLE_HEADS])

    def data(self):
        w = array.array('I', self.header); w.extend(itertools.chain.from_iterable(self.ins))
        if sys.byteorder != 'little': w.byteswap()
        return w.tobytes()

    def opcodes(self):
        """The opcodes the module uses: most rewrites need one that few shaders have, and this asks for all of them in one pass at C speed"""
        return {h & 0xffff for h in set(map(operator.itemgetter(0), self.ins))}

    def first_function(self):
        """The index in ins of the first function: everything before it is declarations (names, decorations, types, constants, global variables)"""
        return next((k for k, x in enumerate(self.ins) if x[0] & 0xffff == OP_FUNCTION), len(self.ins))

    def function_ranges(self):
        """[(index of OpFunction, index of its OpFunctionEnd)] in order (the first words searched at C speed)"""
        heads, out, k = list(map(operator.itemgetter(0), self.ins)), [], 0
        for _ in range(heads.count(FUNCTION_HEAD)):
            a = heads.index(FUNCTION_HEAD, k); k = heads.index(FUNCTION_END_HEAD, a); out.append((a, k))
        return out

    def new_id(self):
        i = self.header[3]; self.header[3] += 1; return i

    @property
    def model(self): return EXEC_MODELS.get(self.entry[1]) if self.entry else None

    def interface(self):
        _, k = string_at(self.entry, 3)
        return self.entry[k:]

    def op(self, ident): return self.types[ident][0] & 0xffff if ident in self.types else None

    def pointee(self, ptr):   # OpTypePointer → (storage class, type)
        t = self.types[ptr]; return t[2], t[3]

    def strip_arrays(self, t):
        """(element type, descriptor count): count 0 for a runtime array"""
        count = 1
        while self.op(t) in (OP_TYPE_ARRAY, OP_TYPE_RUNTIME_ARRAY):
            x = self.types[t]
            if self.op(t) == OP_TYPE_RUNTIME_ARRAY: count = 0; t = x[2]; continue
            n = self.consts.get(x[3], (0, [0]))[1][0]
            count *= n; t = x[2]
        return t, count

    def int_type(self, t):   # (width, signed) of an OpTypeInt, or None
        x = self.types.get(t)
        return (x[2], x[3]) if x and x[0] & 0xffff == OP_TYPE_INT else None

    def scalar_of(self, t):   # the component type of a scalar or vector
        return self.types[t][2] if self.op(t) == OP_TYPE_VECTOR else t

    def find_type(self, op, *operands):
        for i, x in self.types.items():
            if x[0] & 0xffff == op and x[2:] == list(operands): return i
        return None

    def add_type(self, op, *operands):
        """An existing type with these operands, or a new one placed after the last type / constant declaration"""
        i = self.find_type(op, *operands)
        if i is not None: return i
        i = self.new_id(); x = [(2 + len(operands)) << 16 | op, i, *operands]
        self._insert_decl(x); self.types[i] = x
        return i

    def add_const(self, ty, value):
        for i, (t, v) in self.consts.items():
            if t == ty and v == [value]: return i
        i = self.new_id(); x = [4 << 16 | OP_CONSTANT, ty, i, value]
        self._insert_decl(x); self.consts[i] = (ty, [value])
        return i

    def _insert_decl(self, x):   # after the last type, constant or global variable: before the first function
        at = next(k for k, y in enumerate(self.ins) if y[0] & 0xffff == OP_FUNCTION)
        self.ins.insert(at, x)

    def resources(self):
        """Descriptor variables → [{id, name, set, binding, desc, count, dim, rw}] in declaration order"""
        out = []
        for vid, (ptr, sc) in self.vars.items():
            d = self.decos.get(vid, {})
            if DEC_BINDING not in d: continue
            _, t = self.pointee(ptr)
            elem, count = self.strip_arrays(t)
            e = {'id': vid, 'name': self.names.get(vid, ''), 'set': d.get(DEC_SET, [0])[0], 'binding': d[DEC_BINDING][0], 'count': count, 'dim': None}
            eop = self.op(elem)
            if sc == SC_UNIFORM and self.op(elem) == OP_TYPE_STRUCT:
                e['desc'] = VK_STORAGE_BUFFER if DEC_BUFFER_BLOCK in self.decos.get(elem, {}) else VK_UNIFORM_BUFFER
            elif sc == SC_STORAGE_BUFFER: e['desc'] = VK_STORAGE_BUFFER
            elif sc == SC_UNIFORM_CONSTANT:
                if eop == OP_TYPE_SAMPLER: e['desc'] = VK_SAMPLER
                else:
                    img = self.types[elem][2] if eop == OP_TYPE_SAMPLED_IMAGE else elem
                    if self.op(img) != OP_TYPE_IMAGE: raise ValueError(f'resource {e["name"]}: type {eop} is not an image, sampler or block')
                    _, _, sampled_t, dim, depth, arrayed, ms, sampled = self.types[img][:8]
                    e['dim'] = {'dim': dim, 'depth': depth == 1, 'array': bool(arrayed), 'ms': bool(ms), 'type': self.int_type(sampled_t)}
                    if eop == OP_TYPE_SAMPLED_IMAGE: e['desc'] = VK_COMBINED
                    elif sampled == 2: e['desc'] = VK_STORAGE_TEXEL if dim == DIM_BUFFER else VK_STORAGE_IMAGE
                    else: e['desc'] = VK_UNIFORM_TEXEL if dim == DIM_BUFFER else VK_SAMPLED_IMAGE
            else: raise ValueError(f'resource {e["name"]}: storage class {sc}')
            out.append(e)
        return out

    def set_binding(self, vid, s, b):
        for x in self.ins:
            op = x[0] & 0xffff
            if op == OP_DECORATE:
                if x[1] == vid:
                    if x[2] == DEC_SET: x[3] = s
                    elif x[2] == DEC_BINDING: x[3] = b
            elif op == OP_FUNCTION: break   # (decorations come before the first function)
        d = self.decos.setdefault(vid, {})
        if DEC_SET not in d:   # a resource without a set decoration is in set 0: give it its set explicitly
            at = next(k for k, y in enumerate(self.ins) if y[0] & 0xffff == OP_DECORATE and y[1] == vid)
            self.ins.insert(at, [4 << 16 | OP_DECORATE, vid, DEC_SET, s])
        d[DEC_SET] = [s]; d[DEC_BINDING] = [b]

    def io(self, sc):
        """Location-decorated Input / Output variables of the entry point → {location: (variable, value type)}"""
        out = {}
        for vid in self.interface():
            ptr, c = self.vars.get(vid, (None, None))
            if c != sc: continue
            d = self.decos.get(vid, {})
            if DEC_LOCATION in d: out[d[DEC_LOCATION][0]] = (vid, self.pointee(ptr)[1])
        return out

    def builtin_var(self, sc, builtin):
        """(variable, member index or None) of a builtin in the interface: a variable decorated with it, or a block member"""
        for vid in self.interface():
            ptr, c = self.vars.get(vid, (None, None))
            if c != sc: continue
            if self.decos.get(vid, {}).get(DEC_BUILTIN) == [builtin]: return vid, None
            t = self.pointee(ptr)[1]
            for x in self.ins:
                if x[0] & 0xffff == OP_MEMBER_DECORATE and x[1] == t and x[3] == DEC_BUILTIN and x[4] == builtin: return vid, x[2]
        return None, None

    def entry_function(self): return self.entry[2]

    def function_range(self, fid):   # (index of OpFunction, index of OpFunctionEnd)
        for a, e in self.function_ranges():
            if self.ins[a][2] == fid: return a, e
        raise ValueError(f'no function {fid}')

    def uses_of(self, ids):
        """uses() of the ids in the set ids alone, as instructions: a rewrite may insert and remove others while it holds them. (One disjointness test an instruction:
        the map of every id was most of row_fetch_buffers' time)"""
        u, apart = {}, ids.isdisjoint
        for x in self.ins:
            if apart(x): continue
            for v in x[1:]:
                if v in ids: u.setdefault(v, []).append(x)
        return u

    def uses(self):
        """id → [instruction indices that take it as an operand] (operand positions are not decoded: a literal equal to an id counts too, which only widens the search)"""
        u = {}
        for k, x in enumerate(self.ins):
            for v in x[1:]: u.setdefault(v, []).append(k)
        return u


def pool_ubo_textures(m, push_bank=None):
    """BindlessToArray lowers a dynamic guest UBO handle to min(2 * vec + (lane >> 1), 31). That table
    covers only 256 bytes. Recover the original vec4 and lane from that expression and read the handle
    at its actual address, even when it is in the high word. Leave every other descriptor form alone."""
    GLSL_UMIN = 38
    tables = {}
    for r in m.resources():
        match = re.fullmatch(r'([a-z]+)_t\w*?_cb(\d+)_([0-9A-F]+)', r['name'])
        if not match or r['desc'] != VK_COMBINED or r['count'] != 32 or r['dim']['dim'] == DIM_BUFFER:
            continue
        stage, slots, handle = match[1], int(match[2]), int(match[3], 16)
        bank, sampler_bank = slots & 0xffff, (slots >> 16) - 1
        if (not 3 <= bank <= 16 and bank != push_bank) or handle & 0x3fff:
            continue
        split = handle >> 28 == 1 and (sampler_bank in (2, push_bank) or 3 <= sampler_bank <= 16)
        if not (split or (handle == 0 and slots == bank)):
            continue
        tables[r['id']] = (stage, bank, sampler_bank if split else None, (handle >> 14) & 0x3fff)
    if not tables:
        return 0

    # Match the two operands of the original LDC, not just its clamped quotient. A constant-base
    # optimization and other index expressions need their own proof before they can be rewritten.
    ops = {x[2]: x for x in m.ins if (x[0] & 0xffff) in (OP_BITCAST, OP_EXT_INST, OP_IADD, OP_SHR_LOGICAL, OP_SHL_LOGICAL)}
    glsl = {x[1] for x in m.ins if (x[0] & 0xffff) == OP_EXT_INST_IMPORT and string_at(x, 2)[0] == 'GLSL.std.450'}
    def uncast(i):
        while i in ops and (ops[i][0] & 0xffff) == OP_BITCAST:
            i = ops[i][3]
        return i
    def ldc(index):
        clamp = ops.get(uncast(index), ())
        if len(clamp) != 7 or clamp[0] & 0xffff != OP_EXT_INST or clamp[3] not in glsl or clamp[4] != GLSL_UMIN or m.consts.get(clamp[6], (0, []))[1] != [31]:
            return None
        add = ops.get(uncast(clamp[5]), ())
        if len(add) != 5 or add[0] & 0xffff != OP_IADD:
            return None
        left, right = (ops.get(uncast(v), ()) for v in add[3:])
        if len(left) == len(right) == 5 and left[0] & 0xffff == OP_SHL_LOGICAL and right[0] & 0xffff == OP_SHR_LOGICAL and all(m.consts.get(x[4], (0, []))[1] == [1] for x in (left, right)):
            return left[3], right[3]
    uses = m.uses()
    def literal_reference(x, ident):
        op = x[0] & 0xffff
        # Type declarations cannot consume a descriptor pointer value. In particular,
        # the Workgroup storage class in OpTypePointer can look like a use of ID 4.
        return (OP_TYPE_VOID <= op <= OP_TYPE_POINTER
                or op in (OP_CONSTANT, OP_CAPABILITY, OP_EXTENSION, OP_NAME, OP_MEMBER_DECORATE, OP_EXECUTION_MODE)
                or (op == OP_EXT_INST and ident not in x[5:])
                or (op == OP_COMPOSITE_EXTRACT and x[3] != ident))
    loads = {}
    for var in tables:
        accesses = []
        for k in uses[var]:
            x = m.ins[k]
            op = x[0] & 0xffff
            if op in (OP_DECORATE, OP_VARIABLE, OP_ENTRY_POINT) or literal_reference(x, var):
                continue
            if op not in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) or len(x) != 5 or x[3] != var:
                break
            addr = ldc(x[4])
            readers = [m.ins[j] for j in uses[x[2]] if m.ins[j] is not x and (m.ins[j][0] & 0xffff) != OP_DECORATE and not literal_reference(m.ins[j], x[2])]
            if not addr or not readers or any(len(y) != 4 or y[0] & 0xffff != OP_LOAD or y[3] != x[2] for y in readers):
                break
            accesses.append((x, readers, addr))
        else:
            if accesses:
                loads[var] = accesses
    if not loads:
        return 0

    def ins(op, *args):
        return [(1 + len(args)) << 16 | op, *args]
    names, decs = [], []
    pools, cb = {}, {}
    uint = m.add_type(OP_TYPE_INT, 32, 0)
    f32 = m.add_type(OP_TYPE_FLOAT, 32)
    uptr = m.add_type(OP_TYPE_POINTER, SC_UNIFORM, f32)
    names_to_id = {r['name']: r['id'] for r in m.resources() if r['desc'] == VK_UNIFORM_BUFFER}
    next_binding = max(r['binding'] for r in m.resources()) + 1
    def declare(name, ptr, sc):
        nonlocal next_binding
        v = m.new_id()
        m._insert_decl(ins(OP_VARIABLE, ptr, v, sc))
        names.append(ins(OP_NAME, v, *lit_string(name)))
        decs.extend([ins(OP_DECORATE, v, DEC_SET, 0), ins(OP_DECORATE, v, DEC_BINDING, next_binding)])
        next_binding += 1
        if m.header[1] >= 0x10400:
            m.entry.append(v)
            m.entry[0] += 1 << 16
        return v
    block_ptr = None
    def buffer(stage, bank):
        nonlocal block_ptr
        name = f'{stage}_c{bank}'
        if name in names_to_id:
            return names_to_id[name]
        if name not in cb:
            # The original LDC may have been the only use of this bank. Declare the translator's standard
            # 64 KiB vec4 bank. Its descriptor reads the game's registered range.
            if block_ptr is None:
                vec = m.add_type(OP_TYPE_VECTOR, f32, 4)
                arr, block = m.new_id(), m.new_id()
                m._insert_decl(ins(OP_TYPE_ARRAY, arr, vec, m.add_const(uint, 4096)))
                m._insert_decl(ins(OP_TYPE_STRUCT, block, arr))
                decs.extend([ins(OP_DECORATE, arr, 6, 16), ins(OP_DECORATE, block, DEC_BLOCK), ins(OP_MEMBER_DECORATE, block, 0, 35, 0)])
                block_ptr = m.add_type(OP_TYPE_POINTER, SC_UNIFORM, block)
            cb[name] = declare(name, block_ptr, SC_UNIFORM)
        return cb[name]
    def pool(stage, ty):
        if ty not in pools:
            ptr = m.add_type(OP_TYPE_POINTER, SC_UNIFORM_CONSTANT, m.add_type(OP_TYPE_RUNTIME_ARRAY, ty))
            kind = 's' if m.op(ty) == OP_TYPE_SAMPLER else 't'
            pools[ty] = declare(f'{stage}_{kind}{ty}_cb0_40000000', ptr, SC_UNIFORM_CONSTANT)
        return pools[ty]
    zero, mask, shift = (m.add_const(uint, x) for x in (0, 0xfffff, 20))
    sampler = m.add_type(OP_TYPE_SAMPLER)
    removed, replace = set(loads), {}
    for var, accesses in loads.items():
        stage, bank, sbank, word = tables[var]
        combined, _ = m.strip_arrays(m.pointee(m.vars[var][0])[1])
        image = m.types[combined][2]
        for ac, readers, (vec, lane) in accesses:
            removed.add(ac[2])
            for reader in readers:
                block = []
                def emit(op, ty, *args):
                    ident = m.new_id()
                    block.append(ins(op, ty, ident, *args))
                    return ident
                def read(ubo, row, component):
                    ptr = emit(OP_ACCESS_CHAIN, uptr, ubo, zero, row, component)
                    return emit(OP_BITCAST, uint, emit(OP_LOAD, f32, ptr))
                h = read(buffer(stage, bank), vec, lane)
                if sbank is not None:
                    sh = read(buffer(stage, sbank), m.add_const(uint, word // 4), m.add_const(uint, word % 4))
                    h = emit(OP_BITWISE_OR, uint, h, sh)  # guest texture and sampler words are ORed before splitting
                def fetch(ty, index):
                    ptr = emit(OP_ACCESS_CHAIN, m.add_type(OP_TYPE_POINTER, SC_UNIFORM_CONSTANT, ty), pool(stage, ty), index)
                    return emit(OP_LOAD, ty, ptr)
                tex = fetch(image, emit(OP_BITWISE_AND, uint, h, mask))
                smp = fetch(sampler, emit(OP_SHR_LOGICAL, uint, h, shift))
                block.append(ins(OP_SAMPLED_IMAGE, combined, reader[2], tex, smp))
                replace[id(reader)] = block
    def keep(x):
        op = x[0] & 0xffff
        return not ((op in (OP_NAME, OP_DECORATE) and x[1] in removed) or
                    (op in (OP_VARIABLE, OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and x[2] in removed))
    if m.header[1] >= 0x10400:
        _, pos = string_at(m.entry, 3)
        m.entry[pos:] = [v for v in m.entry[pos:] if v not in removed]
        m.entry[0] = len(m.entry) << 16 | OP_ENTRY_POINT
    m.ins = [y for x in m.ins if keep(x) for y in replace.get(id(x), (x,))]
    i = next(i for i, x in enumerate(m.ins) if x[0] & 0xffff in (OP_DECORATE, OP_MEMBER_DECORATE) or 19 <= x[0] & 0xffff <= 39)
    m.ins[i:i] = names
    i = next(i for i, x in enumerate(m.ins) if 19 <= x[0] & 0xffff <= 39)
    m.ins[i:i] = decs
    i = next(i for i, x in enumerate(m.ins) if x[0] & 0xffff != OP_CAPABILITY)
    if 5302 not in m.caps: m.ins.insert(i, ins(OP_CAPABILITY, 5302))  # RuntimeDescriptorArray
    if 'SPV_EXT_descriptor_indexing' not in m.exts:
        i = next(i for i, x in enumerate(m.ins) if x[0] & 0xffff not in (OP_CAPABILITY, OP_EXTENSION))
        m.ins.insert(i, ins(OP_EXTENSION, *lit_string('SPV_EXT_descriptor_indexing')))
    m.index()
    return len(replace)


def nonuniform_arrays(m, readonly_buffers=()):
    """Mark a computed descriptor selection through to the pointer or image the consuming instruction uses."""
    cap_for = {VK_SAMPLER: 5307, VK_COMBINED: 5307, VK_SAMPLED_IMAGE: 5307, VK_STORAGE_IMAGE: 5309,
               VK_UNIFORM_TEXEL: 5311, VK_STORAGE_TEXEL: 5312, VK_UNIFORM_BUFFER: 5306, VK_STORAGE_BUFFER: 5308}
    array_caps, origins = {}, {}
    stable = set(readonly_buffers)
    for r in m.resources():
        sc, ty = m.pointee(m.vars[r['id']][0])
        if r['desc'] == VK_UNIFORM_BUFFER:  # storage buffers require the builder's alias check
            stable.add(r['id'])
        cap = cap_for[r['desc']]
        if r['dim'] and r['dim']['dim'] == 6: cap = 5310  # InputAttachmentArrayNonUniformIndexing
        elif r['desc'] == VK_COMBINED and r['dim']['dim'] == DIM_BUFFER: cap = 5311
        origins[r['id']] = (cap, r['id'])
        while m.op(ty) in (OP_TYPE_ARRAY, OP_TYPE_RUNTIME_ARRAY):
            array_caps[sc, ty] = cap
            ty = m.types[ty][2]
    if not array_caps and not any(x[0] & 0xffff in (OP_SELECT, OP_PHI) and m.op(x[1]) == OP_TYPE_POINTER for x in m.ins): return 0

    # A stable pointer includes its address: a varying subscript into a read-only buffer still varies.
    stable.update(v for v, (_, sc) in m.vars.items() if sc == SC_PUSH_CONSTANT)
    glsl = {x[1] for x in m.ins if x[0] & 0xffff == OP_EXT_INST_IMPORT and string_at(x, 2)[0] == 'GLSL.std.450'}
    uniform = set()
    chain_ops = (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_PTR_ACCESS_CHAIN, 70)  # OpInBoundsPtrAccessChain
    resources = (OP_TYPE_SAMPLER, OP_TYPE_IMAGE, OP_TYPE_SAMPLED_IMAGE)
    ptr_types = {v: ptr for v, (ptr, _) in m.vars.items()}
    # Phi inputs can be defined later in the module. Collect edges, then propagate to a fixed point.
    users = collections.defaultdict(list)
    parents, merges, varying_flow = {}, [], set()
    function = None
    indices, derived, caps = set(), set(), set()
    for x in m.ins:
        op = x[0] & 0xffff
        if op == OP_FUNCTION: function = x[2]
        elif op in (OP_BRANCH_CONDITIONAL, OP_SWITCH):
            if x[1] not in uniform: varying_flow.add(function)
        elif op in chain_ops:
            if x[3] in stable and all(i in uniform for i in x[4:]): stable.add(x[2])
            ptr_types[x[2]] = x[1]
            users[x[3]].append(x[2])
            parents[x[2]] = (x[3],)
            ptr = ptr_types.get(x[3])
            if ptr is None: continue
            sc, ty = m.pointee(ptr)
            subscripts = []
            for i in x[5:] if op in (OP_PTR_ACCESS_CHAIN, 70) else x[4:]:
                if (sc, ty) not in array_caps: break  # remaining indices address data inside one buffer
                subscripts.append(i)
                origins[x[2]] = (array_caps[sc, ty], x[3], *subscripts)
                if i not in uniform:
                    indices.add(i)
                    derived.add(x[2])
                    caps.add(array_caps[sc, ty])
                ty = m.types[ty][2]
        elif op in (OP_SELECT, OP_COPY_OBJECT, OP_PHI) and m.op(x[1]) == OP_TYPE_POINTER:
            ptr_types[x[2]] = x[1]
            parents[x[2]] = x[4:] if op == OP_SELECT else x[3::2] if op == OP_PHI else x[3:]
            if (op == OP_PHI or (op == OP_SELECT and x[3] not in uniform)) and len(set(parents[x[2]])) > 1:
                merges.append((x[2], function if op == OP_PHI else None))
            for v in parents[x[2]]:
                users[v].append(x[2])
            if op == OP_COPY_OBJECT and x[3] in stable: stable.add(x[2])
        elif op == OP_LOAD:
            if m.op(x[1]) in resources: users[x[3]].append(x[2])
            elif x[3] in stable and len(x) == 4: uniform.add(x[2])
        elif op in (OP_IMAGE, OP_IMAGE_TEXEL_POINTER, OP_SAMPLED_IMAGE) or (op == OP_COPY_OBJECT and m.op(x[1]) in resources):
            users[x[3]].append(x[2])
            if op == OP_SAMPLED_IMAGE: users[x[4]].append(x[2])
        elif 41 <= op <= 46 or 48 <= op <= 52:  # ordinary and specialization constants
            uniform.add(x[2])
        elif op == OP_COMPOSITE_EXTRACT:
            if x[3] in uniform: uniform.add(x[2])  # remaining operands are literal component indices
        elif op == OP_EXT_INST and x[3] in glsl and 37 <= x[4] <= 45:  # min, max, clamp
            if all(i in uniform for i in x[5:]): uniform.add(x[2])
        elif op in (77, 80, OP_COPY_OBJECT, OP_BITCAST) or 109 <= op <= 116 or 126 <= op <= 152 or 154 <= op <= 191 or 194 <= op <= 205:
            # Vector extraction/construction, conversions, arithmetic, comparisons, select and bit operations.
            if all(i in uniform for i in x[3:]): uniform.add(x[2])
    # Trace the descriptor selected by each incoming pointer, ignoring offsets within a buffer.
    # A phi can take a back edge. Stop at already visited pointers or a descriptor subscript.
    for merge, phi_function in merges:
        if phi_function is not None and phi_function not in varying_flow: continue
        choices, seen, pending = set(), set(), list(parents[merge])
        while pending:
            v = pending.pop()
            if v in seen: continue
            seen.add(v)
            if v in origins: choices.add(origins[v])
            else: pending.extend(parents.get(v, ()))
        if len(choices) > 1:
            derived.add(merge)
            caps.update(choice[0] for choice in choices)
    if not caps: return 0
    todo = list(derived)
    while todo:
        for v in users.get(todo.pop(), ()):
            if v not in derived:
                derived.add(v)
                todo.append(v)
    marked = sorted(v for v in indices | derived if DEC_NON_UNIFORM not in m.decos.get(v, {}))
    caps = sorted((caps | {5301}) - set(m.caps))
    i = next(i for i, x in enumerate(m.ins) if x[0] & 0xffff != OP_CAPABILITY)
    m.ins[i:i] = [[2 << 16 | OP_CAPABILITY, c] for c in caps]
    if m.header[1] < 0x10500 and 'SPV_EXT_descriptor_indexing' not in m.exts:
        ext = lit_string('SPV_EXT_descriptor_indexing')
        m.ins.insert(i + len(caps), [(1 + len(ext)) << 16 | OP_EXTENSION, *ext])
    i = next(i for i, x in enumerate(m.ins) if 19 <= x[0] & 0xffff <= 39)
    m.ins[i:i] = [[3 << 16 | OP_DECORATE, v, DEC_NON_UNIFORM] for v in marked]
    m.index()
    return len(marked)


def defined_id(x):
    """The result id of an instruction with a result type (or a type / label), else None: [opcode, type, result, ...] for most"""
    op = x[0] & 0xffff
    if 19 <= op <= 39 or op in (OP_LABEL, OP_EXT_INST_IMPORT): return x[1]
    if op in (OP_LOAD, OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_COMPOSITE_EXTRACT, OP_COPY_OBJECT, OP_BITCAST, OP_VARIABLE, OP_CONSTANT, OP_CONSTANT_COMPOSITE): return x[2]
    return None


def first_block_insert_point(m, fid):
    """The index in m.ins right after the entry function's first label and its OpVariable declarations"""
    a, _ = m.function_range(fid)
    k = next(k for k in range(a, len(m.ins)) if m.ins[k][0] & 0xffff == OP_LABEL) + 1
    while m.ins[k][0] & 0xffff == OP_VARIABLE: k += 1
    return k


def vec4_const(m, f32, vals):
    vt = m.add_type(OP_TYPE_VECTOR, f32, 4)
    ids = [m.add_const(f32, struct.unpack('<I', struct.pack('<f', v))[0]) for v in vals]
    for i, x in enumerate(m.ins):
        if x[0] & 0xffff == OP_CONSTANT_COMPOSITE and x[1] == vt and x[3:] == ids: return x[2]
    c = m.new_id(); m._insert_decl([7 << 16 | OP_CONSTANT_COMPOSITE, vt, c, *ids])
    return c


PER_VERTEX_BASE = 64   # Ryujinx Declarations.cs PerVertexLocationBase: input k (= 3 * attribute + vertex) of LDTRAM is at Location 64 + k, named dm_pv<attribute>_<vertex>


def per_vertex_inputs(m):
    """350: a pixel shader's reads of an attribute as each vertex of the triangle holds it (LDTRAM, InstEmitAmpereMem.cs ALdTram), with the barycentric weights (BaryCoordKHR) it
    combines them by. The translator gives each (attribute L, vertex v) a flat vec4 input of its own at Location 64 + 3 L + v, which only the Mac's rewrite turns into Metal's
    vertex_value (dmsh_rewrite.per_vertex); on Vulkan they stayed there, past every driver's output locations (Qualcomm's: 32), and pipeline creation failed (Resident Evil 4,
    -13: six pipelines of its first scene; 7,225 of its 18,248 pixel shaders read a vertex's attribute). Vulkan's exact form, PerVertexKHR, needs
    VK_KHR_fragment_shader_barycentric, which Qualcomm's driver does not have (SM8750, its 2026 driver: vka_dev.c logs it); the library is one for every device. So each attribute
    becomes the ordinary interpolated input at Location L, which the vertex shader's output L feeds, every vertex's read giving it, and the weights the constant (1/3, 1/3, 1/3):
    the weighted sum the shader forms, sum of w_v * a_v, is then exactly the interpolated attribute. A use that is not linear in the vertices' values (their minimum, a
    provoking-vertex choice) gets the interpolated value instead: a workaround for the driver limit, open where a game needs the exact values. An attribute L that the shader
    also reads interpolated reads that same input. -> the attributes rewritten"""
    OP_NAME_, OP_DECORATE_, OP_ACCESS_CHAIN_, OP_IN_BOUNDS_, OP_TYPE_POINTER_, OP_TYPE_FLOAT_ = 5, 71, 65, 66, 32, 22
    DEC_LOCATION_, DEC_FLAT, DEC_BUILTIN_, BUILTIN_BARY, BUILTIN_BARY_NOPERSP, SC_INPUT_, SC_PRIVATE_ = 30, 14, 11, 5286, 5287, 1, 6
    if m.model != 'ps': return []
    ins = m.io(SC_INPUT_)
    groups = {}
    for loc, (v, t) in ins.items():
        if loc >= PER_VERTEX_BASE and m.names.get(v, '').startswith('dm_pv'): groups.setdefault((loc - PER_VERTEX_BASE) // 3, {})[(loc - PER_VERTEX_BASE) % 3] = (v, t)
    groups = {a: g for a, g in groups.items() if a < PER_VERTEX_BASE}
    old = {}   # old per-vertex variable -> the input it reads now
    new_vars = []
    for a, g in sorted(groups.items()):
        if a in ins: nv = ins[a][0]   # the shader reads the attribute interpolated too: that input
        else:
            vt = next(iter(g.values()))[1]
            pin = m.add_type(OP_TYPE_POINTER_, SC_INPUT_, vt)
            nv = m.new_id(); m._insert_decl([4 << 16 | OP_VARIABLE, pin, nv, SC_INPUT_]); m.vars[nv] = (pin, SC_INPUT_)
            at = next(k for k, y in enumerate(m.ins) if y[0] & 0xffff == OP_DECORATE_)
            name = lit_string(f'dm_vertexattr{a}')
            m.ins[at:at] = [[(2 + len(name)) << 16 | OP_NAME_, nv, *name], [4 << 16 | OP_DECORATE_, nv, DEC_LOCATION_, a]]
            new_vars.append(nv)
        for ov, _ in g.values(): old[ov] = nv
    bary = {vid for vid in m.interface() if m.vars.get(vid, (0, 0))[1] == SC_INPUT_ and m.decos.get(vid, {}).get(DEC_BUILTIN_) in ([BUILTIN_BARY], [BUILTIN_BARY_NOPERSP])}
    if not old and not bary: return []
    priv = {}   # Input pointer type -> Private pointer type, for the weights' variable and its chains
    def private_ptr(pt):
        if pt not in priv: priv[pt] = m.add_type(OP_TYPE_POINTER_, SC_PRIVATE_, m.pointee(pt)[1])
        return priv[pt]
    third = None
    if bary:
        f32 = m.find_type(OP_TYPE_FLOAT_, 32) or m.add_type(OP_TYPE_FLOAT_, 32)
        v3 = m.add_type(OP_TYPE_VECTOR, f32, 3)
        k = m.add_const(f32, struct.unpack('<I', struct.pack('<f', 1.0 / 3.0))[0])
        third = m.new_id(); m._insert_decl([6 << 16 | OP_CONSTANT_COMPOSITE, v3, third, k, k, k])
        for vid in bary: private_ptr(m.vars[vid][0])
        reach = set(bary)   # every chain's pointer type made before the walk below: add_type inserts into m.ins, which the walk must not see change
        for x in list(m.ins):
            if x[0] & 0xffff in (OP_ACCESS_CHAIN_, OP_IN_BOUNDS_) and x[3] in reach: reach.add(x[2]); private_ptr(x[1])
    out, moved, chains = [], [], set(bary)
    for x in m.ins:
        op = x[0] & 0xffff
        if op == OP_VARIABLE and len(x) >= 4 and x[2] in old: continue
        if op in (OP_NAME_, OP_DECORATE_) and x[1] in old: continue
        if op == OP_DECORATE_ and x[1] in bary and x[2] == DEC_BUILTIN_: continue
        if op == OP_VARIABLE and len(x) >= 4 and x[2] in bary:   # the weights: a private variable holding (1/3, 1/3, 1/3), declared after its new types
            moved.append([5 << 16 | OP_VARIABLE, private_ptr(x[1]), x[2], SC_PRIVATE_, third]); continue
        if op in (OP_ACCESS_CHAIN_, OP_IN_BOUNDS_):
            if x[3] in old: x = [x[0], x[1], x[2], old[x[3]], *x[4:]]   # each old variable was one vertex's vec4: the same indices into the interpolated input
            elif x[3] in chains: chains.add(x[2]); x = [x[0], private_ptr(x[1]), *x[2:]]
        elif op == OP_LOAD and x[3] in old: x = [x[0], x[1], x[2], old[x[3]], *x[4:]]
        out.append(x)
    m.ins = out
    for x in moved: m._insert_decl(x)
    # no BaryCoordKHR or PerVertexKHR is left: the capability and extension go too, or a device without them refuses the module
    m.ins = [x for x in m.ins if not (x[0] & 0xffff == OP_CAPABILITY and x[1] == 5284) and not (x[0] & 0xffff == OP_EXTENSION and string_at(x, 1)[0] in ('SPV_KHR_fragment_shader_barycentric', 'SPV_NV_fragment_shader_barycentric'))]
    m.index()
    gone = set(old) | bary
    iface = [v for v in m.interface() if v not in gone] + [v for v in new_vars if v not in m.interface()]
    _, k = string_at(m.entry, 3)
    ep = m.entry[:k] + iface; ep[0] = len(ep) << 16 | (ep[0] & 0xffff)
    for i, x in enumerate(m.ins):
        if x is m.entry: m.ins[i] = ep; break
    m.index()
    return sorted(groups)


def per_vertex_native(m):
    """per_vertex_inputs with the weights kept (Cherry pull request 59, for Resident Evil 4's dark scene): LDTRAM's per-vertex inputs (dm_pv<attribute>_<vertex> at Location
    64 + 3 L + v) become PerVertexKHR [3]T arrays at Location L and BaryCoordKHR stays. A device without VK_KHR_fragment_shader_barycentric gets the flat rewrite at load
    (vka_shader.c bary_flatten), which is what per_vertex_inputs makes for every device. If the shader also reads Location L as an interpolated input, that input becomes a
    Private variable set from pv[0..2] * weights (pv[0] when flat), so the location has one declaration. A profile asks for it (shader_vk_per_vertex) -> the attributes rewritten"""
    OP_NAME_, OP_DECORATE_, OP_ACCESS_CHAIN_, OP_IN_BOUNDS_, OP_TYPE_POINTER_, OP_TYPE_FLOAT_ = 5, 71, 65, 66, 32, 22
    OP_VTS = 142   # OpVectorTimesScalar
    DEC_LOCATION_, DEC_FLAT, DEC_NOPERSP, DEC_CENTROID, DEC_SAMPLE = 30, 14, 13, 16, 17
    DEC_BUILTIN_, DEC_PER_VERTEX = 11, 5285
    CAP_BARY, BUILTIN_BARY, BUILTIN_BARY_NOPERSP = 5284, 5286, 5287
    SC_INPUT_, SC_PRIVATE_ = 1, 6
    if m.model != 'ps': return []
    ins = m.io(SC_INPUT_)
    groups = {}
    for loc, (v, t) in ins.items():
        if loc >= PER_VERTEX_BASE and m.names.get(v, '').startswith('dm_pv'):
            groups.setdefault((loc - PER_VERTEX_BASE) // 3, {})[(loc - PER_VERTEX_BASE) % 3] = (v, t)
    groups = {a: g for a, g in groups.items() if a < PER_VERTEX_BASE}
    bary_vars = {vid: m.decos.get(vid, {}).get(DEC_BUILTIN_, [0])[0] for vid in m.interface()
                 if m.vars.get(vid, (0, 0))[1] == SC_INPUT_ and m.decos.get(vid, {}).get(DEC_BUILTIN_) in ([BUILTIN_BARY], [BUILTIN_BARY_NOPERSP])}
    if not groups and not bary_vars: return []

    # Ensure FragmentBarycentricKHR capability and SPV_KHR_fragment_shader_barycentric extension are present.
    if CAP_BARY not in m.caps:
        ci = next((k for k, y in enumerate(m.ins) if y[0] & 0xffff != OP_CAPABILITY), 0)
        m.ins.insert(ci, [2 << 16 | OP_CAPABILITY, CAP_BARY])
        m.caps.append(CAP_BARY)
    ext_name = 'SPV_KHR_fragment_shader_barycentric'
    if ext_name not in m.exts:
        ei = next((k for k, y in enumerate(m.ins) if y[0] & 0xffff not in (OP_CAPABILITY, OP_EXTENSION)), 0)
        ext_w = lit_string(ext_name)
        m.ins.insert(ei, [(1 + len(ext_w)) << 16 | OP_EXTENSION, *ext_w])
        m.exts.append(ext_name)

    u32 = m.find_type(OP_TYPE_INT, 32, 0) or m.add_type(OP_TYPE_INT, 32, 0)
    c_idx = [m.add_const(u32, v) for v in range(3)]
    c_three = m.add_const(u32, 3)

    # Check if any overlapping interpolated float input needs BaryCoordKHR / BaryCoordNoPerspKHR.
    bary_by_bi = {}
    for vid, bi in bary_vars.items(): bary_by_bi.setdefault(bi, vid)
    new_vars = []
    def ensure_bary(bi):
        if bi in bary_by_bi: return bary_by_bi[bi]
        f32 = m.find_type(OP_TYPE_FLOAT_, 32) or m.add_type(OP_TYPE_FLOAT_, 32)
        v3 = m.add_type(OP_TYPE_VECTOR, f32, 3)
        pv3 = m.add_type(OP_TYPE_POINTER_, SC_INPUT_, v3)
        bv = m.new_id(); m._insert_decl([4 << 16 | OP_VARIABLE, pv3, bv, SC_INPUT_]); m.vars[bv] = (pv3, SC_INPUT_)
        at = next(k for k, y in enumerate(m.ins) if y[0] & 0xffff == OP_DECORATE_)
        bname = lit_string('dm_bary_np' if bi == BUILTIN_BARY_NOPERSP else 'dm_bary')
        m.ins[at:at] = [[(2 + len(bname)) << 16 | OP_NAME_, bv, *bname], [4 << 16 | OP_DECORATE_, bv, DEC_BUILTIN_, bi]]
        bary_by_bi[bi] = bv; new_vars.append(bv)
        return bv

    old = {}        # old dm_pv<a>_<v> var id -> (pv_arr_var, vertex_const_id, p_in_vt)
    interp_fix = [] # (iv_var, pv_arr_var, vt, p_in_vt, bary_var_or_None) for Location a also read interpolated
    priv_vars = set()
    for a, g in sorted(groups.items()):
        vt = next(iter(g.values()))[1]
        arr_t = m.add_type(OP_TYPE_ARRAY, vt, c_three)
        p_arr = m.add_type(OP_TYPE_POINTER_, SC_INPUT_, arr_t)
        p_in_vt = m.add_type(OP_TYPE_POINTER_, SC_INPUT_, vt)
        pv = m.new_id(); m._insert_decl([4 << 16 | OP_VARIABLE, p_arr, pv, SC_INPUT_]); m.vars[pv] = (p_arr, SC_INPUT_)
        at = next(k for k, y in enumerate(m.ins) if y[0] & 0xffff == OP_DECORATE_)
        name = lit_string(f'dm_pv{a}')
        m.ins[at:at] = [[(2 + len(name)) << 16 | OP_NAME_, pv, *name],
                        [4 << 16 | OP_DECORATE_, pv, DEC_LOCATION_, a],
                        [3 << 16 | OP_DECORATE_, pv, DEC_PER_VERTEX]]
        new_vars.append(pv)
        for v_idx, (ov, _) in g.items(): old[ov] = (pv, c_idx[v_idx], p_in_vt)
        if a in ins:
            iv, ivt = ins[a]
            if ivt == vt:
                decs = m.decos.get(iv, {})
                is_float = m.op(m.scalar_of(vt)) == OP_TYPE_FLOAT_
                is_flat = DEC_FLAT in decs
                bv = None
                if is_float and not is_flat:
                    bv = ensure_bary(BUILTIN_BARY_NOPERSP if DEC_NOPERSP in decs else BUILTIN_BARY)
                interp_fix.append((iv, pv, vt, p_in_vt, bv))
                priv_vars.add(iv)

    priv_ptr_map = {}
    def private_ptr(pt):
        if pt not in priv_ptr_map: priv_ptr_map[pt] = m.add_type(OP_TYPE_POINTER_, SC_PRIVATE_, m.pointee(pt)[1])
        return priv_ptr_map[pt]

    if priv_vars:
        for vid in priv_vars: private_ptr(m.vars[vid][0])
        reach = set(priv_vars)
        for x in list(m.ins):
            if x[0] & 0xffff in (OP_ACCESS_CHAIN_, OP_IN_BOUNDS_) and x[3] in reach:
                reach.add(x[2]); private_ptr(x[1])

    out, moved, chains = [], [], set(priv_vars)
    for x in m.ins:
        op = x[0] & 0xffff
        if op == OP_VARIABLE and len(x) >= 4 and x[2] in old: continue
        if op in (OP_NAME_, OP_DECORATE_) and x[1] in old: continue
        if op == OP_DECORATE_ and x[1] in priv_vars and x[2] in (DEC_LOCATION_, DEC_FLAT, DEC_NOPERSP, DEC_CENTROID, DEC_SAMPLE): continue
        if op == OP_VARIABLE and len(x) >= 4 and x[2] in priv_vars:
            moved.append([4 << 16 | OP_VARIABLE, private_ptr(x[1]), x[2], SC_PRIVATE_]); continue
        if op in (OP_ACCESS_CHAIN_, OP_IN_BOUNDS_):
            if x[3] in old:
                pv, cv, _ = old[x[3]]
                x = [(len(x) + 1) << 16 | op, x[1], x[2], pv, cv, *x[4:]]
            elif x[3] in chains:
                chains.add(x[2]); x = [x[0], private_ptr(x[1]), *x[2:]]
        elif op == OP_LOAD and x[3] in old:
            pv, cv, p_in_vt = old[x[3]]
            tmp = m.new_id()
            out.append([5 << 16 | OP_ACCESS_CHAIN_, p_in_vt, tmp, pv, cv])
            x = [x[0], x[1], x[2], tmp, *x[4:]]
        out.append(x)
    m.ins = out
    for x in moved: m._insert_decl(x)

    if interp_fix:
        f32 = m.find_type(OP_TYPE_FLOAT_, 32) or m.add_type(OP_TYPE_FLOAT_, 32)
        v3 = m.add_type(OP_TYPE_VECTOR, f32, 3)
        init_ops = []
        bary_loaded = {}
        for iv, pv, vt, p_in_vt, bv in interp_fix:
            if bv is None:
                p0, v0 = m.new_id(), m.new_id()
                init_ops += [[5 << 16 | OP_ACCESS_CHAIN_, p_in_vt, p0, pv, c_idx[0]],
                             [4 << 16 | OP_LOAD, vt, v0, p0],
                             [3 << 16 | OP_STORE, iv, v0]]
            else:
                if bv not in bary_loaded:
                    bl, bx, by, bz = (m.new_id() for _ in range(4))
                    init_ops += [[4 << 16 | OP_LOAD, v3, bl, bv],
                                 [5 << 16 | OP_COMPOSITE_EXTRACT, f32, bx, bl, 0],
                                 [5 << 16 | OP_COMPOSITE_EXTRACT, f32, by, bl, 1],
                                 [5 << 16 | OP_COMPOSITE_EXTRACT, f32, bz, bl, 2]]
                    bary_loaded[bv] = (bx, by, bz)
                bx, by, bz = bary_loaded[bv]
                p0, p1, p2, v0, v1, v2 = (m.new_id() for _ in range(6))
                t0, t1, t2, s01, val = (m.new_id() for _ in range(5))
                mul_op = OP_VTS if m.op(vt) == OP_TYPE_VECTOR else OP_FMUL
                init_ops += [[5 << 16 | OP_ACCESS_CHAIN_, p_in_vt, p0, pv, c_idx[0]],
                             [4 << 16 | OP_LOAD, vt, v0, p0],
                             [5 << 16 | OP_ACCESS_CHAIN_, p_in_vt, p1, pv, c_idx[1]],
                             [4 << 16 | OP_LOAD, vt, v1, p1],
                             [5 << 16 | OP_ACCESS_CHAIN_, p_in_vt, p2, pv, c_idx[2]],
                             [4 << 16 | OP_LOAD, vt, v2, p2],
                             [5 << 16 | mul_op, vt, t0, v0, bx],
                             [5 << 16 | mul_op, vt, t1, v1, by],
                             [5 << 16 | mul_op, vt, t2, v2, bz],
                             [5 << 16 | OP_FADD, vt, s01, t0, t1],
                             [5 << 16 | OP_FADD, vt, val, s01, t2],
                             [3 << 16 | OP_STORE, iv, val]]
        k = first_block_insert_point(m, m.entry_function())
        m.ins[k:k] = init_ops

    m.index()
    gone = set(old) | (priv_vars if m.header[1] < 0x10400 else set())   # before SPIR-V 1.4 an interface lists only inputs and outputs, not the variables made Private above
    cur_iface = m.interface()
    iface = [v for v in cur_iface if v not in gone] + [v for v in new_vars if v not in cur_iface]
    _, k = string_at(m.entry, 3)
    ep = m.entry[:k] + iface; ep[0] = len(ep) << 16 | (ep[0] & 0xffff)
    for i, x in enumerate(m.ins):
        if x is m.entry: m.ins[i] = ep; break
    m.index()
    return sorted(groups)


def init_outputs(m, extra_locations=()):
    """Vertex outputs start as (0, 0, 0, 1) before the body runs, as an unwritten component reads on the hardware (dmsh_build.py vs_init); extra_locations get new
    vec4 outputs holding that value, for paired pixel shaders that read what this shader does not write (vs_pad). → the locations added"""
    outs = m.io(SC_OUTPUT)
    f32 = m.find_type(OP_TYPE_FLOAT, 32)
    if f32 is None: return []
    one = vec4_const(m, f32, (0.0, 0.0, 0.0, 1.0))
    vt = m.find_type(OP_TYPE_VECTOR, f32, 4)
    added = []
    for loc in sorted(set(extra_locations) - set(outs)):
        ptr = m.add_type(OP_TYPE_POINTER, SC_OUTPUT, vt)
        v = m.new_id(); m._insert_decl([4 << 16 | OP_VARIABLE, ptr, v, SC_OUTPUT]); m.vars[v] = (ptr, SC_OUTPUT)
        at = next(k for k, y in enumerate(m.ins) if y[0] & 0xffff == OP_DECORATE)
        m.ins.insert(at, [4 << 16 | OP_DECORATE, v, DEC_LOCATION, loc]); m.decos[v] = {DEC_LOCATION: [loc]}
        name = lit_string(f'dm_pad{loc}'); m.ins.insert(at, [(2 + len(name)) << 16 | OP_NAME, v, *name])
        ep = m.entry; ep.append(v); ep[0] = len(ep) << 16 | OP_ENTRY_POINT
        outs[loc] = (v, vt); added.append(loc)
    k = first_block_insert_point(m, m.entry_function())
    stores = [[3 << 16 | OP_STORE, v, one] for loc, (v, t) in sorted(outs.items()) if t == vt]
    m.ins[k:k] = stores
    return added


def gl_depth(m, spec_id):
    """The GL depth convention (near = -w, NVN's default) under a specialization constant: z' = fma(z, 0.5, w * 0.5) of the position output, selected when the bool
    constant spec_id is true (default false: z as translated, NVN's near = 0), before every return of the entry function or before every vertex a geometry shader emits
    (dmsh_build.py vs_depth, the same arithmetic; there it is a second entry point). → True when the module writes a position"""
    pos, member = m.builtin_var(SC_OUTPUT, BUILTIN_POSITION)
    if pos is None: return False
    f32 = m.find_type(OP_TYPE_FLOAT, 32); vt = m.find_type(OP_TYPE_VECTOR, f32, 4)
    pvec = m.add_type(OP_TYPE_POINTER, SC_OUTPUT, vt)
    half = m.add_const(f32, 0x3f000000)
    i32 = m.find_type(OP_TYPE_INT, 32, 1) or m.add_type(OP_TYPE_INT, 32, 1)
    midx = m.add_const(i32, member) if member is not None else None
    glsl = ensure_glsl(m)
    boolean = m.add_type(OP_TYPE_BOOL)
    spec = m.new_id(); m._insert_decl([3 << 16 | OP_SPEC_CONSTANT_FALSE, boolean, spec])
    at = next(k for k, y in enumerate(m.ins) if y[0] & 0xffff == OP_DECORATE)
    m.ins.insert(at, [4 << 16 | OP_DECORATE, spec, DEC_SPEC_ID, spec_id]); m.decos[spec] = {DEC_SPEC_ID: [spec_id]}
    name = lit_string('dm_gl_depth'); m.ins.insert(next(k for k, y in enumerate(m.ins) if y[0] & 0xffff in (OP_NAME, OP_DECORATE)), [(2 + len(name)) << 16 | OP_NAME, spec, *name])
    a, e = m.function_range(m.entry_function())
    stop = (OP_EMIT_VERTEX, OP_EMIT_STREAM_VERTEX) if m.model == 'gs' else (OP_RETURN, OP_RETURN_VALUE)
    out, n = [], 0
    for k, x in enumerate(m.ins):
        if a < k < e and x[0] & 0xffff in stop:
            p = pos
            if midx is not None: p = m.new_id(); out.append([5 << 16 | OP_ACCESS_CHAIN, pvec, p, pos, midx])
            v, z, w, wh, z2, z3, v2 = (m.new_id() for _ in range(7))
            out += [[4 << 16 | OP_LOAD, vt, v, p], [5 << 16 | OP_COMPOSITE_EXTRACT, f32, z, v, 2], [5 << 16 | OP_COMPOSITE_EXTRACT, f32, w, v, 3],
                    [5 << 16 | OP_FMUL, f32, wh, w, half], [8 << 16 | OP_EXT_INST, f32, z2, glsl, 50, z, half, wh],   # GLSL.std.450 50: Fma
                    [6 << 16 | OP_SELECT, f32, z3, spec, z2, z], [6 << 16 | OP_COMPOSITE_INSERT, vt, v2, z3, v, 2], [3 << 16 | OP_STORE, p, v2]]
            n += 1
        out.append(x)
    m.ins = out
    return n > 0


def value_uses(m, only=None):
    """id → [(instruction, operand position)] for the instructions of function bodies whose operands are ids at known positions (only: a set, for those ids alone)"""
    u = {}
    for x in m.ins if only is None else [x for x in m.ins if not only.isdisjoint(x)]:
        op = x[0] & 0xffff
        if op in (OP_LOAD,): ids = [(3, x[3])]
        elif op == OP_STORE: ids = [(1, x[1]), (2, x[2])]
        elif op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN): ids = [(p, x[p]) for p in range(3, len(x))]
        elif op == OP_COMPOSITE_EXTRACT: ids = [(3, x[3])]
        elif op in (OP_COPY_OBJECT, OP_BITCAST): ids = [(3, x[3])]
        elif op == OP_ENTRY_POINT or op == OP_NAME or op == OP_DECORATE or op == OP_MEMBER_DECORATE: continue
        else: ids = [(p, x[p]) for p in range(1, len(x))]   # conservative: every word may be an id
        for p, v in ids: u.setdefault(v, []).append((x, p))
    return u


def integer_only_inputs(m):
    """Vertex inputs declared float that the shader only uses as integer bits (dmsh_build.py int_inputs, here on the SPIR-V): every value loaded from the input, whole or
    by component, is only bit-cast to an integer type, copied, or stored to a function variable whose loads are such values in turn. → {location: 'uint'}"""
    inputs = {var for var, t in m.io(SC_INPUT).values() if not m.int_type(m.scalar_of(t))}
    if not inputs: return {}
    # the ids the walk below can ask about: the inputs, the pointers into them, their values, copies and components, and the locals those are stored to
    follow = [x for x in m.ins if x[0] & 0xffff in (OP_LOAD, OP_STORE, OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_COPY_OBJECT, OP_COMPOSITE_EXTRACT)]
    ids, n = set(inputs), 0
    while len(ids) != n:   # (again while a pass adds one: a local's load can stand before the store that makes it one of these)
        n = len(ids)
        for x in follow:
            if x[0] & 0xffff == OP_STORE:
                if x[2] in ids: ids.add(x[1])
            elif x[3] in ids: ids.add(x[2])
    u = value_uses(m, ids)
    def int_bits(val, seen):
        if val in seen: return True
        seen.add(val)
        users = u.get(val, [])
        if not users: return False
        for x, p in users:
            op = x[0] & 0xffff
            if op == OP_BITCAST and m.int_type(m.scalar_of(x[1])): continue
            if op in (OP_COPY_OBJECT, OP_COMPOSITE_EXTRACT) and p == 3:
                if not int_bits(x[2], seen): return False
                continue
            if op == OP_STORE and p == 2:   # into a local: its loads must be integer uses too
                var = x[1]
                if m.vars.get(var, (0, None))[1] != SC_FUNCTION: return False
                loads = [y[2] for y, q in u.get(var, []) if y[0] & 0xffff == OP_LOAD and q == 3]
                if any(y[0] & 0xffff not in (OP_LOAD, OP_STORE) for y, _ in u.get(var, [])): return False
                if not all(int_bits(l, seen) for l in loads): return False
                continue
            return False
        return True
    out = {}
    for loc, (var, t) in m.io(SC_INPUT).items():
        if m.int_type(m.scalar_of(t)): continue
        vals, ok = [], True
        for x, p in u.get(var, []):
            op = x[0] & 0xffff
            if op == OP_LOAD and p == 3: vals.append(x[2])
            elif op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and p == 3:
                for y, q in u.get(x[2], []):
                    if y[0] & 0xffff == OP_LOAD and q == 3: vals.append(y[2])
                    else: ok = False
            else: ok = False
        if ok and vals and all(int_bits(v, set()) for v in vals): out[str(loc)] = 'uint'
    return out


def int_outputs(m):
    """Colour outputs (fragment Output locations) some store writes from integer bits (a bit cast of an integer value, whole or through an access chain)"""
    at = {var: loc for loc, (var, _) in m.io(SC_OUTPUT).items()}   # output variable, or a pointer into one → its location
    outs = set(at); casts, stores = set(), []
    for x in m.ins:
        op = x[0] & 0xffff
        if op == OP_BITCAST: casts.add(x[2])   # the translator bit-casts only between integers and floats
        elif op == OP_STORE: stores.append(x)
        elif op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and x[3] in outs: at[x[2]] = at[x[3]]
    return {at[x[1]] for x in stores if x[1] in at and x[2] in casts}


def functions_named(m):
    return {m.names.get(x[2], ''): x[2] for x in m.ins if x[0] & 0xffff == OP_FUNCTION}


def ensure_glsl(m):
    """The GLSL.std.450 import's id, added before OpMemoryModel when the module has none"""
    for x in m.ins:
        if x[0] & 0xffff == OP_EXT_INST_IMPORT and string_at(x, 2)[0] == 'GLSL.std.450': return x[1]
    i = m.new_id(); s = lit_string('GLSL.std.450')
    at = next(k for k, x in enumerate(m.ins) if x[0] & 0xffff == 14)   # OpMemoryModel
    m.ins.insert(at, [(2 + len(s)) << 16 | OP_EXT_INST_IMPORT, i, *s])
    return i


SUBGROUP_OPS = set(range(333, 367)) | {4421, 4422, 4428, 4429, 4430, 4432}   # OpGroupNonUniform*, the KHR ballot / vote instructions
SUBGROUP_BUILTINS = {36, 37, 40, 41, 4416, 4417, 4418, 4419, 4420}   # SubgroupSize, NumSubgroups, SubgroupId, SubgroupLocalInvocationId, the lane masks
CAP_SUBGROUP = {61, 62, 63, 64, 65, 66, 67, 68, 4423, 4431}
CAP_FLOAT64, CAP_INTERLOCK = 10, {5363, 5372, 5378}
OP_TYPE_FLOAT64_WIDTH = 64
INTERLOCK_OPS, INTERLOCK_MODES = {5364, 5365}, {5366, 5367, 5368, 5369, 5370, 5371}   # Begin / EndInvocationInterlockEXT; the interlock execution modes


def subgroup_used(m):
    return not SUBGROUP_OPS.isdisjoint(m.opcodes()) or any(d.get(DEC_BUILTIN, [None])[0] in SUBGROUP_BUILTINS for d in m.decos.values()) or \
        any(x[0] & 0xffff == OP_MEMBER_DECORATE and x[3] == DEC_BUILTIN and x[4] in SUBGROUP_BUILTINS for x in m.ins[:m.first_function()])


def wide_image_atomics(m):
    """Fold the translator's discarded Rg32ui reduction marker into a single R64ui atomic.
    The two unsigned operations encode low and high halves. Their bounds check stays in place.
    Only the marked variables change type, even when another image shares the original type."""
    images = {i for i, x in m.types.items() if x[0] & 0xffff == OP_TYPE_IMAGE and x[7:9] == [2, 35] and m.int_type(x[2]) == (32, 0)}
    if not images: return 0
    candidates = {v: m.pointee(p)[1] for v, (p, sc) in m.vars.items() if sc == SC_UNIFORM_CONSTANT and m.pointee(p)[1] in images}
    pairs = {}
    for i, x in enumerate(m.ins):
        if x[0] & 0xffff != OP_IMAGE_TEXEL_POINTER or x[3] not in candidates: continue
        a, b = m.ins[i+1:i+3]
        if (a[0] & 0xffff not in (237, 239) or len(a) != 7 or a[:2] != b[:2] or a[3:6] != b[3:6] or
                a[3] != x[2] or m.int_type(a[1]) != (32, 0)):
            raise ValueError('unpaired wide image atomic')
        pairs[x[2]] = (x, a, b)
    if not pairs: return 0
    targets = {x[3] for x, _, _ in pairs.values()}
    # Reject other uses of the image, pointer or either discarded result. A size query
    # through OpLoad is the translator's guard. Counting includes each result definition.
    refs = collections.Counter()
    body = False
    for x in m.ins:
        if x[0] & 0xffff == OP_FUNCTION: body = True
        if not body: continue
        refs.update(maybe_ids(x))
    queries = collections.Counter(x[3] for x in m.ins if x[0] & 0xffff == 104)  # OpImageQuerySize
    allowed = collections.Counter(x[3] for x, _, _ in pairs.values())
    for x in m.ins:
        if x[0] & 0xffff == OP_LOAD and x[3] in targets:
            if refs[x[2]] != 1 + queries[x[2]]: raise ValueError('mixed use of wide atomic image')
            allowed[x[3]] += 1
    if any(refs[v] != allowed[v] for v in targets): raise ValueError('indirect use of wide atomic image')
    if any(refs[x[2]] != 3 or refs[a[2]] != 1 or refs[b[2]] != 1 for x, a, b in pairs.values()):
        raise ValueError('wide reduction pointer or result reused')

    u64 = m.add_type(OP_TYPE_INT, 64, 0)
    ptr = m.add_type(OP_TYPE_POINTER, 11, u64)  # Image
    changed = {}
    for v in sorted(targets):
        image = m.types[candidates[v]]
        t = m.add_type(OP_TYPE_IMAGE, u64, *image[3:8], 40)  # R64ui
        changed[v] = (t, m.add_type(OP_TYPE_POINTER, SC_UNIFORM_CONSTANT, t))
    vec = m.add_type(OP_TYPE_VECTOR, m.find_type(OP_TYPE_INT, 32, 0), 2)
    # Move just the changed globals behind their new type declarations.
    out, globals_ = [], []
    for x in m.ins:
        op = x[0] & 0xffff
        if op == OP_VARIABLE and x[2] in targets:
            x[1] = changed[x[2]][1]
            globals_.append(x)
            continue
        if op == OP_FUNCTION and globals_:
            out.extend(globals_)
            globals_.clear()
        if op == OP_LOAD and x[3] in targets: x[1] = changed[x[3]][0]
        if op == OP_IMAGE_TEXEL_POINTER and x[2] in pairs:
            _, a, b = pairs[x[2]]
            x[1] = ptr
            words, value = m.new_id(), m.new_id()
            out.extend([x, [5 << 16 | 80, vec, words, a[6], b[6]], [4 << 16 | OP_BITCAST, u64, value, words],
                        [a[0], u64, a[2], *a[3:6], value]])
        elif op not in (237, 239) or x[3] not in pairs: out.append(x)
    out[:0] = [[2 << 16 | OP_CAPABILITY, c] for c in (11, 12, 5016) if c not in m.caps]
    ext = 'SPV_EXT_shader_image_int64'
    if ext not in m.exts:
        words = lit_string(ext)
        out.insert(next(i for i, x in enumerate(out) if x[0] & 0xffff != OP_CAPABILITY), [(1 + len(words)) << 16 | OP_EXTENSION, *words])
    m.ins = out
    m.index()
    return len(pairs)


def strip_unused_caps(m):
    """Capabilities the translator declares in every module whatever it uses (its host answers say the device has them), dropped where nothing needs them, so a module asks the device
    only for what it uses: Float64 without a 64-bit float type (the phone has no shaderFloat64; a shader that used doubles was already lowered, Program.cs softfloat64), fragment shader
    interlock without an interlock instruction (with its extension and modes), the subgroup capabilities without a subgroup instruction or builtin. → names of those dropped"""
    drop = set()
    fn = m.first_function()
    if not any(x[0] & 0xffff == OP_TYPE_FLOAT and x[2] == 64 for x in m.ins[:fn]): drop.add(CAP_FLOAT64)
    if INTERLOCK_OPS.isdisjoint(m.opcodes()): drop |= CAP_INTERLOCK
    if not subgroup_used(m): drop |= CAP_SUBGROUP
    drop &= set(m.caps)
    keep = []
    for x in m.ins[:fn]:
        op = x[0] & 0xffff
        if op == OP_CAPABILITY and x[1] in drop: continue
        if op == OP_EXTENSION and drop & CAP_INTERLOCK and string_at(x, 1)[0] == 'SPV_EXT_fragment_shader_interlock': continue
        if op == OP_EXECUTION_MODE and drop & CAP_INTERLOCK and x[2] in INTERLOCK_MODES: continue
        keep.append(x)
    m.ins[:fn] = keep; m.index()
    return sorted(CAPS.get(c, str(c)) for c in drop)


GLSL_PRECISE = {37: 79, 40: 80, 43: 81}   # GLSL.std.450 FMin / FMax / FClamp → NMin / NMax / NClamp


def precise_minmax(m):
    """min, max and clamp with Maxwell's NaN results: FMNMX returns the other operand of a NaN and saturation gives 0, which GLSL.std.450's NMin / NMax / NClamp
    define and FMin / FMax / FClamp leave to the device (dmsh_build.py precise, the same rule for Metal's fast:: functions). → instructions rewritten"""
    glsl = {x[1] for x in m.ins if x[0] & 0xffff == OP_EXT_INST_IMPORT and string_at(x, 2)[0] == 'GLSL.std.450'}
    n = 0
    for x in m.ins:
        if x[0] & 0xffff == OP_EXT_INST and x[3] in glsl and x[4] in GLSL_PRECISE and m.op(x[1]) != OP_TYPE_INT and m.op(m.scalar_of(x[1])) == OP_TYPE_FLOAT:
            x[4] = GLSL_PRECISE[x[4]]; n += 1
    return n


def const_int(m, ident):
    c = m.consts.get(ident)
    return c[1][0] if c and m.int_type(c[0]) else None


def block_rows(m, vid):
    """The 16-byte rows of a uniform block declared as vec4[n] (the translator's constant buffers) that the shader reads: (sorted byte offsets of rows read at
    constant indices, whether any index is computed), from the access chains on the variable"""
    rows, dyn = set(), False
    for x in m.ins:
        if x[0] & 0xffff in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and x[3] == vid:
            if len(x) < 6: dyn = True; continue
            r = const_int(m, x[5])
            if r is None: dyn = True
            else: rows.add(r * 16 + (4 * const_int(m, x[6]) if len(x) > 6 and const_int(m, x[6]) is not None else 0))
        elif x[0] & 0xffff == OP_LOAD and x[3] == vid: dyn = True   # the whole block
    return sorted(rows), dyn


CAP_READ_WITHOUT_FORMAT, CAP_WRITE_WITHOUT_FORMAT = 55, 56


def formatless_storage_caps(m):
    """The capabilities a read or write of a storage image declared with format Unknown needs, which the translator leaves out (its images take the format of the answer
    table, and without an answer it declares none). → names of those added (the device features shaderStorageImageRead / WriteWithoutFormat)"""
    imgs = {i for i, x in m.types.items() if x[0] & 0xffff == OP_TYPE_IMAGE and x[7] == 2 and x[8] == 0}   # sampled 2 = storage, format 0 = Unknown
    if not imgs: return []
    typed = {}
    for x in m.ins:
        if x[0] & 0xffff == OP_LOAD and x[1] in imgs: typed[x[2]] = True
    need = set()
    for x in m.ins:
        op = x[0] & 0xffff
        if op == OP_IMAGE_READ and x[3] in typed: need.add(CAP_READ_WITHOUT_FORMAT)
        elif op == OP_IMAGE_WRITE and x[1] in typed: need.add(CAP_WRITE_WITHOUT_FORMAT)
    need -= set(m.caps)
    if not need: return []
    at = max(k for k, y in enumerate(m.ins) if y[0] & 0xffff == OP_CAPABILITY) + 1
    for c in sorted(need): m.ins.insert(at, [2 << 16 | OP_CAPABILITY, c])
    m.index()
    return sorted(CAPS[c] for c in need)


def atomic_image_formats(m):
    """350: Vulkan takes an image atomic (OpImageTexelPointer) only on an image whose type names R32f / R32i / R32ui (R64i / R64ui), VUID-StandaloneSpirv-OpImageTexelPointer-04658;
    the translator declares storage images without a format when no answer names one, and spirv-val refused the module (Resident Evil 4: 3 of 947 in its sample, compute passes
    that count into an image). Each storage variable an atomic reaches through gets a type of its own with the 32- or 64-bit single-channel format of its sampled type, the
    variable's other users following (access chains, loads); an image a shader both reads formatless and adds to is such an image in the game too. -> variables retyped"""
    OP_TYPE_ARRAY_, OP_TYPE_RUNTIME_ARRAY_, OP_TYPE_POINTER_, OP_ACCESS_CHAIN_, OP_IN_BOUNDS_, OP_LOAD_ = 28, 29, 32, 65, 66, 61
    chains = {}   # access-chain result -> its base
    for x in m.ins:
        if x[0] & 0xffff in (OP_ACCESS_CHAIN_, OP_IN_BOUNDS_): chains[x[2]] = x[3]
    def root(i):
        while i in chains: i = chains[i]
        return i
    targets = {root(x[3]) for x in m.ins if x[0] & 0xffff == OP_IMAGE_TEXEL_POINTER}
    done = []
    for vid in sorted(targets):
        if vid not in m.vars: continue
        ptr, sc = m.vars[vid]
        chain, t = [], m.pointee(ptr)[1]
        while m.op(t) in (OP_TYPE_ARRAY_, OP_TYPE_RUNTIME_ARRAY_): chain.append(m.types[t]); t = m.types[t][2]
        img = m.types.get(t)
        if not img or img[0] & 0xffff != OP_TYPE_IMAGE or img[7] != 2 or img[8] != 0: continue
        it = m.int_type(img[2]); wide = bool(it and it[0] == 64)
        fmt = (41 if it[1] else 40) if wide and it else (24 if it[1] else 33) if it else 3   # R64i / R64ui / R32i / R32ui / R32f
        nimg = m.add_type(OP_TYPE_IMAGE, *img[2:8], fmt, *img[9:])
        swap = {t: nimg}; inner = nimg
        for a in reversed(chain):
            n2 = m.add_type(a[0] & 0xffff, inner, *a[3:]); swap[a[1]] = n2; inner = n2
        nptr = m.add_type(OP_TYPE_POINTER_, sc, inner)
        ptrs = {}   # old pointer type -> new, for each level a chain may stop at
        for old, new in swap.items():
            for pid, px in list(m.types.items()):
                if px[0] & 0xffff == OP_TYPE_POINTER_ and px[3] == old and px[2] == sc: ptrs[pid] = m.add_type(OP_TYPE_POINTER_, sc, new)
        mine, var = {vid}, None
        for x in m.ins:
            op = x[0] & 0xffff
            if op == OP_VARIABLE and len(x) >= 4 and x[2] == vid: x[1] = nptr; var = x
            elif op in (OP_ACCESS_CHAIN_, OP_IN_BOUNDS_) and x[3] in mine: mine.add(x[2]); x[1] = ptrs.get(x[1], x[1])
            elif op == OP_LOAD_ and x[3] in mine: x[1] = swap.get(x[1], x[1])
        m.ins.remove(var); m._insert_decl(var)   # after its new types: a global may not name a type declared later
        done.append(m.names.get(vid, str(vid)))
    if done: m.index()
    return done


def maybe_ids(x):
    """The words of a function-body instruction that may be ids (the literal operands of the instructions whose literals could pass for an id left out; others whole)"""
    op = x[0] & 0xffff
    if op == OP_EXT_INST: return [x[1], x[3]] + x[5:]
    if op == OP_COMPOSITE_EXTRACT: return x[1:4]
    if op in (OP_COMPOSITE_INSERT, 79): return x[1:5]   # 79: OpVectorShuffle
    if op == 251: return [x[1]] + x[2:3] + x[4::2]   # OpSwitch: selector, default, the targets after each literal
    mask_at = {87: 5, 88: 5, 91: 5, 92: 5, 95: 5, 98: 5, 89: 6, 90: 6, 93: 6, 94: 6, 96: 6, 97: 6, 99: 4}.get(op)   # image sample / fetch / gather / read / write: the image operands mask
    if mask_at is not None and len(x) > mask_at: return x[1:mask_at] + x[mask_at + 1:]
    return x[1:]


SC_PRIVATE = 6
BUILTIN_VIEWPORT_MASK_NV = 5253
CAP_VIEWPORT_MASK_NV, CAP_VIEWPORT_INDEX_LAYER = 5255, 5254


def private_viewport_mask(m):
    """A geometry shader whose passthrough Ryujinx emulates (Program.cs gs_passthrough false: the device has no SPV_NV_geometry_shader_passthrough) keeps NVN's viewport mask
    output (0x3a0) for one use: it emits the primitive only when the mask is not 0 (EmitterContext.PrepareForReturn; a cull, as the hardware sends a primitive with an empty mask
    to no viewport). Without SPV_NV_viewport_array2 (Adreno) the ViewportMaskNV output becomes a Private variable of the same type: the cull stays, the mask leaves the
    shader. What is lost is the routing of a primitive to the viewports the mask names (a single-viewport draw sees no difference). → True when rewritten"""
    var = next((v for v, d in m.decos.items() if d.get(DEC_BUILTIN) == [BUILTIN_VIEWPORT_MASK_NV] and m.vars.get(v, (0, None))[1] == SC_OUTPUT), None)
    if var is None: return False
    ptr, _ = m.vars[var]; t = m.pointee(ptr)[1]
    pptr = m.add_type(OP_TYPE_POINTER, SC_PRIVATE, t)
    chains, in_fn = [], False   # access chains on the variable; any other use in a function body but a load or store is not the shape this rewrite knows
    for x in m.ins:
        op = x[0] & 0xffff
        in_fn = (in_fn or op == OP_FUNCTION) and op != OP_FUNCTION_END
        if op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and x[3] == var:
            if m.pointee(x[1])[0] != SC_OUTPUT: raise ValueError('viewport mask access chain not in Output')
            chains.append(x)
        elif in_fn and var in maybe_ids(x) and op not in (OP_LOAD, OP_STORE): raise ValueError(f'viewport mask used by opcode {op}')
    twins = {}   # Output pointer type of a chain → its Private twin (added after the scan: add_type inserts into m.ins)
    for x in chains:
        if x[1] not in twins: twins[x[1]] = m.add_type(OP_TYPE_POINTER, SC_PRIVATE, m.pointee(x[1])[1])
        x[1] = twins[x[1]]
    keep = []
    for x in m.ins:
        op = x[0] & 0xffff
        if op == OP_DECORATE and x[1] == var: continue
        if op == OP_VARIABLE and x[2] == var: continue   # declared again below, after its new pointer type
        if op == OP_ENTRY_POINT and m.header[1] < 0x10400:   # before SPIR-V 1.4 the interface lists only Input / Output variables (the translator writes 1.3)
            _, k = string_at(x, 3)
            x = x[:k] + [v for v in x[k:] if v != var]; x[0] = len(x) << 16 | OP_ENTRY_POINT
        keep.append(x)
    m.ins = keep; m._insert_decl([4 << 16 | OP_VARIABLE, pptr, var, SC_PRIVATE]); m.index()
    if not any(d.get(DEC_BUILTIN) == [BUILTIN_VIEWPORT_MASK_NV] for d in m.decos.values()) and \
            not any(x[0] & 0xffff == OP_MEMBER_DECORATE and x[3] == DEC_BUILTIN and x[4] == BUILTIN_VIEWPORT_MASK_NV for x in m.ins):
        layer = CAP_VIEWPORT_INDEX_LAYER in m.caps
        m.ins = [x for x in m.ins if not (x[0] & 0xffff == OP_CAPABILITY and x[1] == CAP_VIEWPORT_MASK_NV) and
                 not (x[0] & 0xffff == OP_EXTENSION and not layer and string_at(x, 1)[0] == 'SPV_NV_viewport_array2')]
        m.index()
    return True


OP_CONSTANT_TRUE, OP_CONSTANT_FALSE, OP_SPEC_CONSTANT, OP_CONSTANT_NULL = 41, 42, 50, 46
OP_IEQUAL, OP_FORD_EQUAL, OP_FUNORD_NOT_EQUAL, OP_FORD_LESS, OP_FORD_GREATER, OP_FORD_LESS_EQUAL, OP_FORD_GREATER_EQUAL = 170, 180, 183, 184, 186, 188, 190
OP_SELECTION_MERGE, OP_BRANCH_CONDITIONAL, OP_KILL = 247, 250, 252
DEC_INDEX = 32


def _float_vec(m, t):
    """(component count, float32 type) of a float scalar or vector type, else None"""
    s = m.scalar_of(t)
    if m.op(s) != OP_TYPE_FLOAT or m.types[s][2] != 32: return None
    return (m.types[t][3] if m.op(t) == OP_TYPE_VECTOR else 1), s


def const_written_outputs(m):
    """Colour outputs (locations) every store to which, whole or by component, writes a constant: a clear drawn into an integer target writes 0 that way
    (dmsh_build.py fs_uint's second rule). → the locations, empty unless every output written is such"""
    consts = {x[2] for x in m.ins if x[0] & 0xffff in (OP_CONSTANT, OP_CONSTANT_COMPOSITE, OP_CONSTANT_NULL)}
    outs = m.io(SC_OUTPUT); ptrs = {}
    for loc, (var, _) in outs.items(): ptrs[var] = loc
    for x in m.ins:
        if x[0] & 0xffff in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and x[3] in ptrs: ptrs[x[2]] = ptrs[x[3]]
    stored = {}
    for x in m.ins:
        if x[0] & 0xffff == OP_STORE and x[1] in ptrs: stored.setdefault(ptrs[x[1]], []).append(x[2] in consts)
    return set(stored) if stored and all(all(v) for v in stored.values()) else set()


def retype_outputs(m, locs):
    """The fragment outputs at locs, declared float, retyped to the unsigned integer vector of the same width: every store bit-casts its value, every load bit-casts back
    (dmsh_build.py fs_uint: the same bits, nothing converted). An integer attachment takes only an integer output (Vulkan: the numeric class must match). → locations retyped"""
    outs = m.io(SC_OUTPUT); u32 = m.add_type(OP_TYPE_INT, 32, 0)
    want = {}
    for loc in sorted(locs):
        if loc not in outs: continue
        var, t = outs[loc]; fv = _float_vec(m, t)
        if fv: want[var] = (loc, t, fv[0])
    if not want: return []
    def utype(n): return u32 if n == 1 else m.add_type(OP_TYPE_VECTOR, u32, n)
    newptr = {var: m.add_type(OP_TYPE_POINTER, SC_OUTPUT, utype(n)) for var, (_, _, n) in want.items()}
    ptr_of = {var: (t, utype(n)) for var, (_, t, n) in want.items()}   # pointer id → (float value type, uint value type)
    chains = []
    for x in m.ins:
        if x[0] & 0xffff in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and x[3] in ptr_of:
            et = m.pointee(x[1])[1]; fv = _float_vec(m, et)
            if not fv: raise ValueError('colour output access chain to a non-float')
            chains.append((x, et, fv[0]))
    for x, et, n in chains:
        ptr_of[x[2]] = (et, utype(n)); x[1] = m.add_type(OP_TYPE_POINTER, SC_OUTPUT, utype(n))
    out, in_fn = [], False
    for x in m.ins:
        op = x[0] & 0xffff
        in_fn = (in_fn or op == OP_FUNCTION) and op != OP_FUNCTION_END
        if op == OP_VARIABLE and x[2] in want: continue   # declared again below, after its new pointer type
        if op == OP_STORE and x[1] in ptr_of:
            v = m.new_id(); out.append([4 << 16 | OP_BITCAST, ptr_of[x[1]][1], v, x[2]]); out.append([3 << 16 | OP_STORE, x[1], v, *x[3:]]); continue
        if op == OP_LOAD and x[3] in ptr_of:
            v = m.new_id(); out.append([x[0], ptr_of[x[3]][1], v, *x[3:]]); out.append([4 << 16 | OP_BITCAST, x[1], x[2], v]); continue
        if op in (OP_STORE, OP_LOAD) or op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN): out.append(x); continue
        if in_fn and any(v in ptr_of for v in maybe_ids(x)):
            raise ValueError(f'colour output used by opcode {op}')
        out.append(x)
    m.ins = out
    for var in want: m._insert_decl([4 << 16 | OP_VARIABLE, newptr[var], var, SC_OUTPUT])
    m.index()
    return sorted(loc for loc, _, _ in want.values())


DEC_PER_PRIMITIVE, CAP_MESH_SHADING = 5271, 5283   # PerPrimitiveEXT, MeshShadingEXT (SPV_EXT_mesh_shader)


PRIMITIVE_ID = -1   # in per_primitive_inputs' locations: the built-in gl_PrimitiveID, which the mesh program writes


def per_primitive_inputs(m, locs):
    """The inputs of a pixel shader that a mesh program writes per primitive (shader_split.py mesh_facts: the flat inputs of the mesh's pixel shader): Vulkan matches a
    PerPrimitiveEXT mesh output only with an input decorated the same, so each such input gets PerPrimitiveEXT, and the module the capability and extension. Done only for a
    shader drawn with mesh programs alone (vk_android_build.py MESH_PRIM): it is not valid in a vertex pipeline any more. → the locations decorated"""
    ins = dict(m.io(SC_INPUT))
    if PRIMITIVE_ID in locs:
        ids = {x[1] for x in m.ins if x[0] & 0xffff == OP_DECORATE and x[2:4] == [DEC_BUILTIN, 7]}   # BuiltIn PrimitiveId
        ins.update((PRIMITIVE_ID, (x[2],)) for x in m.ins if x[0] & 0xffff == OP_VARIABLE and x[3] == SC_INPUT and x[2] in ids)
    done = sorted(l for l in locs if l in ins)
    if not done: return []
    at = next(k for k, y in enumerate(m.ins) if y[0] & 0xffff == OP_DECORATE)
    for l in done: m.ins.insert(at, [3 << 16 | OP_DECORATE, ins[l][0], DEC_PER_PRIMITIVE])
    if CAP_MESH_SHADING not in m.caps:
        k = max(k for k, y in enumerate(m.ins) if y[0] & 0xffff == OP_CAPABILITY)
        m.ins.insert(k + 1, [2 << 16 | OP_CAPABILITY, CAP_MESH_SHADING])
    if 'SPV_EXT_mesh_shader' not in m.exts:
        k = max(k for k, y in enumerate(m.ins) if y[0] & 0xffff in (OP_CAPABILITY, OP_EXTENSION))
        e = lit_string('SPV_EXT_mesh_shader'); m.ins.insert(k + 1, [(1 + len(e)) << 16 | OP_EXTENSION, *e])
    if m.header[1] < 0x10400:   # the extension needs SPIR-V 1.4, whose entry point lists every global variable it uses, not only Input / Output: all of them are listed
        m.header[1] = 0x10400
        have = set(m.interface())
        glob = [x[2] for x in m.ins if x[0] & 0xffff == OP_VARIABLE and x[3] != SC_FUNCTION and x[2] not in have]
        k = m.ins.index(m.entry)
        m.ins[k] = m.entry + glob; m.ins[k][0] = len(m.ins[k]) << 16 | OP_ENTRY_POINT
        m.index(); buffer_block_to_storage(m)
    m.index()
    return done


OP_PTR_ACCESS_CHAIN, DEC_BLOCK_ = 67, 2


def buffer_block_to_storage(m):
    """SPIR-V 1.4 has no BufferBlock: a Uniform-class block decorated BufferBlock (this translator's storage buffers) becomes a StorageBuffer-class Block, and every pointer
    into it (its variables, the access chains from them) gets a StorageBuffer pointer type of the same pointee. → the number of blocks rewritten"""
    blocks = {x[1] for x in m.ins if x[0] & 0xffff == OP_DECORATE and x[2] == DEC_BUFFER_BLOCK}
    if not blocks: return 0
    def sb_ptr(uptr):   # the StorageBuffer pointer of a Uniform pointer type's pointee, declared right after it (a global variable may use it)
        t = m.types[uptr][3]
        i = m.find_type(OP_TYPE_POINTER, SC_STORAGE_BUFFER, t)
        if i is not None: return i
        i = m.new_id(); x = [4 << 16 | OP_TYPE_POINTER, i, SC_STORAGE_BUFFER, t]
        m.ins.insert(m.ins.index(m.types[uptr]) + 1, x); m.types[i] = x
        return i
    def elem(t):   # an array of blocks (a descriptor array): its element
        while m.op(t) in (OP_TYPE_ARRAY, OP_TYPE_RUNTIME_ARRAY): t = m.types[t][2]
        return t
    ptrs = {i: sb_ptr(i) for i, x in list(m.types.items()) if x[0] & 0xffff == OP_TYPE_POINTER and x[2] == SC_UNIFORM and elem(x[3]) in blocks}
    sb = set()
    for x in list(m.ins):   # a copy: sb_ptr may insert a pointer type
        op = x[0] & 0xffff
        if op == OP_DECORATE and x[1] in blocks and x[2] == DEC_BUFFER_BLOCK: x[2] = DEC_BLOCK_
        elif op == OP_VARIABLE and x[1] in ptrs and x[3] == SC_UNIFORM: x[1] = ptrs[x[1]]; x[3] = SC_STORAGE_BUFFER; sb.add(x[2])
        elif op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_PTR_ACCESS_CHAIN, OP_COPY_OBJECT) and x[3] in sb:
            x[1] = sb_ptr(x[1]); sb.add(x[2])
    m.index()
    return len(blocks)


def dual_source(m):
    """Dual-source blending (dmsh_build.py fs_dual): NVN's SRC1 factors read output 1 as target 0's second source; Vulkan reads it only from Location 0 Index 1. For a shader
    writing exactly colours 0 and 1: output 1 moved to Location 0, Index 1. → True when rewritten"""
    outs = m.io(SC_OUTPUT)
    if sorted(outs) != [0, 1]: return False
    var = outs[1][0]
    for k, x in enumerate(m.ins):
        if x[0] & 0xffff == OP_DECORATE and x[1] == var and x[2] == DEC_LOCATION:
            x[3] = 0; m.ins.insert(k + 1, [4 << 16 | OP_DECORATE, var, DEC_INDEX, 1]); break
    m.index()
    return True


ALPHA_CMP = {2: OP_FORD_LESS, 3: OP_FORD_EQUAL, 4: OP_FORD_LESS_EQUAL, 5: OP_FORD_GREATER, 6: OP_FUNORD_NOT_EQUAL, 7: OP_FORD_GREATER_EQUAL}   # NVN_ALPHA_FUNC_* → comparison of alpha with the reference


def alpha_test(m, spec_id):
    """NVN's alpha test (ColorStateSetAlphaTest / SetAlphaRef; dmsh_alpha.py on Metal): colour 0's alpha compared with a reference before blending, the fragment dropped when the
    comparison fails. The function is a uint specialization constant spec_id (NVN_ALPHA_FUNC_*: 1 never, 2 less … 7 gequal, 8 always; default 0 = no test, which the driver
    folds away), part of the pipeline as the colour state is; the reference is per draw, the float bits of the support buffer's word 0 (Ryujinx's unused alpha_test field), so a
    reference that changes every draw (a dissolve) keeps the pipeline. The test runs before every return of the entry function. → True when added (a float vec4 colour 0 and
    the support buffer present)"""
    outs = m.io(SC_OUTPUT)
    if 0 not in outs: return False
    c0, t = outs[0]; fv = _float_vec(m, t)
    if not fv or fv[0] != 4: return False
    f32 = fv[1]
    sb = next((v for v, (p, sc) in m.vars.items() if sc == SC_UNIFORM and m.names.get(v) == 'support_buffer'), None)
    if sb is None: return False
    st = m.pointee(m.vars[sb][0])[1]
    if m.op(st) != OP_TYPE_STRUCT or m.int_type(m.types[st][2]) != (32, 0): return False
    u32 = m.types[st][2]; i32 = m.find_type(OP_TYPE_INT, 32, 1) or m.add_type(OP_TYPE_INT, 32, 1)
    boolean = m.add_type(OP_TYPE_BOOL); pu = m.add_type(OP_TYPE_POINTER, SC_UNIFORM, u32)
    zero = m.add_const(i32, 0)
    fconst = {n: m.add_const(u32, n) for n in [1] + list(ALPHA_CMP)}
    spec = m.new_id(); m._insert_decl([4 << 16 | OP_SPEC_CONSTANT, u32, spec, 0])
    decl = m.ins[:m.first_function()]
    t_ = next((x[2] for x in decl if x[0] & 0xffff == OP_CONSTANT_TRUE and x[1] == boolean), None)
    if t_ is None: t_ = m.new_id(); m._insert_decl([3 << 16 | OP_CONSTANT_TRUE, boolean, t_])
    f_ = next((x[2] for x in decl if x[0] & 0xffff == OP_CONSTANT_FALSE and x[1] == boolean), None)
    if f_ is None: f_ = m.new_id(); m._insert_decl([3 << 16 | OP_CONSTANT_FALSE, boolean, f_])
    at = next(k for k, y in enumerate(m.ins) if y[0] & 0xffff == OP_DECORATE)
    m.ins.insert(at, [4 << 16 | OP_DECORATE, spec, DEC_SPEC_ID, spec_id])
    name = lit_string('dm_alpha_func'); m.ins.insert(next(k for k, y in enumerate(m.ins) if y[0] & 0xffff in (OP_NAME, OP_DECORATE)), [(2 + len(name)) << 16 | OP_NAME, spec, *name])
    vt = t; a, e = m.function_range(m.entry_function()); out, n = [], 0
    for x in m.ins[a:e]:
        if x[0] & 0xffff == OP_RETURN:
            col, al, pw, rw, ref = (m.new_id() for _ in range(5))
            out += [[4 << 16 | OP_LOAD, vt, col, c0], [5 << 16 | OP_COMPOSITE_EXTRACT, f32, al, col, 3],
                    [5 << 16 | OP_ACCESS_CHAIN, pu, pw, sb, zero], [4 << 16 | OP_LOAD, u32, rw, pw], [4 << 16 | OP_BITCAST, f32, ref, rw]]
            res = t_   # an unknown function (0, 8 always) passes
            for fn in [1] + list(ALPHA_CMP):
                is_fn, cmp_, r2 = m.new_id(), m.new_id(), m.new_id()
                out.append([5 << 16 | OP_IEQUAL, boolean, is_fn, spec, fconst[fn]])
                if fn == 1: cmp_ = f_
                else: out.append([5 << 16 | ALPHA_CMP[fn], boolean, cmp_, al, ref])
                out.append([6 << 16 | OP_SELECT, boolean, r2, is_fn, cmp_, res]); res = r2
            ok, kill = m.new_id(), m.new_id()
            out += [[3 << 16 | OP_SELECTION_MERGE, ok, 0], [4 << 16 | OP_BRANCH_CONDITIONAL, res, ok, kill],
                    [2 << 16 | OP_LABEL, kill], [1 << 16 | OP_KILL], [2 << 16 | OP_LABEL, ok]]
            n += 1
        out.append(x)
    m.ins[a:e] = out; m.index()
    return n > 0


OP_FUNCTION_PARAMETER, OP_FUNCTION_CALL = 55, 57
OP_IADD, OP_ISUB, OP_IMUL, OP_SHR_LOGICAL, OP_SHR_ARITH, OP_SHL_LOGICAL, OP_BITWISE_OR, OP_BITWISE_XOR, OP_BITWISE_AND = 128, 130, 132, 194, 195, 196, 197, 198, 199
OP_CONTROL_BARRIER, OP_GROUP_NON_UNIFORM_SHUFFLE = 224, 345
SC_WORKGROUP, SCOPE_SUBGROUP, SEM_ACQ_REL_WORKGROUP = 4, 3, 0x8 | 0x100
BUILTIN_SUBGROUP_SIZE, BUILTIN_SUBGROUP_ID, BUILTIN_SUBGROUP_LOCAL_INVOCATION_ID = 36, 40, 41
CAP_GROUP_NON_UNIFORM, EXEC_MODE_LOCAL_SIZE = 61, 17
VN_OPS = {OP_IADD, OP_ISUB, OP_IMUL, OP_SHR_LOGICAL, OP_SHR_ARITH, OP_SHL_LOGICAL, OP_BITWISE_OR, OP_BITWISE_XOR, OP_BITWISE_AND}


def input_builtin(m, builtin, ty):
    """The Input variable of a builtin (a plain variable), added with its decoration and in the entry point's interface when the module has none → its id"""
    v, member = m.builtin_var(SC_INPUT, builtin)
    if v is not None and member is None: return v
    p = m.add_type(OP_TYPE_POINTER, SC_INPUT, ty); v = m.new_id()
    m._insert_decl([4 << 16 | OP_VARIABLE, p, v, SC_INPUT])
    m.ins.insert(next(k for k, x in enumerate(m.ins) if x[0] & 0xffff == OP_DECORATE), [4 << 16 | OP_DECORATE, v, DEC_BUILTIN, builtin])
    k = next(k for k, x in enumerate(m.ins) if x[0] & 0xffff == OP_ENTRY_POINT)
    m.ins[k] = m.ins[k] + [v]; m.ins[k][0] = len(m.ins[k]) << 16 | OP_ENTRY_POINT
    m.index()
    return v


def workgroup_bytes(m):
    """Bytes of the module's Workgroup variables (arrays of 32-bit scalars or vectors, as the translator declares them); None for another type"""
    n = 0
    for vid, (ptr, sc) in m.vars.items():
        if sc != SC_WORKGROUP: continue
        t, count = m.strip_arrays(m.pointee(ptr)[1])
        comps = m.types[t][3] if m.op(t) == OP_TYPE_VECTOR else 1
        s = m.scalar_of(t)
        if m.op(s) not in (OP_TYPE_INT, OP_TYPE_FLOAT) or m.types[s][2] != 32 or not count: return None
        n += 4 * comps * count
    return n


class BlockValues:
    """Value numbers within a block of the translator's code, which keeps its registers in Function variables: a load of a variable numbers as the value last stored to it in
    the block, or as (variable, version) with a version that every store and every call taking it as an argument moves; bit casts and copies keep their operand's number;
    integer arithmetic numbers by its operation and operands' numbers, a load of an Input variable (or of a constant index into one) by the variable. Two values with one
    number hold the same bits in every lane. see(x) before x is passed on; block()
    at each label; function() at each OpFunction"""
    def __init__(self, m): self.m = m; self.inptr = {}; self.function()
    def function(self): self.fvars, self.fbase, self.ver, self.stored, self.vn = set(), {}, {}, {}, {}
    def block(self): self.stored = {}
    def __call__(self, i): return self.vn.get(i, i)
    def key_of_var(self, p):   # the number of what a load of Function variable p would give here
        b = self.fbase.get(p, p)
        return self(self.stored[p]) if p in self.stored else ('ld', b, self.ver.get(b, 0))
    def bump(self, p):
        b = self.fbase.get(p, p); self.ver[b] = self.ver.get(b, 0) + 1; self.stored.pop(b, None)
    def see(self, x):
        m, op = self.m, x[0] & 0xffff
        if op == OP_FUNCTION: self.function()
        elif op == OP_LABEL: self.block()
        elif (op == OP_VARIABLE and len(x) > 3 and x[3] == SC_FUNCTION) or (op == OP_FUNCTION_PARAMETER and m.op(x[1]) == OP_TYPE_POINTER and m.types[x[1]][2] == SC_FUNCTION):
            self.fvars.add(x[2])   # a local variable, or the translator's pointer argument (written only through a store here or by a call)
        elif op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and (x[3] in self.fvars or x[3] in self.fbase): self.fbase[x[2]] = self.fbase.get(x[3], x[3])
        elif op == OP_STORE and (x[1] in self.fvars or x[1] in self.fbase):
            self.bump(x[1])
            if x[1] in self.fvars: self.stored[x[1]] = x[2]
        elif op == OP_LOAD and x[3] in self.fvars: self.vn[x[2]] = self.key_of_var(x[3])
        elif op == OP_LOAD and (x[3] in self.inptr or m.vars.get(x[3], (0, 0))[1] == SC_INPUT): self.vn[x[2]] = ('in', self.inptr.get(x[3], x[3]))
        elif op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and m.vars.get(x[3], (0, 0))[1] == SC_INPUT and all(i in m.consts for i in x[4:]): self.inptr[x[2]] = (x[3], *x[4:])
        elif op in (OP_BITCAST, OP_COPY_OBJECT): self.vn[x[2]] = self(x[3])
        elif op in VN_OPS: self.vn[x[2]] = (op, self(x[3]), self(x[4]))
        elif op == OP_FUNCTION_CALL:
            for p in x[4:]:
                if p in self.fvars or p in self.fbase: self.bump(p)

def shuffle_lds(m, shared_max):
    """The 32-bit subgroup shuffles of a compute module through workgroup memory (the library's DMSH_VK_MOD_SHUFFLE_LDS module, for drivers without an arbitrary-index
    shuffle instruction): each lane stores the value at its slot of its subgroup's row (SubgroupId * SubgroupSize + lane), a subgroup barrier, the slot of the lane asked
    for is read. Turnip has no such instruction: ir3 makes each OpGroupNonUniformShuffle a loop of rotates, one pass per distinct (index - lane) in the subgroup, up to 24
    for the translator's LDSM / MOVM gathers (agl's upscaler network on Donkey Kong Bananza: 389 loops, 10.7 ms a dispatch on the Adreno 840 against 2.0 ms this way);
    Qualcomm's driver shuffles natively and is faster with its base module (1.7 ms against 1.9). Two rows alternate, so a store comes after the other row's reads only
    with the barrier of the exchange between them; an exchange of the value a row still holds in the same block reads it without a store or barrier (LDSM's four reads of
    one address, MOVM's two); the last exchange before the block ends or another function is called gets a trailing barrier. The module is rewritten in place.
    → bytes of workgroup memory added (0: not a compute module with such shuffles, or over shared_max with them; the module is then unchanged)"""
    if m.model != 'cs': return 0
    shuf = [x for x in m.ins if x[0] & 0xffff == OP_GROUP_NON_UNIFORM_SHUFFLE and m.op(x[1]) in (OP_TYPE_INT, OP_TYPE_FLOAT) and m.types[x[1]][2] == 32
            and m.consts.get(x[3], (0, [0]))[1] == [SCOPE_SUBGROUP]]
    ls = next((x[1:4] for x in m.modes if x[0] == EXEC_MODE_LOCAL_SIZE), None)   # (m.modes: the entry point's, without its id)
    used = workgroup_bytes(m)
    if not shuf or ls is None or used is None: return 0
    words = -(-ls[0] * ls[1] * ls[2] // 128) * 128   # a row: SubgroupId * SubgroupSize + lane, subgroups of up to 128 lanes
    if used + 8 * words > shared_max: return 0
    u32 = m.add_type(OP_TYPE_INT, 32, 0)
    arr = m.add_type(OP_TYPE_ARRAY, u32, m.add_const(u32, 2 * words))
    p_arr = m.add_type(OP_TYPE_POINTER, SC_WORKGROUP, arr); p_u = m.add_type(OP_TYPE_POINTER, SC_WORKGROUP, u32)
    xs = m.new_id(); m._insert_decl([4 << 16 | OP_VARIABLE, p_arr, xs, SC_WORKGROUP])
    row_off = [None, m.add_const(u32, words)]; C = {v: m.add_const(u32, v) for v in (SCOPE_SUBGROUP, SEM_ACQ_REL_WORKGROUP)}
    sgid, sgsz, sgl = (input_builtin(m, b, u32) for b in (BUILTIN_SUBGROUP_ID, BUILTIN_SUBGROUP_SIZE, BUILTIN_SUBGROUP_LOCAL_INVOCATION_ID))
    if CAP_GROUP_NON_UNIFORM not in m.caps:
        at = max(k for k, x in enumerate(m.ins) if x[0] & 0xffff == OP_CAPABILITY); m.ins.insert(at + 1, [2 << 16 | OP_CAPABILITY, CAP_GROUP_NON_UNIFORM])
    nm = lit_string('dm_shuffle_rows'); m.ins.insert(next(k for k, y in enumerate(m.ins) if y[0] & 0xffff in (OP_NAME, OP_DECORATE)), [(2 + len(nm)) << 16 | OP_NAME, xs, *nm])
    barrier = [4 << 16 | OP_CONTROL_BARRIER, C[SCOPE_SUBGROUP], C[SCOPE_SUBGROUP], C[SEM_ACQ_REL_WORKGROUP]]
    m.index()
    want = {id(x) for x in shuf}
    calls, cur = {}, None   # functions that exchange, themselves or through a call: a call of one ends the caller's run of exchanges
    for x in m.ins:
        op = x[0] & 0xffff
        if op == OP_FUNCTION: cur = x[2]; calls[cur] = [False, set()]
        elif op == OP_GROUP_NON_UNIFORM_SHUFFLE and id(x) in want: calls[cur][0] = True
        elif op == OP_FUNCTION_CALL: calls[cur][1].add(x[3])
    exch = {f for f, (h, _) in calls.items() if h}
    while True:
        more = {f for f, (_, c) in calls.items() if f not in exch and c & exch}
        if not more: break
        exch |= more
    out, trail = [], []   # trail: positions in out after an exchange's read that take a barrier
    V = BlockValues(m)
    rows, dirty, last = [None, None], [False, False], None   # the value each row holds in this block, rows read since the last barrier, the last exchange's read
    def close():   # the block ends or a function that exchanges runs: the last exchange gets a trailing barrier, and the rows' contents count as unknown after it
        nonlocal rows, dirty, last
        if last is not None: trail.append(last)
        rows, dirty, last = [None, None], [False, False], None
    def em(op, ty, *ops):
        r = m.new_id(); out.append([(3 + len(ops)) << 16 | op, ty, r, *ops]); return r
    for x in m.ins:
        op = x[0] & 0xffff
        if op in (OP_LABEL, OP_FUNCTION_END) or (op == OP_FUNCTION_CALL and x[3] in exch): close()
        V.see(x)
        if op != OP_GROUP_NON_UNIFORM_SHUFFLE or id(x) not in want: out.append(x); continue
        key = V(x[4])   # (a value number: the same in two shuffles of this block only when every lane's value is the same)
        row = next((r for r in (0, 1) if rows[r] == key), None)
        sg = em(OP_IMUL, u32, em(OP_LOAD, u32, sgid), em(OP_LOAD, u32, sgsz))
        if row is None:   # store into a row nothing has read since the last barrier
            clean = [r for r in (0, 1) if not dirty[r]]
            if not clean: trail.append(last); clean = [0, 1]
            row = next((r for r in clean if rows[r] is None), clean[0])
            base = sg if row == 0 else em(OP_IADD, u32, sg, row_off[1])
            v = x[4] if x[1] == u32 else em(OP_BITCAST, u32, x[4])
            out.append([3 << 16 | OP_STORE, em(OP_ACCESS_CHAIN, p_u, xs, em(OP_IADD, u32, base, em(OP_LOAD, u32, sgl))), v])
            out.append(list(barrier))
            rows[row] = key; dirty = [False, False]   # the barrier orders every earlier read
        else: base = sg if row == 0 else em(OP_IADD, u32, sg, row_off[1])
        dirty[row] = True
        r = em(OP_LOAD, u32, em(OP_ACCESS_CHAIN, p_u, xs, em(OP_IADD, u32, base, x[5])))
        out.append([4 << 16 | (OP_COPY_OBJECT if x[1] == u32 else OP_BITCAST), x[1], x[2], r])
        last = len(out)
    for k in sorted(set(trail), reverse=True): out.insert(k, list(barrier))
    m.ins = out; m.index()
    return 8 * words


HMMA_NAME = 'dmsh_hmma16816_f16'
HMMA_KEEP = 2   # converted A/B tiles hmma_lds keeps between the calls of a block (see hmma_lds)
OP_MEMORY_BARRIER, OP_COMPOSITE_CONSTRUCT, OP_TYPE_FUNCTION_ = 225, 80, 33
OP_VECTOR_SHUFFLE, OP_ATOMIC_COMPARE_EXCHANGE, OP_LOOP_MERGE, OP_SELECTION_MERGE, OP_BRANCH, OP_BRANCH_CONDITIONAL, OP_SWITCH = 79, 230, 246, 247, 249, 250, 251
GLSL_FMA, GLSL_PACK_HALF_2X16, GLSL_UNPACK_HALF_2X16 = 50, 58, 62
# Instructions with no result id, so their ids start at operand 1: OpImageWrite (99) was missing, and a promoted load's use as its image or coordinate was
# not rewritten (promote_locals left 'ID … has not been defined': Orbitals' 189 compute shaders writing a buffer image at a coordinate kept in a local), and
# its coordinate was taken for an instruction's result. The others with id operands: OpCopyMemory (63), OpCopyMemorySized (64), the geometry stream
# instructions (218..221), OpAtomicStore (228), OpEmitMeshTasksEXT (5294), OpSetMeshOutputsEXT (5295)
NO_RESULT_OPS = {OP_STORE, OP_CONTROL_BARRIER, OP_MEMORY_BARRIER, OP_RETURN, OP_RETURN_VALUE, 246, 247, 249, 250, 251, 252, OP_FUNCTION_END,
                 63, 64, OP_IMAGE_WRITE, 218, 219, 220, 221, 228, 5294, 5295}


def _remap_operands(x, remap):
    op = x[0] & 0xffff
    if op == OP_EXT_INST:
        for i in range(5, len(x)):
            if x[i] in remap: x[i] = remap[x[i]]
    elif op == OP_COMPOSITE_EXTRACT:
        if x[3] in remap: x[3] = remap[x[3]]
    elif op in (OP_COMPOSITE_INSERT, OP_VECTOR_SHUFFLE):
        if x[3] in remap: x[3] = remap[x[3]]
        if x[4] in remap: x[4] = remap[x[4]]
    elif op in (OP_LOOP_MERGE, OP_SELECTION_MERGE): pass
    elif op == OP_SWITCH:
        if x[1] in remap: x[1] = remap[x[1]]
    elif op in NO_RESULT_OPS:
        for i in range(1, len(x)):
            if x[i] in remap: x[i] = remap[x[i]]
    else:
        for i in range(3, len(x)):
            if x[i] in remap: x[i] = remap[x[i]]


OP_CONVERT_U_TO_PTR, OP_ATOMIC_OR = 120, 241
GMEM_MAP_SINK_WORDS = (6, 7)   # dmsh_abi.h DMSH_GMEM_MAP_*: entry 0's last two words, the device address of a scratch word the host keeps for accesses out of every pool


def gmem_sink(m, body, cond):
    """A GlobalToStorage raw helper (TryGenerateRawStorageOp) about to lose its inPool branch: its physical address taken from the table's sink (entry 0, words 6 and 7)
    when the address is in no pool (cond false), and its write log made to write nothing then: the old log's compare-exchanges (a hash set of pages) get the comparator ~0,
    which no page is, and the bitmap log's OR (one bit a table entry, a319e773) ORs 0. Only the log's atomics, on storage buffer words: an atomic through the physical
    pointer (a small integer's store loop) is the access itself and goes to the sink. True when done; False leaves the helper as it is (the branch is then kept)"""
    cu = [x for x in body if x[0] & 0xffff == OP_CONVERT_U_TO_PTR]
    ac = next((x for x in body if x[0] & 0xffff == OP_ACCESS_CHAIN and len(x) == 6), None)   # the search's first table word: table, uint pointer type, constant 0
    if len(cu) != 1 or ac is None or ac[4] not in m.consts: return False
    defs = {x[2]: x for x in body if len(x) > 2 and (x[0] & 0xffff) not in NO_RESULT_OPS}
    bc = defs.get(cu[0][3])
    cc = defs.get(bc[3]) if bc is not None and bc[0] & 0xffff == OP_BITCAST else None
    if cc is None or cc[0] & 0xffff != OP_COMPOSITE_CONSTRUCT or len(cc) != 5: return False
    u32 = m.types.get(cc[1], [0, 0, 0])[2]
    if m.pointee(ac[1]) != (SC_UNIFORM, u32) and m.pointee(ac[1]) != (SC_STORAGE_BUFFER, u32): return False
    ity = m.consts[ac[4]][0]
    ins = []
    for k, w in zip((3, 4), GMEM_MAP_SINK_WORDS):
        p_, v_, s_ = m.new_id(), m.new_id(), m.new_id()
        ins += [[6 << 16 | OP_ACCESS_CHAIN, ac[1], p_, ac[3], ac[4], m.add_const(ity, w)], [4 << 16 | OP_LOAD, u32, v_, p_], [6 << 16 | OP_SELECT, u32, s_, cond, cc[k], v_]]
        cc[k] = s_
    at = body.index(cc); body[at:at] = ins
    never, nothing = m.add_const(u32, 0xffffffff), m.add_const(u32, 0)
    def log_word(x):   # an atomic on a storage buffer word (the log), not on the physical pointer
        ch = defs.get(x[3])
        return ch is not None and ch[0] & 0xffff == OP_ACCESS_CHAIN and m.pointee(ch[1])[0] == SC_STORAGE_BUFFER
    for x in list(body):
        if x[0] & 0xffff == OP_ATOMIC_COMPARE_EXCHANGE and log_word(x):
            s_ = m.new_id(); body.insert(body.index(x), [6 << 16 | OP_SELECT, u32, s_, cond, x[8], never]); x[8] = s_
        elif x[0] & 0xffff == OP_ATOMIC_OR and log_word(x):
            s_ = m.new_id(); body.insert(body.index(x), [6 << 16 | OP_SELECT, u32, s_, cond, x[6], nothing]); x[6] = s_
    return True


def simplify_helpers(m):
    """Read-only Function pointer parameters of non-entry functions passed by value; in the translator's GlobalToStorage raw helpers (the functions that make a
    physical pointer: GMEM_MAP search, GMEM_LOG probes, the access) the 8-probe log CAS chain collapsed to one probe and the inPool branch removed, the access going to
    the table's sink word when the address is in no pool (gmem_sink), so inlining hundreds of helper calls does not multiply basic blocks, SSA defs, and Function
    variables in the driver (Turnip nir_opt_algebraic). The binary search keeps all its steps (13, GlobalToStorage.GmemMapLog2): the table holds up to
    DMSH_GMEM_MAP_ENTRIES pools, and a shorter search finds only the first 2^steps (cut to 6, it found the first 64: Donkey Kong Bananza's terrain records sat past them,
    docs/reference/shaders.md, Global memory at an address loaded from memory; the cut came back once with a merge, A search cut that came back). The helpers' own fast
    paths (the entry chosen last, the 2 MiB chunk's hint) are what make most lookups short now. The inPool branch goes only when it is the branch around the access
    (the physical pointer inside its true block): the helpers since a319e773 open with the last-entry and hint branches, whose blocks hold no access, so they keep
    every branch. → whether the module changed"""
    ent = m.entry_function()
    ro_fns, changed, todo = {}, False, []
    for a, e in m.function_ranges():   # only a raw helper or a function with a Function pointer parameter can change
        f = m.ins[a][2]
        if f != ent and (any(m.op(t) == OP_TYPE_POINTER and m.types[t][2] == SC_FUNCTION for t in m.types[m.ins[a][4]][3:])
                         or any(x[0] & 0xffff == OP_CONVERT_U_TO_PTR for x in m.ins[a:e])): todo.append(f)
    for f in todo:
        a, e = m.function_range(f)
        body = m.ins[a:e + 1]
        raw = any(x[0] & 0xffff == OP_CONVERT_U_TO_PTR for x in body)
        cas = [i for i, x in enumerate(body) if (x[0] & 0xffff) == OP_ATOMIC_COMPARE_EXCHANGE]
        if raw and len(cas) == 8:
            k0 = cas[0]
            ksel = next((i for i in range(k0 + 1, min(k0 + 12, len(body))) if (body[i][0] & 0xffff) == OP_SELECTION_MERGE), None)
            if ksel is not None:
                mlbl = body[ksel][1]
                km = next((i for i in range(ksel + 2, len(body)) if (body[i][0] & 0xffff) == OP_LABEL and body[i][1] == mlbl), None)
                if km is not None:
                    gone = {y[2] for y in body[k0 + 1:km + 1] if len(y) > 2 and (y[0] & 0xffff) not in NO_RESULT_OPS} | {y[1] for y in body[k0 + 1:km + 1] if y[0] & 0xffff == OP_LABEL}
                    del body[k0 + 1:km + 1]; changed = True
                    m.ins[a:e + 1] = body
                    m.ins = [y for y in m.ins if not (y[0] & 0xffff in (OP_NAME, OP_DECORATE) and y[1] in gone)]
                    a, e = m.function_range(f); body = m.ins[a:e + 1]
        ksel = next((i for i, x in enumerate(body) if (x[0] & 0xffff) == OP_SELECTION_MERGE), None) if raw else None
        if ksel is not None and ksel + 2 < len(body) and (body[ksel + 1][0] & 0xffff) == OP_BRANCH_CONDITIONAL:
            merge_lbl = body[ksel][1]
            kbr = ksel + 1
            cond = body[kbr][1]
            true_lbl = body[kbr][2]
            km_lbl = next((i for i in range(ksel + 2, len(body)) if (body[i][0] & 0xffff) == OP_LABEL and body[i][1] == merge_lbl), None)
            around = km_lbl is not None and any(body[i][0] & 0xffff == OP_CONVERT_U_TO_PTR for i in range(kbr, km_lbl))   # the branch guards the access
            if around and km_lbl + 1 < len(body) and (body[km_lbl + 1][0] & 0xffff) in (OP_RETURN, OP_RETURN_VALUE) and gmem_sink(m, body, cond):
                changed = True
                km_lbl = next(i for i in range(ksel + 2, len(body)) if (body[i][0] & 0xffff) == OP_LABEL and body[i][1] == merge_lbl)
                a, e = m.function_range(f)   # (constants were declared before the functions)
                ret_true = body[km_lbl - 1]
                ret_false = body[km_lbl + 1]
                op_rt = ret_true[0] & 0xffff
                op_rf = ret_false[0] & 0xffff
                if op_rt == OP_RETURN_VALUE and op_rf == OP_RETURN_VALUE:
                    t_ins = next((x for x in body if len(x) > 2 and x[2] == ret_true[1]), None)
                    if t_ins is not None:
                        ret_ty = t_ins[1]
                        res_id = m.new_id()
                        sel_ins = [6 << 16 | OP_SELECT, ret_ty, res_id, cond, ret_true[1], ret_false[1]]
                        ret_true[1] = res_id
                        del body[km_lbl:km_lbl + 2]
                        del body[ksel:ksel + 3]
                        ret_idx = body.index(ret_true)
                        body.insert(ret_idx, sel_ins)
                        m.ins[a:e + 1] = body
                        gone_lbls = {merge_lbl, true_lbl}
                        m.ins = [y for y in m.ins if not ((y[0] & 0xffff) in (OP_NAME, OP_DECORATE) and y[1] in gone_lbls)]
                        a, e = m.function_range(f); body = m.ins[a:e + 1]
                elif op_rt == OP_RETURN and op_rf == OP_RETURN:
                    del body[km_lbl:km_lbl + 2]
                    del body[ksel:ksel + 3]
                    m.ins[a:e + 1] = body
                    gone_lbls = {merge_lbl, true_lbl}
                    m.ins = [y for y in m.ins if not ((y[0] & 0xffff) in (OP_NAME, OP_DECORATE) and y[1] in gone_lbls)]
                    a, e = m.function_range(f); body = m.ins[a:e + 1]
        params = []
        k = 1
        while k < len(body) and (body[k][0] & 0xffff) == OP_FUNCTION_PARAMETER:
            params.append((k, body[k][1], body[k][2])); k += 1
        if not params: continue
        p_ids = {pid for _, _, pid in params}
        bad = set()
        for x in [x for x in body[k:] if not p_ids.isdisjoint(x)]:
            op = x[0] & 0xffff
            if op == OP_LOAD and len(x) == 4 and x[3] in p_ids: continue
            for w in x[1:]:
                if w in p_ids: bad.add(w)
        ro, new_ptys = {}, []
        for idx, (_, pty, pid) in enumerate(params):
            if pid not in bad and m.op(pty) == OP_TYPE_POINTER and m.types[pty][2] == SC_FUNCTION:
                vty = m.types[pty][3]
                ro[idx] = (pid, vty); body[idx + 1][1] = vty; new_ptys.append(vty)
            else: new_ptys.append(pty)
        if not ro: continue
        ro_pid = {pid: vty for pid, vty in ro.values()}
        remap, out = {}, []
        apart = (ro_pid.keys() | {x[2] for x in body if x[0] == LOAD_HEAD and x[3] in ro_pid}).isdisjoint
        for x in body:
            if apart(x): out.append(x); continue
            op = x[0] & 0xffff
            if op == OP_LOAD and len(x) == 4 and x[3] in ro_pid:
                remap[x[2]] = x[3]; continue
            if remap: _remap_operands(x, remap)
            out.append(x)
        body = out
        body[0][4] = m.add_type(OP_TYPE_FUNCTION_, body[0][1], *new_ptys)
        a, e = m.function_range(f)
        m.ins[a:e + 1] = body
        ro_fns[f] = ro
    if ro_fns:
        out, done = [], 0
        for k in [k for k, x in enumerate(m.ins) if x[0] & 0xffff == OP_FUNCTION_CALL and x[3] in ro_fns]:
            out += m.ins[done:k]; done = k + 1
            x = list(m.ins[k])
            for idx, (_, vty) in ro_fns[x[3]].items():
                r = m.new_id()
                out.append([4 << 16 | OP_LOAD, vty, r, x[4 + idx]])
                x[4 + idx] = r
            out.append(x)
        m.ins = out + m.ins[done:]
    if not changed and not ro_fns: return False
    m.index()
    return True


OP_INOT_EQUAL, OP_PHI, LOOP_DONT_UNROLL = 171, 245, 0x2


def loop_pool_search(m):
    """The pool table search in each GlobalToStorage raw helper (after promote_locals: a chain of n OpSelects, step k taking entry idx + 2^(n-k) when its start is at or
    below the address, each select's false operand the select before it) made one loop of n iterations with LoopControl DontUnroll: the step's own instructions once, the
    index and the step in two Function variables. The search stays whole (every entry of the table reachable) and its code is one step, not n: the driver inlines the
    helper at every call site (Ocarina of Time's mesh shader 73dc0b90c4082e43: 637 calls), and 13 unrolled steps there ran Qualcomm's compiler out of memory
    (std::bad_alloc: docs/reference/shaders.md, The pool table search cut back to 6 steps by a merge). → the number of searches made loops"""
    ent = m.entry_function()
    i32b = m.find_type(OP_TYPE_BOOL)
    done = 0
    if OP_CONVERT_U_TO_PTR not in m.opcodes(): return 0
    for f in [x[2] for x in m.ins if x[0] & 0xffff == OP_FUNCTION and x[2] != ent]:
        a, e = m.function_range(f)
        body = m.ins[a:e + 1]
        if not any(x[0] & 0xffff == OP_CONVERT_U_TO_PTR for x in body): continue
        at = {x[2]: k for k, x in enumerate(body) if len(x) > 2 and (x[0] & 0xffff) not in NO_RESULT_OPS and x[0] & 0xffff != OP_LABEL}
        def const_of(i): return m.consts[i][1][0] if i in m.consts and len(m.consts[i][1]) == 1 else None
        def step_of(s, prev):   # (index of its IAdd, step) when s = Select(c, prev + step, prev)
            if s[0] & 0xffff != OP_SELECT or len(s) != 6 or s[5] != prev or s[4] not in at: return None
            t = body[at[s[4]]]
            if t[0] & 0xffff != OP_IADD or t[3] != prev or const_of(t[4]) is None: return None
            return at[s[4]], const_of(t[4])
        chain = None
        for k, s in enumerate(body):
            if s[0] & 0xffff != OP_SELECT or len(s) != 6 or const_of(s[5]) != 0: continue
            st = step_of(s, s[5])
            if st is None: continue
            ch = [(st[0], k, st[1])]
            while True:
                nxt = next((j for j in range(ch[-1][1] + 1, len(body)) if body[j][0] & 0xffff == OP_SELECT and body[j][5] == body[ch[-1][1]][2]), None)
                st = step_of(body[nxt], body[ch[-1][1]][2]) if nxt is not None else None
                if st is None: break
                ch.append((st[0], nxt, st[1]))
            if len(ch) >= 2: chain = ch; break
        if chain is None: continue
        n = len(chain); ity = body[chain[0][1]][1]
        if [c[2] for c in chain] != [chain[0][2] >> k for k in range(n)] or chain[-1][2] != 1: continue
        if any(chain[k + 1][0] != chain[k][1] + 1 for k in range(n - 1)): continue   # the steps follow each other
        lo_k, hi_k = chain[0][0], chain[-1][1]
        if any(body[j][0] & 0xffff in (OP_LABEL, OP_STORE, OP_FUNCTION_CALL) or (body[j][0] & 0xffff) in NO_RESULT_OPS for j in range(lo_k, hi_k + 1)): continue
        defs = {body[j][2] for j in range(lo_k, hi_k + 1)}
        last = body[hi_k][2]
        if any(w in defs - {last} for x in body[:lo_k] + body[hi_k + 1:] for w in x[1:]): continue   # nothing after the search reads a step's values
        s1 = body[chain[0][1]][2]
        tpl = [list(x) for x in body[chain[1][0]:chain[1][1] + 1]]
        tdefs = {x[2] for x in tpl}
        if any(w in defs and w not in tdefs and w != s1 for x in tpl for w in x[3:]): continue   # step 2 reads only its own values and step 1's index
        # declarations first (they move the function)
        pty = m.add_type(OP_TYPE_POINTER, SC_FUNCTION, ity)
        bty = i32b if i32b is not None else m.add_type(OP_TYPE_BOOL)
        c0, c1, cstart = m.add_const(ity, 0), m.add_const(ity, 1), m.add_const(ity, chain[0][2])
        vlo, vst, lbl_h, lbl_b, lbl_c, lbl_m = (m.new_id() for _ in range(6))
        lo, st, snew, stn, more = (m.new_id() for _ in range(5))
        for x in tpl:
            for i in range(3, len(x)):
                if x[i] == s1: x[i] = lo
        tpl[0][4] = st   # step 2's IAdd: idx + step
        tpl[-1][2] = snew
        a, e = m.function_range(f)
        body = m.ins[a:e + 1]
        loop = [[3 << 16 | OP_STORE, vlo, c0], [3 << 16 | OP_STORE, vst, cstart], [2 << 16 | OP_BRANCH, lbl_h],
                [2 << 16 | OP_LABEL, lbl_h], [4 << 16 | OP_LOOP_MERGE, lbl_m, lbl_c, LOOP_DONT_UNROLL], [2 << 16 | OP_BRANCH, lbl_b],
                [2 << 16 | OP_LABEL, lbl_b], [4 << 16 | OP_LOAD, ity, lo, vlo], [4 << 16 | OP_LOAD, ity, st, vst], *tpl,
                [3 << 16 | OP_STORE, vlo, snew], [5 << 16 | OP_SHR_LOGICAL, ity, stn, st, c1], [3 << 16 | OP_STORE, vst, stn],
                [5 << 16 | OP_INOT_EQUAL, bty, more, stn, c0], [2 << 16 | OP_BRANCH, lbl_c],
                [2 << 16 | OP_LABEL, lbl_c], [4 << 16 | OP_BRANCH_CONDITIONAL, more, lbl_h, lbl_m],
                [2 << 16 | OP_LABEL, lbl_m], [4 << 16 | OP_LOAD, ity, last, vlo]]
        pre = next(body[j][1] for j in range(lo_k, -1, -1) if body[j][0] & 0xffff == OP_LABEL)
        for x in body:   # the block's end moves to the loop's merge block
            if x[0] & 0xffff == OP_PHI: x[4::2] = [lbl_m if p == pre else p for p in x[4::2]]
        body[lo_k:hi_k + 1] = loop
        k0 = next(k for k, x in enumerate(body) if x[0] & 0xffff == OP_LABEL)
        body[k0 + 1:k0 + 1] = [[4 << 16 | OP_VARIABLE, pty, vlo, SC_FUNCTION], [4 << 16 | OP_VARIABLE, pty, vst, SC_FUNCTION]]
        m.ins[a:e + 1] = body
        gone = defs - tdefs - {last}
        m.ins = [y for y in m.ins if not ((y[0] & 0xffff) in (OP_NAME, OP_DECORATE) and y[1] in gone)]
        done += 1
    if done: m.index()
    return done


OP_VECTOR_INSERT_DYNAMIC, OP_IEQUAL_, OP_ULESS_THAN, OP_ULESS_THAN_EQUAL, OP_LOGICAL_OR, OP_LOGICAL_AND, OP_LOGICAL_NOT = 78, 170, 176, 178, 166, 167, 168
SC_PHYSICAL_STORAGE_BUFFER = 5349
GMEM_RUN_WORDS = 4   # the most words of one run cache_raw_loads reads at once (the translator splits a 128-bit global load into four 32-bit raw loads)
GMEM_CACHE_MIN_CALLS = 4   # a module with fewer raw load calls is left as it is: its few inlined helpers cost little, and its library entry stays the same
                           # (agl's compute shaders with one or two raw loads, which several games ship: their libraries need no update for this pass)
# instructions that may not lie between the calls of one run: they write memory, order memory, end the invocation or call something else
_RUN_BREAKERS = {63, 64, OP_IMAGE_WRITE, 218, 219, 220, 221, OP_CONTROL_BARRIER, OP_MEMORY_BARRIER, OP_KILL, 4416, 4448, 5294, 5295, 5364, 5365, 5380} | set(range(227, 243))


def _store_class(m, defs, p):   # the storage class of the variable a pointer is into (through access chains), or None
    while p in defs and defs[p][0] & 0xffff in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_COPY_OBJECT): p = defs[p][3]
    return m.vars[p][1] if p in m.vars else None


def _raw_load_helper(m, f, tables, wide=False):
    """f's facts when it is a GlobalToStorage raw load helper of one of the pool tables (the variables in tables): two 32-bit integer parameters (the address's low
    and high words), one physical pointer read once, its value (bits unchanged) or 0 returned, nothing written but Function or Private variables, nothing called;
    the table read as [table, 0, word] (a uint pointer of the table's storage class). Else None.
    wide: the translator's 16-byte load instead (a 128-bit global load whose four words the shader uses): the pointer is to a vector of four 32-bit words read
    once, word 0 is returned and words 1..3 are stored to elements 0..2 of one Private array of three words ('words'), 0 returned and stored in no pool"""
    a, e = m.function_range(f)
    body = m.ins[a:e + 1]
    rty = body[0][1]
    params = [x for x in body[1:3] if x[0] & 0xffff == OP_FUNCTION_PARAMETER]
    if len(params) != 2 or (body[3][0] & 0xffff) == OP_FUNCTION_PARAMETER: return None
    if any((m.int_type(t) or (0,))[0] != 32 for t in (rty, params[0][1], params[1][1])): return None
    cu = [x for x in body if x[0] & 0xffff == OP_CONVERT_U_TO_PTR]
    if len(cu) != 1: return None
    sc, pt = m.pointee(cu[0][1])
    if sc != SC_PHYSICAL_STORAGE_BUFFER: return None
    ptr, member = cu[0][2], None
    if m.op(pt) == OP_TYPE_STRUCT:   # a block of one word (GLSL's buffer_reference): its member 0
        uses = [x for x in body if ptr in x[1:] and x is not cu[0]]
        if len(uses) != 1 or uses[0][0] & 0xffff != OP_ACCESS_CHAIN or len(uses[0]) != 5 or uses[0][3] != ptr or m.consts.get(uses[0][4], (0, [1]))[1] != [0]: return None
        member = (uses[0][1], uses[0][4]); ptr = uses[0][2]; pt = m.pointee(uses[0][1])[1]
    if wide:
        vt = m.types.get(pt, [0])
        if vt[0] & 0xffff != OP_TYPE_VECTOR or vt[3] != 4 or m.int_type(vt[2]) != (32, 0): return None
    elif (m.int_type(pt) or (0,))[0] != 32: return None
    uses = [x for x in body if ptr in x[1:] and x[2:3] != [ptr]]
    if len(uses) != 1 or uses[0][0] & 0xffff != OP_LOAD or uses[0][3] != ptr: return None
    load = uses[0]
    defs = {x[2]: x for x in body if len(x) > 2 and (x[0] & 0xffff) not in NO_RESULT_OPS and x[0] & 0xffff != OP_LABEL}
    for x in body:
        op = x[0] & 0xffff
        if op in _RUN_BREAKERS or op == OP_FUNCTION_CALL or (op == OP_STORE and _store_class(m, defs, x[1]) not in (SC_FUNCTION, SC_PRIVATE)): return None
    chains = [x for x in body if x[0] & 0xffff == OP_ACCESS_CHAIN and x[3] in tables]
    if not chains or len({x[3] for x in chains}) != 1 or any(len(x) != 6 or m.consts.get(x[4], (0, [1]))[1] != [0] for x in chains): return None
    tptr = chains[0][1]
    if m.pointee(tptr)[0] not in (SC_UNIFORM, SC_STORAGE_BUFFER) or (m.int_type(m.pointee(tptr)[1]) or (0,))[0] != 32: return None
    def bits_of(v):   # the value through bit-preserving casts
        while v in defs and defs[v][0] & 0xffff in (OP_BITCAST, OP_COPY_OBJECT): v = defs[v][3]
        return v
    zero = lambda v: v in m.consts and m.consts[v][1] == [0] or any(y[0] & 0xffff == OP_CONSTANT_NULL and y[2] == v for y in m.ins[:a])
    rets = [x[1] for x in body if x[0] & 0xffff == OP_RETURN_VALUE]
    facts = {'ret': rty, 'lo': params[0][1], 'hi': params[1][1], 'table': chains[0][3], 'tptr': tptr, 'ity': m.consts[chains[0][4]][0], 'word': pt,
             'pptr': cu[0][1], 'member': member, 'mem': load[4:]}
    if not wide:
        if not rets or any(bits_of(v) != load[2] and not zero(v) for v in rets) or not any(bits_of(v) == load[2] for v in rets): return None
        return facts
    def word(v, k):   # v is word k of the vector read (through casts, and through a vector built of another's components)
        x = defs.get(bits_of(v))
        if x is None or x[0] & 0xffff != OP_COMPOSITE_EXTRACT or len(x) != 5: return False
        y = defs.get(bits_of(x[3]))
        if y is not None and y[0] & 0xffff == OP_COMPOSITE_CONSTRUCT and len(y) == 7: return word(y[3 + x[4]], k)
        return bits_of(x[3]) == load[2] and x[4] == k
    if not rets or any(not word(v, 0) and not zero(v) for v in rets) or not any(word(v, 0) for v in rets): return None
    def three_words(v):   # a Private array of three of the vector's words
        t = m.types[m.pointee(m.vars[v][0])[1]]
        return m.vars[v][1] == SC_PRIVATE and t[0] & 0xffff == OP_TYPE_ARRAY and t[2] == vt[2] and m.consts.get(t[3], (0, [0]))[1] == [3]
    arrays, kept = set(), set()
    for x in body:
        if x[0] & 0xffff != OP_STORE: continue
        ch = defs.get(x[1])
        if x[1] in m.vars and three_words(x[1]): return None   # the array written whole
        if ch is None or ch[0] & 0xffff != OP_ACCESS_CHAIN or ch[3] not in m.vars or not three_words(ch[3]): continue
        k = m.consts.get(ch[4], (0, [3]))[1][0] if len(ch) == 5 else 3
        if k > 2 or not (word(x[2], k + 1) or zero(x[2])): return None
        arrays.add(ch[3])
        if word(x[2], k + 1): kept.add(k)
    if len(arrays) != 1 or kept != {0, 1, 2}: return None
    return dict(facts, words=arrays.pop())


def cache_raw_loads(m, tables, made=None):
    """The GlobalToStorage raw load helpers' calls (a guest global load whose address the shader read from memory: docs/reference/shaders.md, Global memory at an
    address loaded from memory) replaced by calls of one generated function per helper and run length: the pool table entry of the last access kept in six Private
    words (start, end, delta), and a run of up to four words at one base address (the translator splits a 128-bit load into four calls at +0, +4, +8, +12 of the
    same 64-bit address) read at once when the entry holds all of them: no table read, no branch taken. Otherwise (the first access of an invocation, another pool,
    a run that leaves its entry) a cold loop looks each word up as the helper does (the 2 MiB chunk's hint, else the 13-step search), keeps its entry and reads it; an
    address in no entry reads the table's sink (entry 0, words 6 and 7) and gives 0, as the helper gives 0. The value of every word is the helper's.

    Why: the driver inlines every call, each with the helper's branches and search loop, so a vertex shader of 253 calls became ~1,000 small blocks; Turnip's ir3
    then spilled heavily (Ocarina of Time b1f06157308e3b22: 48 registers, 1,859 + 3,832 spill instructions, 2 us a vertex against 0.03 on Qualcomm's driver). With one
    likely-taken branch a run: 77 lookups instead of 253, 2.8x faster on Turnip, 2x on Qualcomm's driver (docs/reference/shaders.md, Raw global memory loads one block
    each on Turnip). tables: the pool table variables (reflection kind GMEM_MAP). made (a dict, when given) gets
    {generated function: (its words, the helper's facts)} for direct_raw_loads. → the number of calls replaced"""
    if not tables: return 0
    ent = m.entry_function()
    fns = [x[2] for x in m.ins if x[0] & 0xffff == OP_FUNCTION]
    helpers = {f: h for f in fns if f != ent for h in [_raw_load_helper(m, f, tables)] if h}
    if not helpers: return 0
    # runs of calls: one block, consecutive calls of one helper, nothing between them that writes or orders memory, addresses (H:B) + c, c + 4, ... (no carry out of c)
    runs = []
    for f in fns:
        if f in helpers: continue
        a, e = m.function_range(f)
        body = m.ins[a:e + 1]
        defs = {x[2]: x for x in body if len(x) > 2 and (x[0] & 0xffff) not in NO_RESULT_OPS and x[0] & 0xffff != OP_LABEL}
        def root(v):
            while v in defs and defs[v][0] & 0xffff in (OP_BITCAST, OP_COPY_OBJECT): v = defs[v][3]
            return v
        def cval(v):
            v = root(v)
            return m.consts[v][1][0] if v in m.consts and len(m.consts[v][1]) == 1 else None
        def addr(lo, hi):   # (B, H, c): the address is (H:B) + c, c a 32-bit constant, the high word with the translator's carry (B + c < B)
            x = defs.get(root(lo))
            if x is not None and x[0] & 0xffff == OP_IADD and (cval(x[3]) is not None) != (cval(x[4]) is not None):
                b, c = (root(x[4]), cval(x[3])) if cval(x[3]) is not None else (root(x[3]), cval(x[4]))
                y = defs.get(root(hi))
                if y is None or y[0] & 0xffff != OP_IADD: return (b, root(hi), c) if c == 0 else None
                for h, s in ((y[3], y[4]), (y[4], y[3])):
                    s = defs.get(root(s))
                    if s is None or s[0] & 0xffff != OP_SELECT or cval(s[4]) != 1 or cval(s[5]) != 0: continue
                    lt = defs.get(root(s[3]))
                    if lt is not None and lt[0] & 0xffff == OP_ULESS_THAN and root(lt[3]) == root(lo) and root(lt[4]) == b: return (b, root(h), c)
                return None
            return (root(lo), root(hi), 0)
        cur = []
        for k, x in enumerate(body):
            op = x[0] & 0xffff
            if op == OP_FUNCTION_CALL and x[3] in helpers and len(x) == 6:
                ad = addr(x[4], x[5])
                if (cur and ad is not None and cur[-1][2] is not None and x[3] == cur[-1][1][3] and ad[:2] == cur[-1][2][:2] and ad[2] == cur[-1][2][2] + 4
                        and len(cur) < GMEM_RUN_WORDS):
                    cur.append((k, x, ad)); continue
                if cur: runs.append((f, cur))
                cur = [(k, x, ad)]; continue
            if op == OP_LABEL or op in _RUN_BREAKERS or op == OP_FUNCTION_CALL or (op == OP_STORE and _store_class(m, defs, x[1]) not in (SC_FUNCTION, SC_PRIVATE)):
                if cur: runs.append((f, cur))
                cur = []
        if cur: runs.append((f, cur))
    if sum(len(c) for _, c in runs) < GMEM_CACHE_MIN_CALLS: return 0
    # declarations
    bty = m.add_type(OP_TYPE_BOOL)
    u32 = m.add_type(OP_TYPE_INT, 32, 0)
    v2 = m.add_type(OP_TYPE_VECTOR, u32, 2)
    v4 = m.add_type(OP_TYPE_VECTOR, u32, 4)
    u64 = m.add_type(OP_TYPE_INT, 64, 0)
    ppriv = m.add_type(OP_TYPE_POINTER, SC_PRIVATE, u32)
    U = {v: m.add_const(u32, v) for v in (0, 1, 4, 11, 13, 21, 256, 8191, 0xffffffff)}
    U.update({4 * k: m.add_const(u32, 4 * k) for k in range(1, GMEM_RUN_WORDS)})
    z4 = m.new_id(); m._insert_decl([3 << 16 | OP_CONSTANT_NULL, v4, z4])
    caches, gfns, new_globals = {}, {}, []
    for h in helpers.values():
        if h['table'] in caches: continue
        cv = []
        for k in range(6):   # start (low, high), end (low, high), delta (low, high): an empty entry at first (start ~0, end 0)
            i = m.new_id(); m._insert_decl([5 << 16 | OP_VARIABLE, ppriv, i, SC_PRIVATE, U[0xffffffff] if k < 2 else U[0]]); cv.append(i); new_globals.append(i)
        caches[h['table']] = cv
    if m.header[1] >= 0x10400:   # SPIR-V 1.4: the entry point lists every global variable it uses
        m.entry = m.entry + new_globals; m.entry[0] = len(m.entry) << 16 | OP_ENTRY_POINT
        m.ins[next(k for k, x in enumerate(m.ins) if x[0] & 0xffff == OP_ENTRY_POINT)] = m.entry
    for f, h in helpers.items():
        for n in sorted({len(c) for g, c in runs if c[0][1][3] == f}):
            gfns[f, n] = _cached_load_fn(m, h, n, caches[h['table']], f, dict(bool=bty, u32=u32, v2=v2, v4=v4, u64=u64, z4=z4, U=U))
            if made is not None: made[gfns[f, n]] = (n, h)
    # the call sites
    done = 0
    for f in fns:
        if f in helpers: continue
        mine = [c for g, c in runs if g == f]
        if not mine: continue
        a, e = m.function_range(f)
        body = m.ins[a:e + 1]
        rep = {}
        for c in mine:
            k0, x0, _ = c[0]; n = len(c); r = m.new_id()
            new = [[6 << 16 | OP_FUNCTION_CALL, v4, r, gfns[x0[3], n], x0[4], x0[5]]]
            for j, (_, x, _) in enumerate(c):
                w = m.new_id()
                new += [[5 << 16 | OP_COMPOSITE_EXTRACT, u32, w, r, j], [4 << 16 | (OP_COPY_OBJECT if x[1] == u32 else OP_BITCAST), x[1], x[2], w]]
            rep[k0] = new
            for k, _, _ in c[1:]: rep[k] = []
            done += n
        out = []
        for k, x in enumerate(body): out += rep.get(k, [x])
        m.ins[a:e + 1] = out
    # helpers no call is left to
    called = {x[3] for x in m.ins if x[0] & 0xffff == OP_FUNCTION_CALL}
    for f in helpers:
        if f in called: continue
        a, e = m.function_range(f)
        gone = {x[1] if x[0] & 0xffff == OP_LABEL else x[2] for x in m.ins[a:e + 1] if (x[0] & 0xffff) not in NO_RESULT_OPS and len(x) > 2 or x[0] & 0xffff == OP_LABEL}
        del m.ins[a:e + 1]
        m.ins = [y for y in m.ins if not ((y[0] & 0xffff) in (OP_NAME, OP_DECORATE) and y[1] in gone)]
    m.index()
    return done


def _cached_load_fn(m, h, n, cache, helper, T):
    """cache_raw_loads' function for runs of n words of helper h: (low, high) of the first word → uvec4 of the n words' bits (the rest 0)"""
    ins = []
    bty, u32, v2, v4, u64, z4, U = T['bool'], T['u32'], T['v2'], T['v4'], T['u64'], T['z4'], T['U']
    ity, tptr, table = h['ity'], h['tptr'], h['table']
    def op(o, *w): ins.append([(len(w) + 1) << 16 | o, *w])
    def val(o, ty, *w):
        r = m.new_id(); ins.append([(len(w) + 3) << 16 | o, ty, r, *w]); return r
    def cast(v, frm, to): return v if frm == to else val(OP_BITCAST, to, v)
    I = {v: m.add_const(ity, v) for v in (0, 1, 2, 3, 4, 5, 6, 7, 8, 4096)}
    def word(idx_i, w):   # table word w of entry idx (an int of the index type) → u32
        p = val(OP_ACCESS_CHAIN, tptr, table, I[0], val(OP_IADD, ity, val(OP_IMUL, ity, idx_i, I[8]), I[w]))
        return cast(val(OP_LOAD, m.pointee(tptr)[1], p), m.pointee(tptr)[1], u32)
    def lt(ahi, alo, bhi, blo, eq=False):   # (ahi:alo) < (bhi:blo), or <=
        return val(OP_LOGICAL_OR, bty, val(OP_ULESS_THAN, bty, ahi, bhi),
                   val(OP_LOGICAL_AND, bty, val(OP_IEQUAL_, bty, ahi, bhi), val(OP_ULESS_THAN_EQUAL if eq else OP_ULESS_THAN, bty, alo, blo)))
    def add64(alo, ahi, blo, bhi):
        lo = val(OP_IADD, u32, alo, blo)
        return lo, val(OP_IADD, u32, val(OP_IADD, u32, ahi, bhi), val(OP_SELECT, u32, val(OP_ULESS_THAN, bty, lo, alo), U[1], U[0]))
    def access(alo, ahi):   # the word at a physical address
        p = val(OP_CONVERT_U_TO_PTR, h['pptr'], val(OP_BITCAST, u64, val(OP_COMPOSITE_CONSTRUCT, v2, alo, ahi)))
        if h['member']: p = val(OP_ACCESS_CHAIN, h['member'][0], p, h['member'][1])
        return cast(val(OP_LOAD, h['word'], p, *h['mem']), h['word'], u32)
    fid, plo, phi = m.new_id(), m.new_id(), m.new_id()
    fty = m.add_type(OP_TYPE_FUNCTION_, v4, h['lo'], h['hi'])
    E, HOT, COLD, M = m.new_id(), m.new_id(), m.new_id(), m.new_id()
    ins += [[5 << 16 | OP_FUNCTION, v4, fid, 0, fty], [3 << 16 | OP_FUNCTION_PARAMETER, h['lo'], plo], [3 << 16 | OP_FUNCTION_PARAMETER, h['hi'], phi]]
    op(OP_LABEL, E)
    lu, hu = cast(plo, h['lo'], u32), cast(phi, h['hi'], u32)
    al, ah = [lu], [hu]
    for k in range(1, n):
        x, y = add64(lu, hu, U[4 * k], U[0]); al.append(x); ah.append(y)
    c = [val(OP_LOAD, u32, v) for v in cache]
    hit = val(OP_LOGICAL_AND, bty, lt(c[1], c[0], hu, lu, eq=True), lt(ah[-1], al[-1], c[3], c[2]))
    op(OP_SELECTION_MERGE, M, 0); op(OP_BRANCH_CONDITIONAL, hit, HOT, COLD)
    # every word in the kept entry
    op(OP_LABEL, HOT)
    hv = [access(*add64(al[k], ah[k], c[4], c[5])) for k in range(n)]
    hr = val(OP_COMPOSITE_CONSTRUCT, v4, *hv, *[U[0]] * (4 - n))
    op(OP_BRANCH, M)
    # each word looked up: hint, else search; its entry kept when it holds the word
    LH, LB, LC, LM, SB, SH, SBB, SC, SM, SMM = (m.new_id() for _ in range(10))
    k0, acc, k1, acc2, x0, s0, x1, s1 = (m.new_id() for _ in range(8))
    op(OP_LABEL, COLD); op(OP_BRANCH, LH)
    op(OP_LABEL, LH)
    ins.append([7 << 16 | OP_PHI, u32, k0, U[0], COLD, k1, LC]); ins.append([7 << 16 | OP_PHI, v4, acc, z4, COLD, acc2, LC])
    op(OP_LOOP_MERGE, LM, LC, LOOP_DONT_UNROLL); op(OP_BRANCH, LB)
    op(OP_LABEL, LB)
    x, y = add64(lu, hu, val(OP_IMUL, u32, k0, U[4]), U[0])
    chunk = val(OP_BITWISE_OR, u32, val(OP_SHL_LOGICAL, u32, y, U[11]), val(OP_SHR_LOGICAL, u32, x, U[21]))
    hw = word(cast(val(OP_BITWISE_AND, u32, chunk, U[8191]), u32, ity), 6)
    hidx = val(OP_BITWISE_AND, u32, hw, U[8191])
    hok = val(OP_LOGICAL_AND, bty, val(OP_LOGICAL_AND, bty, val(OP_INOT_EQUAL, bty, hidx, U[0]), val(OP_IEQUAL_, bty, val(OP_SHR_LOGICAL, u32, hw, U[13]), chunk)),
              val(OP_ULESS_THAN, bty, y, U[256]))
    hidx_i = cast(hidx, u32, ity)
    hok = val(OP_LOGICAL_AND, bty, hok, lt(y, x, word(hidx_i, 3), word(hidx_i, 2)))
    op(OP_SELECTION_MERGE, SMM, 0); op(OP_BRANCH_CONDITIONAL, hok, SMM, SB)
    op(OP_LABEL, SB); op(OP_BRANCH, SH)
    op(OP_LABEL, SH)
    ins.append([7 << 16 | OP_PHI, ity, x0, I[0], SB, x1, SC]); ins.append([7 << 16 | OP_PHI, ity, s0, I[4096], SB, s1, SC])
    op(OP_LOOP_MERGE, SM, SC, LOOP_DONT_UNROLL); op(OP_BRANCH, SBB)
    op(OP_LABEL, SBB)
    nx = val(OP_IADD, ity, x0, s0)
    ins.append([6 << 16 | OP_SELECT, ity, x1, lt(word(nx, 1), word(nx, 0), y, x, eq=True), nx, x0])
    ins.append([5 << 16 | OP_SHR_LOGICAL, ity, s1, s0, I[1]])
    more = val(OP_INOT_EQUAL, bty, s1, I[0])
    op(OP_BRANCH, SC); op(OP_LABEL, SC); op(OP_BRANCH_CONDITIONAL, more, SH, SM)
    op(OP_LABEL, SM); op(OP_BRANCH, SMM)
    op(OP_LABEL, SMM)
    idx = val(OP_PHI, ity, hidx_i, LB, x1, SM)
    ws = [word(idx, w) for w in range(6)]
    found = val(OP_LOGICAL_AND, bty, lt(ws[1], ws[0], y, x, eq=True), lt(y, x, ws[3], ws[2]))
    for v, wv in zip(cache, ws):
        op(OP_STORE, v, val(OP_SELECT, u32, found, wv, val(OP_LOAD, u32, v)))
    pl, ph = add64(x, y, ws[4], ws[5])
    sink = [word(I[0], 6), word(I[0], 7)]
    got = access(val(OP_SELECT, u32, found, pl, sink[0]), val(OP_SELECT, u32, found, ph, sink[1]))
    ins.append([6 << 16 | OP_VECTOR_INSERT_DYNAMIC, v4, acc2, acc, val(OP_SELECT, u32, found, got, U[0]), k0])
    ins.append([5 << 16 | OP_IADD, u32, k1, k0, U[1]])
    more2 = val(OP_ULESS_THAN, bty, k1, m.add_const(u32, n))
    op(OP_BRANCH, LC); op(OP_LABEL, LC); op(OP_BRANCH_CONDITIONAL, more2, LH, LM)
    op(OP_LABEL, LM); op(OP_BRANCH, M)
    op(OP_LABEL, M)
    op(OP_RETURN_VALUE, val(OP_PHI, v4, hr, HOT, acc2, LM))
    op(OP_FUNCTION_END)
    m.ins += ins
    return fid


OP_UMUL_EXTENDED, OP_ARRAY_LENGTH, OP_TYPE_MATRIX = 151, 68, 24
GMEM_STEPS = 13            # the table search's steps (dmsh_abi.h DMSH_GMEM_MAP_ENTRIES 8192: the first step is 4096)
GMEM_DIRECT_SPAN = 4096    # the most bytes one shared check of direct_raw_loads covers; a failed check reads that far past the sink, and 8 KiB follow it (vka_mem.c vka_mem_sink)
# what main may not hold for direct_raw_loads: control flow, local variables, and whatever may not run twice or lies between the calls of a run (_RUN_BREAKERS)
_DIRECT_BREAKERS = _RUN_BREAKERS | set(range(245, 256)) | {OP_VARIABLE}   # 245..255: OpPhi, the merges, OpLabel, the branches, OpKill, the returns, OpUnreachable
_IMAGE_MASK_AT = {87: 5, 88: 5, 89: 6, 90: 6, 91: 5, 92: 5, 93: 6, 94: 6, 95: 5, 96: 6, 97: 6, 98: 5}   # image opcode → the index of its image operands mask (a literal)


def _clone_remap(x, remap):   # _remap_operands, with the literals of a function body's instructions left as they are (memory operands, an image operands mask, a member)
    op = x[0] & 0xffff
    lit = {OP_LOAD: range(4, len(x)), OP_STORE: range(3, len(x)), OP_ARRAY_LENGTH: range(4, len(x))}.get(op) or ([_IMAGE_MASK_AT[op]] if len(x) > _IMAGE_MASK_AT.get(op, 99) else [])
    keep = [(i, x[i]) for i in lit]
    _remap_operands(x, remap)
    for i, v in keep: x[i] = v


_BLOCK_ENDS = set(range(246, 248)) | set(range(249, 256))   # the merges, the branches, OpKill, the returns, OpUnreachable


class _Same(dict):   # an id without an entry stands for itself
    def __missing__(self, k): return k


def direct_raw_loads(m, tables, runs):
    """A vertex shader whose main is one straight block and whose raw global memory loads all take their address from pointers the game keeps in a storage buffer
    (pointer + offset: a light-probe grid read per vertex, Ocarina of Time's models), rewritten so that the vertex path has no pool table lookup left:

    - For each pointer the pool table entry holding it is found from values that are the same for every vertex of a draw: an entry already found for an earlier
      pointer when it holds this one, else the table's 2 MiB hint as the helper tests it, else, in a block that only then runs, the hint of the next or the previous
      chunk when its entry holds the pointer (a pool that starts or ends inside the chunk), else, in a block inside that, the helper's 13-step search written
      straight. A driver that runs draw-constant code once a draw (Turnip's preamble) hoists all of it, the blocks included. The entry's end is taken no further
      than the next entry's start: below that the helper's search (the last entry starting at or below an address) finds this entry for any address.
    - main runs once as straight code in which every load checks its address against its pointer's entry with plain arithmetic (start <= address, the last byte
      read < end, no wrap) and reads address + delta directly; a load whose check fails reads the table's sink instead, so no address outside a pool is read, and
      clears a flag. The 16-byte loads of one record (pointer + (X + c) * S for one X and several constants c) share one check of the record's first and last byte.
    - When the flag is clear at the end, the module's own main (unchanged, helper calls and all) runs after it and stores every output again.

    So a vertex whose loads all lie in their pointers' entries gets the words the helpers read, and any other vertex gets the original code's result. main must be
    safe to run twice: it stores to outputs only, reads no output it has not stored, reads no Private variable but the wide helper's words after a wide load, and
    calls nothing but the raw load helpers (the wide helper, and cache_raw_loads' functions: runs). Any other module is left as it is.

    Why: the driver pays the lookups per draw, not per vertex (the kept entry misses on the first words of every invocation, and the table reads behind it are
    serial): Ocarina of Time's 40 such shaders cost 54 to 180 us a draw on Turnip whatever the vertex count, 21.8 ms of a 49 ms frame at the market; with this,
    23 to 33 % less where a run function was there and 71 to 79 % less for the wide loads (docs/reference/shaders.md, Raw global memory loads cost a time per draw).
    tables: the pool table variables; runs: cache_raw_loads' made. → the number of loads read directly (0: the module is unchanged)"""
    if not tables: return 0
    ent = m.entry_function()
    a, b = m.function_range(ent)
    if m.ins[a + 1][0] & 0xffff != OP_LABEL or m.ins[b - 1][0] & 0xffff != OP_RETURN: return 0
    body = m.ins[a + 2:b - 1]; first = a + 2
    gather = any(x[0] & 0xffff in _DIRECT_BREAKERS for x in body)   # main has variables or branches: only its first block's loads (below)
    if gather:
        while m.ins[first][0] & 0xffff == OP_VARIABLE: first += 1
        stop = next(k for k in range(first, b) if m.ins[k][0] & 0xffff in _BLOCK_ENDS)
        body = m.ins[first:stop]
        if any(x[0] & 0xffff in _RUN_BREAKERS for x in body): return 0
        # a load of a variable of main's own that this block has stored whole gives the value stored
        ptr_ops = {OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_FUNCTION_CALL, OP_EXT_INST, OP_COPY_OBJECT, OP_SELECT, OP_PHI}
        taken = {v for x in m.ins[a:b] if x[0] & 0xffff in ptr_ops for v in x[5 if x[0] & 0xffff == OP_EXT_INST else 3:] if v in m.vars}; held = {}
        for k, x in enumerate(body):
            op = x[0] & 0xffff
            if op == OP_STORE and m.vars.get(x[1], (0, None))[1] == SC_FUNCTION and x[1] not in taken: held[x[1]] = x[2]
            elif op == OP_LOAD and x[3] in held: body[k] = [4 << 16 | OP_COPY_OBJECT, x[1], x[2], held[x[3]]]
    u32 = m.find_type(OP_TYPE_INT, 32, 0)
    kind = dict(runs)   # callee → (words of a run, or 0 for the wide load; the helper's facts)
    for f in [x[2] for x in m.ins if x[0] & 0xffff == OP_FUNCTION]:
        h = f != ent and f not in runs and _raw_load_helper(m, f, tables, wide=True)
        if h: kind[f] = (0, h)
    defs = {x[2]: x for x in body if len(x) > 2 and (x[0] & 0xffff) not in NO_RESULT_OPS}
    def strip(v):
        while v in defs and defs[v][0] & 0xffff in (OP_BITCAST, OP_COPY_OBJECT): v = defs[v][3]
        return v
    def path(p):   # (variable, indices) of a pointer through access chains: an index is its constant's value, or (id,) when it is no constant
        idx = ()
        while p in defs and defs[p][0] & 0xffff in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_COPY_OBJECT):
            if defs[p][0] & 0xffff != OP_COPY_OBJECT: idx = tuple(m.consts[i][1][0] if i in m.consts else (i,) for i in defs[p][4:]) + idx
            p = defs[p][3]
        return p, idx
    def parts(v, idx):   # how many parts the value at a variable's path has (0: a scalar)
        t = m.pointee(m.vars[v][0])[1]
        for i in idx: t = m.types[t][2 + i] if m.op(t) == OP_TYPE_STRUCT else m.types[t][2]
        x = m.types[t]; o = x[0] & 0xffff
        return len(x) - 2 if o == OP_TYPE_STRUCT else x[3] if o in (OP_TYPE_VECTOR, OP_TYPE_MATRIX) else m.consts.get(x[3], (0, [0]))[1][0] if o == OP_TYPE_ARRAY else 0
    def written(v, idx):   # this run of main has stored the whole of what the path names: it, or each of its parts
        n = parts(v, idx)
        return any(s == (v, idx[:len(s[1])]) for s in stored) or n > 0 and all(written(v, idx + (k,)) for k in range(n))
    # main may run twice, and every call is a raw load
    sites, stored, wide_seen, wload = [], [], set(), {}
    if gather:
        # A main with variables or branches runs once: the first block's loads are made together, and where a check fails the helpers' calls give their values instead.
        # late: what must stay after the loads (what reads their values, and every access to a variable of the shader's own, in its order). An address among it: refused
        late, late_ids = set(), set()
        for k, x in enumerate(body):
            op = x[0] & 0xffff
            if op == OP_FUNCTION_CALL:
                if x[3] not in kind or len(x) != 6 or not kind[x[3]][0] or strip(x[4]) in late_ids or strip(x[5]) in late_ids: return 0
                sites.append(x); late_ids.add(x[2]); continue
            if op == OP_STORE and m.vars.get(path(x[1])[0], (0, None))[1] not in (SC_OUTPUT, SC_PRIVATE, SC_FUNCTION): return 0
            own = op == OP_STORE or op == OP_LOAD and m.vars.get(path(x[3])[0], (0, None))[1] in (SC_OUTPUT, SC_PRIVATE, SC_FUNCTION)
            if own or any(v in late_ids for v in x[1:]):   # (a literal equal to such an id only keeps an instruction late)
                late.add(k)
                if op not in NO_RESULT_OPS: late_ids.add(x[2])
        if len(sites) < GMEM_CACHE_MIN_CALLS: return 0
    for x in () if gather else body:
        op = x[0] & 0xffff
        if op == OP_FUNCTION_CALL:
            if x[3] not in kind or len(x) != 6: return 0
            if not kind[x[3]][0]: wide_seen.add(kind[x[3]][1]['words'])
            sites.append(x)
        elif op == OP_STORE:
            v, idx = path(x[1])
            if m.vars.get(v, (0, None))[1] != SC_OUTPUT: return 0
            stored.append((v, idx))
        elif op == OP_LOAD:
            v, idx = path(x[3])
            sc = m.vars.get(v, (0, None))[1]
            if sc == SC_OUTPUT and not written(v, idx): return 0   # an output read before this run of main wrote it
            if sc == SC_PRIVATE:   # only a word the wide load before it left
                k = idx[0] if len(idx) == 1 and isinstance(idx[0], int) else 3
                if v not in wide_seen or k > 2 or x[1] != u32: return 0
                wload[x[2]] = (v, k)
    if not sites or len({kind[x[3]][1]['table'] for x in sites}) != 1: return 0
    # each address one pointer plus an offset
    def ptr_word(v):   # a word a storage buffer other than the pool table holds: half of a pointer the game put there
        x = defs.get(v)
        if x is None or x[0] & 0xffff != OP_LOAD or (m.int_type(x[1]) or (0,))[0] != 32: return False
        var = path(x[3])[0]; t = m.vars.get(var)
        if t is None or var in tables: return False
        return t[1] == SC_STORAGE_BUFFER or t[1] == SC_UNIFORM and DEC_BUFFER_BLOCK in m.decos.get(m.strip_arrays(m.pointee(t[0])[1])[0], {})
    def words_in(v, depth=4):   # the pointer words among the terms of a sum
        v = strip(v)
        if ptr_word(v): return [v]
        x = defs.get(v)
        return words_in(x[3], depth - 1) + words_in(x[4], depth - 1) if depth and x is not None and x[0] & 0xffff == OP_IADD else []
    base = {}
    for x in sites:
        lo, hi = words_in(x[4]), words_in(x[5])
        if len(lo) != 1 or len(hi) != 1: return 0
        base[x[2]] = (lo[0], hi[0])
    # Records: wide loads at pointer + (X + c) * S for one X and scale S and different constants c. Their addresses are A0 + (c - cmin) * S when X + cmax does not
    # wrap, so one check of the first and the last byte serves all. A load is taken only when its address words are exactly that sum as the translator writes
    # it (the 64-bit product, the carry into the high word)
    def cint(v):
        t = m.consts.get(v)
        return t[1][0] if t and (m.int_type(t[0]) or (0,))[0] == 32 else None
    def indexed(x, bk):   # → (X, S, c, the product's type)
        lo, hi = defs.get(strip(x[4])), defs.get(strip(x[5]))
        if lo is None or lo[0] & 0xffff != OP_IADD or hi is None or hi[0] & 0xffff != OP_IADD: return None
        t = [v for v in lo[3:5] if strip(v) != bk[0]]
        mul = defs.get(strip(t[0])) if len(t) == 1 else None
        if mul is None or mul[0] & 0xffff != OP_IMUL: return None
        sc, v = cint(mul[4]), strip(mul[3])
        if sc is None or not 0 < sc <= GMEM_DIRECT_SPAN: return None
        ad = defs.get(v); X, c = v, 0
        if ad is not None and ad[0] & 0xffff == OP_IADD and cint(ad[4]) is not None: X, c = strip(ad[3]), cint(ad[4])
        if c > GMEM_DIRECT_SPAN: return None
        parts = [defs.get(strip(i)) for i in hi[3:5]]
        sums = [p for p in parts if p is not None and p[0] & 0xffff == OP_IADD]; sels = [p for p in parts if p is not None and p[0] & 0xffff == OP_SELECT]
        if len(sums) != 1 or len(sels) != 1: return None
        hs = [i for i in sums[0][3:5] if strip(i) != bk[1]]
        ex = defs.get(strip(hs[0])) if len(hs) == 1 else None
        if ex is None or ex[0] & 0xffff != OP_COMPOSITE_EXTRACT or ex[4:] != [1]: return None
        mx = defs.get(ex[3])
        if mx is None or mx[0] & 0xffff != OP_UMUL_EXTENDED or strip(mx[3]) != v or cint(mx[4]) != sc or m.types[mx[1]][2:] != [u32, u32]: return None
        lt = defs.get(sels[0][3])
        if cint(sels[0][4]) != 1 or cint(sels[0][5]) != 0 or lt is None or lt[0] & 0xffff != OP_ULESS_THAN or strip(lt[3]) != lo[2] or strip(lt[4]) != mul[2]: return None
        return X, sc, c, mx[1]
    records, member = {}, {}
    for x in sites:
        r = not kind[x[3]][0] and indexed(x, base[x[2]])
        if r: records.setdefault((base[x[2]], x[3], r[0], r[1], r[3]), []).append((x[2], r[2]))
    for rk, mem in records.items():
        cs = [c for _, c in mem]
        if len(mem) > 1 and len(set(cs)) == len(cs) and (max(cs) - min(cs)) * rk[3] + 16 <= GMEM_DIRECT_SPAN:
            for r, c in mem: member[r] = (rk, c, min(cs), max(cs))
    # Blocks: runs of words at pointer + X + constants for one X (the rows of a bone's matrix: The Witcher 3 reads 60 to 124 words a vertex one by one, 4 bones of
    # 64 bytes). The address must be exactly the chain of 32-bit additions the translator writes, each carry into the high word. A constant added to X itself (before
    # the pointer) is taken out of the 32-bit sum, so the check also asks that X plus the largest of them does not wrap. One check of the block's first and last byte
    # serves all its loads, and they are read in rows of up to four words
    def carry(v, lo, l1):   # v = lo < l1 ? 1 : 0, where lo = l1 + t (either addend serves)
        x = defs.get(strip(v))
        if x is None or x[0] & 0xffff != OP_SELECT or cint(x[4]) != 1 or cint(x[5]) != 0: return False
        c = defs.get(x[3]); return c is not None and c[0] & 0xffff == OP_ULESS_THAN and strip(c[3]) == lo and strip(c[4]) in l1
    def chain(lo, hi, bk, depth=6):   # → the terms added to the pointer, or None
        lo, hi = strip(lo), strip(hi)
        if (lo, hi) == bk: return []
        x, y = defs.get(lo), defs.get(hi)
        if not depth or x is None or y is None or x[0] & 0xffff != OP_IADD or y[0] & 0xffff != OP_IADD: return None
        for l1, t in ((x[3], x[4]), (x[4], x[3])):
            for h1, k in ((y[3], y[4]), (y[4], y[3])):
                if carry(k, lo, (strip(l1), strip(t))):
                    r = chain(l1, h1, bk, depth - 1)
                    if r is not None: return r + [t]
        return None
    def spot(x, bk):   # → (X, the constant inside the 32-bit sum, the constants after it)
        t = chain(x[4], x[5], bk)
        if t is None: return None
        X, ci, co = None, 0, 0
        for v in t:
            c = cint(strip(v)) if cint(v) is None else cint(v)
            if c is not None: co += c; continue
            if X is not None: return None
            X = strip(v); d = defs.get(X)
            if d is not None and d[0] & 0xffff == OP_IADD:
                for p, q in ((d[3], d[4]), (d[4], d[3])):
                    k = cint(strip(q)) if cint(q) is None else cint(q)
                    if k is not None: X, ci = strip(p), k; break
        return None if X is None or ci > GMEM_DIRECT_SPAN or co > GMEM_DIRECT_SPAN else (X, ci, co)
    blocks, bmember = {}, {}
    for x in sites:
        n = kind[x[3]][0]; r = n and spot(x, base[x[2]])
        if r: blocks.setdefault((base[x[2]], r[0]), []).append((x[2], r[1], r[1] + r[2], n))
    for bkx, mem in blocks.items():
        lo, hi = min(o for _, _, o, _ in mem), max(o + 4 * n for _, _, o, n in mem)
        if len(mem) > 1 and hi - lo <= GMEM_DIRECT_SPAN and all((o - lo) % 4 == 0 for _, _, o, _ in mem):
            for r, _, o, _ in mem: bmember[r] = (bkx, o)
            blocks[bkx] = (lo, hi, max(ci for _, ci, _, _ in mem), sorted({(o - lo) // 4 + k for _, _, o, n in mem for k in range(n)}))
    # ---- the module fits: the straight copy of main with direct loads, then the original under `if (!ok)`
    M32 = 0xffffffff
    h0 = kind[sites[0][3]][1]; table, tptr, ity = h0['table'], h0['tptr'], h0['ity']
    bty, v2, u64 = m.add_type(OP_TYPE_BOOL), m.add_type(OP_TYPE_VECTOR, u32, 2), m.add_type(OP_TYPE_INT, 64, 0)
    U = lambda v: m.add_const(u32, v)
    I = lambda v: m.add_const(ity, v)
    new = []
    def e(op, ty, *o):
        r = m.new_id(); new.append([(3 + len(o)) << 16 | op, ty, r, *o]); return r
    def cast(v, frm, to): return v if frm == to else e(OP_BITCAST, to, v)
    AND = lambda p, q: e(OP_LOGICAL_AND, bty, p, q)
    OR = lambda p, q: e(OP_LOGICAL_OR, bty, p, q)
    sel = lambda c, p, q: e(OP_SELECT, u32, c, p, q)
    def tab(en, w):   # word w of table entry en
        p = e(OP_ACCESS_CHAIN, tptr, table, I(0), e(OP_IADD, ity, e(OP_IMUL, ity, en, I(8)), I(w)))
        return cast(e(OP_LOAD, m.pointee(tptr)[1], p), m.pointee(tptr)[1], u32)
    def le64(alo, ahi, blo, bhi): return OR(e(OP_ULESS_THAN, bty, ahi, bhi), AND(e(OP_IEQUAL_, bty, ahi, bhi), e(OP_ULESS_THAN_EQUAL, bty, alo, blo)))
    def lt64(alo, ahi, blo, bhi): return OR(e(OP_ULESS_THAN, bty, ahi, bhi), AND(e(OP_IEQUAL_, bty, ahi, bhi), e(OP_ULESS_THAN, bty, alo, blo)))
    def add64(lo, hi, dlo, dhi):
        l = e(OP_IADD, u32, lo, dlo)
        return l, e(OP_IADD, u32, e(OP_IADD, u32, hi, dhi), sel(e(OP_ULESS_THAN, bty, l, lo), U(1), U(0)))
    def access(h, lo, hi):   # the helper's read at a physical address
        p = e(OP_CONVERT_U_TO_PTR, h['pptr'], e(OP_BITCAST, u64, e(OP_COMPOSITE_CONSTRUCT, v2, lo, hi)))
        if h['member']: p = e(OP_ACCESS_CHAIN, h['member'][0], p, h['member'][1])
        return e(OP_LOAD, h['word'], p, *h['mem'])
    def row(en):
        # An entry's start, end and delta, its end cut back to the next entry's start: below that no later entry starts at or below an address, so the helper's
        # search lands on this entry for every address the checks let through, whatever else the table holds
        r = [tab(en, k) for k in range(6)]
        last = e(OP_IEQUAL_, bty, en, U(8191)); nx = sel(last, en, e(OP_IADD, u32, en, U(1)))
        nlo, nhi = sel(last, U(M32), tab(nx, 0)), sel(last, U(M32), tab(nx, 1))
        cut = lt64(nlo, nhi, r[2], r[3])
        r[2], r[3] = sel(cut, nlo, r[2]), sel(cut, nhi, r[3])
        return r
    remap, rows, index, cur = _Same() if gather else {}, {}, {}, [m.ins[a + 1][1]]   # cur: the label of the block the copy is in
    def find_entry(bk):
        blo, bhi = remap[bk[0]], remap[bk[1]]
        en, found = U(0), None
        for other in reversed(list(index)):   # an entry found for an earlier pointer that holds this one
            r = rows[other]; holds = AND(le64(r[0], r[1], blo, bhi), lt64(blo, bhi, r[2], r[3]))
            en = sel(holds, index[other], en); found = holds if found is None else OR(found, holds)
        chunk = e(OP_BITWISE_OR, u32, e(OP_SHL_LOGICAL, u32, bhi, U(11)), e(OP_SHR_LOGICAL, u32, blo, U(21)))   # the hint: word 6 of entry (chunk & 8191)
        hw = tab(e(OP_BITWISE_AND, u32, chunk, U(8191)), 6); eh = e(OP_BITWISE_AND, u32, hw, U(8191))
        good = AND(AND(e(OP_INOT_EQUAL, bty, eh, U(0)), e(OP_IEQUAL_, bty, e(OP_SHR_LOGICAL, u32, hw, U(13)), chunk)), e(OP_ULESS_THAN, bty, bhi, U(256)))
        hint = sel(good, eh, U(0))
        en, have = (hint, good) if found is None else (sel(found, en, hint), OR(found, good))
        blk, merge = m.new_id(), m.new_id()   # else, in a block that only then runs:
        new.extend([[3 << 16 | OP_SELECTION_MERGE, merge, 0], [4 << 16 | OP_BRANCH_CONDITIONAL, have, merge, blk], [2 << 16 | OP_LABEL, blk]])
        # the hint of the next or the previous chunk when its entry holds the pointer: a pool that starts or ends inside the pointer's chunk holds that chunk only in
        # part, so it has no hint there, but it holds its neighbour whole (Ocarina of Time's probe pointers lie in the first 2 MiB of a 38 MiB pool). The entry's
        # bounds are checked here, since such a hint names a pool that may not hold the pointer
        nen, ngood = U(0), None
        for nc in (e(OP_ISUB, u32, chunk, U(1)), e(OP_IADD, u32, chunk, U(1))):   # the next chunk's wins: tried last
            nw = tab(e(OP_BITWISE_AND, u32, nc, U(8191)), 6); ne = e(OP_BITWISE_AND, u32, nw, U(8191))
            g = AND(AND(e(OP_INOT_EQUAL, bty, ne, U(0)), e(OP_IEQUAL_, bty, e(OP_SHR_LOGICAL, u32, nw, U(13)), nc)), e(OP_ULESS_THAN, bty, bhi, U(256)))
            g = AND(g, AND(le64(tab(ne, 0), tab(ne, 1), blo, bhi), lt64(blo, bhi, tab(ne, 2), tab(ne, 3))))
            nen = sel(g, ne, nen); ngood = g if ngood is None else OR(ngood, g)
        blk2, merge2 = m.new_id(), m.new_id()   # else the search, in a block that only then runs
        new.extend([[3 << 16 | OP_SELECTION_MERGE, merge2, 0], [4 << 16 | OP_BRANCH_CONDITIONAL, ngood, merge2, blk2], [2 << 16 | OP_LABEL, blk2]])
        es = U(0)
        for s in range(GMEM_STEPS - 1, -1, -1):
            mid = e(OP_IADD, u32, es, U(1 << s)); es = sel(le64(tab(mid, 0), tab(mid, 1), blo, bhi), mid, es)
        new.extend([[2 << 16 | OP_BRANCH, merge2], [2 << 16 | OP_LABEL, merge2]])
        j = m.new_id(); new.append([7 << 16 | OP_PHI, u32, j, nen, blk, es, blk2])
        new.extend([[2 << 16 | OP_BRANCH, merge], [2 << 16 | OP_LABEL, merge]])
        i = m.new_id(); new.append([7 << 16 | OP_PHI, u32, i, en, cur[0], j, merge2]); cur[0] = merge
        index[bk] = i; rows[bk] = row(i)
    ok, sink, words, rbase, bwords = None, None, {}, {}, {}
    if gather: new.extend(x for k, x in enumerate(body) if k not in late and x[0] & 0xffff != OP_FUNCTION_CALL)
    for x in sites if gather else body:
        op = x[0] & 0xffff
        if op == OP_LOAD and x[2] in wload:
            remap[x[2]] = words[wload[x[2]][0]][wload[x[2]][1]]; continue
        if op != OP_FUNCTION_CALL:
            y = list(x); _clone_remap(y, remap)
            if op not in NO_RESULT_OPS: remap[x[2]] = y[2] = m.new_id()
            new.append(y); continue
        (n, h), bk = kind[x[3]], base[x[2]]
        if sink is None: sink = (tab(U(0), 6), tab(U(0), 7))
        if bk not in rows: find_entry(bk)
        slo, shi, elo, ehi, dlo, dhi = rows[bk]
        if x[2] in bmember:
            bkx, o = bmember[x[2]]; cmin, cend, cwrap, used = blocks[bkx]
            if bkx not in bwords:   # the block's check and its rows, at its first load
                span = cend - cmin; xc = (lambda i: cast(remap.get(i, i), defs[i][1], u32) if i in defs else i)(bkx[1])
                a0 = add64(remap[bk[0]], remap[bk[1]], xc, U(0))
                if cmin: a0 = add64(*a0, U(cmin), U(0))
                al = add64(*a0, U(span - 1), U(0))
                inside = AND(le64(*a0, *al), AND(le64(slo, shi, *a0), lt64(*al, elo, ehi)))
                if cwrap: inside = AND(inside, e(OP_ULESS_THAN_EQUAL, bty, xc, U(M32 - cwrap)))
                dev = add64(*a0, dlo, dhi)
                inside = AND(inside, e(OP_ULESS_THAN_EQUAL, bty, dev[0], U(M32 - span)))   # the rows' device addresses then differ in the low word only
                ok = inside if ok is None else AND(ok, inside)
                plo, phi = sel(inside, dev[0], sink[0]), sel(inside, dev[1], sink[1]); bw = bwords[bkx] = {}
                for g in sorted({w >> 2 for w in used}):
                    ws = [w & 3 for w in used if w >> 2 == g]; f, cnt = min(ws), max(ws) - min(ws) + 1; at = 16 * g + 4 * f
                    ty = u32 if cnt == 1 else m.add_type(OP_TYPE_VECTOR, u32, cnt)
                    q = e(OP_CONVERT_U_TO_PTR, m.add_type(OP_TYPE_POINTER, SC_PHYSICAL_STORAGE_BUFFER, ty), e(OP_BITCAST, u64, e(OP_COMPOSITE_CONSTRUCT, v2, e(OP_IADD, u32, plo, U(at)) if at else plo, phi)))
                    v = e(OP_LOAD, ty, q, 2, 4)   # Aligned 4
                    for w in ws: bw[4 * g + w] = v if cnt == 1 else e(OP_COMPOSITE_EXTRACT, u32, v, w - f)
            w0 = (o - cmin) // 4
            remap[x[2]] = e(OP_COMPOSITE_CONSTRUCT, x[1], *[bwords[bkx][w0 + k] for k in range(n)], *[U(0)] * (4 - n)); continue
        if x[2] in member:
            rk, c, cmin, cmax = member[x[2]]; X, sc, pair = rk[2:]
            inside = None
            if rk not in rbase:   # the record's check, at its first load
                span = (cmax - cmin) * sc; xc = remap.get(X, X)
                v0 = e(OP_IADD, u32, xc, U(cmin))
                a0 = add64(e(OP_IMUL, u32, v0, U(sc)), e(OP_COMPOSITE_EXTRACT, u32, e(OP_UMUL_EXTENDED, pair, v0, U(sc)), 1), remap[bk[0]], remap[bk[1]])
                al = add64(*a0, U(span + 15), U(0))   # the last byte the record's loads read
                inside = AND(AND(e(OP_ULESS_THAN_EQUAL, bty, xc, U(M32 - cmax)), le64(*a0, *al)), AND(le64(slo, shi, *a0), lt64(*al, elo, ehi)))
                dev = add64(*a0, dlo, dhi)
                inside = AND(inside, e(OP_ULESS_THAN_EQUAL, bty, dev[0], U(M32 - span - 15)))   # the loads' device addresses then differ in the low word only
                rbase[rk] = (sel(inside, dev[0], sink[0]), sel(inside, dev[1], sink[1]))
            plo, phi = rbase[rk]
            if c != cmin: plo = e(OP_IADD, u32, plo, U((c - cmin) * sc))
        else:
            # the last byte read (16 of a wide load, 4 n of a run) lies in the entry too, and the load does not wrap: stricter than the wide helper, which tests
            # the first byte only, so the direct path never reads past a pool's end; an address the helper takes and this refuses runs the original code
            lo, hi = remap.get(x[4], x[4]), remap.get(x[5], x[5])
            last = add64(lo, hi, U(4 * n - 1 if n else 15), U(0))
            inside = AND(AND(le64(slo, shi, lo, hi), lt64(*last, elo, ehi)), le64(lo, hi, *last))
            dev = add64(lo, hi, dlo, dhi)
            plo, phi = sel(inside, dev[0], sink[0]), sel(inside, dev[1], sink[1])
        if inside is not None: ok = inside if ok is None else AND(ok, inside)
        if n:
            w = [cast(access(h, *((plo, phi) if k == 0 else add64(plo, phi, U(4 * k), U(0)))), h['word'], u32) for k in range(n)]
            remap[x[2]] = e(OP_COMPOSITE_CONSTRUCT, x[1], *w, *[U(0)] * (4 - n))
        else:
            v = access(h, plo, phi)
            w = [e(OP_COMPOSITE_EXTRACT, u32, v, k) for k in range(4)]
            remap[x[2]] = cast(w[0], u32, x[1]); words[h['words']] = w[1:]
    slow, end = m.new_id(), m.new_id()
    new.extend([[3 << 16 | OP_SELECTION_MERGE, end, 0], [4 << 16 | OP_BRANCH_CONDITIONAL, ok, end, slow], [2 << 16 | OP_LABEL, slow]])
    if gather:
        calls = [[*x[:2], m.new_id(), *x[3:]] for x in sites]
        new += calls + [[2 << 16 | OP_BRANCH, end], [2 << 16 | OP_LABEL, end]]
        new += [[7 << 16 | OP_PHI, x[1], x[2], remap[x[2]], cur[0], y[2], slow] for x, y in zip(sites, calls)] + [x for k, x in enumerate(body) if k in late]
        shift, entry = m.function_range(ent)[0] - a, m.ins[m.function_range(ent)[0] + 1][1]   # (the declarations added moved it)
        first, stop, b = first + shift, stop + shift, m.function_range(ent)[1]
        for x in m.ins[stop:b]:   # the first block's successors now come from the block after the loads
            if x[0] & 0xffff == OP_PHI: x[4::2] = [end if v == entry else v for v in x[4::2]]
        m.ins[first:stop] = new; m.index()
        return len(sites)
    a, b = m.function_range(ent)   # (the declarations added moved it)
    m.ins[a + 2:b - 1] = new + body + [[2 << 16 | OP_BRANCH, end], [2 << 16 | OP_LABEL, end]]
    deco = [[x[0], remap[x[1]], *x[2:]] for x in m.ins[:a] if x[0] & 0xffff == OP_DECORATE and x[1] in remap]   # the copy's values decorated as the original's
    if deco:
        at = max(k for k, x in enumerate(m.ins[:a]) if x[0] & 0xffff in (OP_DECORATE, OP_MEMBER_DECORATE)) + 1
        m.ins[at:at] = deco
    m.index()
    return len(sites)


def lower_image_offsets(m):
    """Lower dynamic Offset operands on OpImageFetch instructions to explicit coordinate addition (OpIAdd),
    satisfying Vulkan 1.3 SPIR-V VUID-RuntimeSpirv-Offset-10213."""
    if 95 not in m.opcodes() or not any(x[0] & 0xffff == 95 and len(x) >= 6 and x[5] & 0x10 for x in m.ins): return lower_sample_offsets(m)
    type_of = {}
    for x in m.ins:
        if len(x) >= 3 and x[1] in m.types:
            type_of[x[2]] = x[1]

    out = []
    changed = False

    for x in m.ins:
        op = x[0] & 0xffff
        if op == 95 and len(x) >= 6:   # 95: OpImageFetch
            mask = x[5]
            if mask & 0x10:   # Offset operand
                off_idx = 6
                if mask & 0x01: off_idx += 1
                if mask & 0x02: off_idx += 1
                if mask & 0x04: off_idx += 2
                if mask & 0x08: off_idx += 1

                offset_id = x[off_idx]
                coord_id = x[4]
                coord_type = type_of.get(coord_id) or type_of.get(offset_id)
                new_coord = m.new_id()
                out.append([5 << 16 | OP_IADD, coord_type, new_coord, coord_id, offset_id])

                new_mask = mask & ~0x10
                new_x = x[:4] + [new_coord]
                if new_mask:
                    new_x.append(new_mask)
                    cur = 6
                    for bit, cnt in [(0x01, 1), (0x02, 1), (0x04, 2), (0x08, 1), (0x10, 1), (0x20, 1), (0x40, 1), (0x80, 1)]:
                        if mask & bit:
                            if bit != 0x10: new_x.extend(x[cur:cur + cnt])
                            cur += cnt
                new_x[0] = (len(new_x) << 16) | op
                out.append(new_x)
                changed = True
                continue
        out.append(x)
    if changed:
        m.ins = out
        m.index()
    return lower_sample_offsets(m) or changed


def txq_extra_components(m):
    """A size query's component past the image's dimensions (TXQ's z of a 2D texture: the translator's GenerateTextureQuerySize extracts texOp.Index from a vector of
    `dimensions` components, which spirv-val refuses: "Vector access is out of bounds") taken as 1, the depth the hardware reports for an image without one (NVN's texture
    header holds depth - 1 = 0 for 2D). Splatoon Raiders: 175 effect vertex shaders (TXQ of their 2D textures with mask 0x7). The translator is where this belongs (open: a
    DMSH_CHAIN change); here so the Vulkan library has these shaders now. → the number of components replaced"""
    sizes = {x[2]: x[1] for x in m.ins if x[0] & 0xffff in (103, 104) and len(x) >= 4}   # OpImageQuerySizeLod, OpImageQuerySize: result → its type
    if not sizes: return 0
    i32 = m.find_type(OP_TYPE_INT, 32, 1)
    def past(x):
        if x[0] & 0xffff != OP_COMPOSITE_EXTRACT or len(x) != 5 or x[3] not in sizes or x[1] != i32: return False
        t = sizes[x[3]]
        return x[4] >= (m.types[t][3] if m.op(t) == OP_TYPE_VECTOR else 1)
    bad = [x for x in m.ins if past(x)]
    if not bad: return 0
    one = m.add_const(i32, 1)
    for x in bad: x[:] = [4 << 16 | OP_COPY_OBJECT, x[1], x[2], one]
    n = len(bad)
    return n


IMAGE_OPERAND_WORDS = [(0x01, 1), (0x02, 1), (0x04, 2), (0x08, 1), (0x10, 1), (0x20, 1), (0x40, 1), (0x80, 1)]   # Bias, Lod, Grad, ConstOffset, Offset, ConstOffsets, Sample, MinLod


def lower_sample_offsets(m):
    """A non-constant Offset image operand on OpImageSample{,Dref}{Implicit,Explicit}Lod (Maxwell's TEX .AOFFI with the offsets in a register) moved into the coordinates:
    coord.xy += vec(offset) / the size of the level sampled (Vulkan allows Offset only on gathers without maintenance8, VUID-RuntimeSpirv-Offset-10213; Qualcomm's driver of the
    Adreno 840 has no maintenance8). The level: Lod's value; with Grad, level 0; else OpImageQueryLod's level plus Bias; rounded and clamped to the image's levels. Exact for a
    sample of one level (nearest or bilinear, the level an integer); between two levels the hardware shifts each level by the offset in its own texels, this by the rounded
    level's. Splatoon Raiders' Hoian_UBER pixel shaders (2063291119471f6a, 5e83c6d05463b8b5, ba504f7a86f86d0c): an offset the translator keeps in a Function variable that holds
    a constant on the only path that samples. → whether a sample was changed"""
    OPS = {87: 5, 88: 5, 89: 6, 90: 6}   # opcode → the index of its image operands mask
    def todo_list(): return [k for k, x in enumerate(m.ins) if (x[0] & 0xffff) in OPS and len(x) > OPS[x[0] & 0xffff] and x[OPS[x[0] & 0xffff]] & 0x10]
    if m.opcodes().isdisjoint(OPS) or not todo_list(): return False
    glsl = ensure_glsl(m)   # every declaration first: they move the instructions below them
    if 50 not in m.caps:   # ImageQuery
        at = max(k for k, x in enumerate(m.ins) if x[0] & 0xffff == OP_CAPABILITY)
        m.ins.insert(at + 1, [2 << 16 | OP_CAPABILITY, 50]); m.caps.append(50)
    f32 = m.add_type(OP_TYPE_FLOAT, 32); i32 = m.add_type(OP_TYPE_INT, 32, 1); v2f = m.add_type(OP_TYPE_VECTOR, f32, 2)
    ivec = {1: i32, **{q: m.add_type(OP_TYPE_VECTOR, i32, q) for q in (2, 3, 4)}}
    c0, c1 = m.add_const(i32, 0), m.add_const(i32, 1)
    type_of = {}
    for x in m.ins:
        if len(x) >= 3 and x[1] in m.types: type_of[x[2]] = x[1]
    todo = todo_list()
    lowered = {}
    for k in todo:
        x = m.ins[k]; op = x[0] & 0xffff; mi = OPS[op]; mask = x[mi]
        si, coord = x[3], x[4]
        img_t = m.types[type_of[si]][2]; it = m.types[img_t]
        dim, arrayed = it[3], it[5]
        n = {0: 1, 1: 2, 2: 3}.get(dim)
        if n is None: continue   # Offset is not allowed on cube images, nor on other dimensions
        pos, cur = {}, mi + 1
        for bit, cnt in IMAGE_OPERAND_WORDS:
            if mask & bit: pos[bit] = cur; cur += cnt
        pre = []
        def em(o, ty, *ops):
            r = m.new_id(); pre.append([(3 + len(ops)) << 16 | o, ty, r, *ops]); return r
        img = em(100, img_t, si)   # OpImage
        if 0x02 in pos: lv = x[pos[0x02]]
        elif 0x04 in pos: lv = None
        else:
            lv = em(OP_COMPOSITE_EXTRACT, f32, em(105, v2f, si, coord), 0)   # OpImageQueryLod: the level accessed
            if 0x01 in pos: lv = em(OP_FADD, f32, lv, x[pos[0x01]])
        if lv is None: level = c0
        else:
            top = em(130, i32, em(106, i32, img), c1)   # OpISub(OpImageQueryLevels, 1)
            level = em(OP_EXT_INST, i32, glsl, 45, em(110, i32, em(OP_EXT_INST, f32, glsl, 1, lv)), c0, top)   # SClamp(ConvertFToS(Round(lv)), 0, levels - 1)
        nq = n + arrayed
        size = em(103, ivec[nq], img, level)   # OpImageQuerySizeLod
        off = x[pos[0x10]]
        ct = type_of[coord]; nc = m.types[ct][3] if m.op(ct) == OP_TYPE_VECTOR else 1
        comps = [em(OP_COMPOSITE_EXTRACT, f32, coord, c) for c in range(nc)] if nc > 1 else [coord]
        for c in range(n):
            sc = size if nq == 1 else em(OP_COMPOSITE_EXTRACT, i32, size, c)
            oc = off if n == 1 else em(OP_COMPOSITE_EXTRACT, i32, off, c)
            comps[c] = em(OP_FADD, f32, comps[c], em(136, f32, em(111, f32, oc), em(111, f32, sc)))   # + float(offset) / float(size)
        nco = comps[0] if nc == 1 else em(OP_COMPOSITE_CONSTRUCT, ct, *comps)
        nm = mask & ~0x10
        y = x[:4] + [nco] + x[5:mi]
        if nm:
            y.append(nm)
            for bit, cnt in IMAGE_OPERAND_WORDS:
                if mask & bit and bit != 0x10: y.extend(x[pos[bit]:pos[bit] + cnt])
        y[0] = len(y) << 16 | op
        lowered[k] = pre + [y]
    if not lowered: return False
    out = []
    for k, x in enumerate(m.ins): out.extend(lowered.get(k, [x]))
    m.ins = out; m.index()
    return True


def _dominance(blks, preds):
    """A test dominates(a, b) for a function's blocks (blks in order, the first the entry; preds {block: its predecessors}) that answers as the maximal fixed point of
    dom(b) = {b} | the intersection of dom(p) over b's predecessors, with dom(entry) = {entry} and dom(b) = {b} for a block without predecessors: the dominator tree
    (Cooper, Harvey and Kennedy's iteration) of the blocks reachable from those roots, and every block dominating one that no root reaches (a cycle entered only from
    itself, whose set the fixed point leaves full). Memory O(blocks); the sets of the fixed point were O(blocks^2): 16.5 GB on a 10 MB compute module"""
    roots = [blks[0]] + [b for b in blks[1:] if not preds[b]]
    succs = {b: [] for b in blks}
    for b in blks[1:]:
        for p in preds[b]: succs[p].append(b)
    post, seen = [], set(roots)
    for r in roots:   # postorder, iteratively (a module has tens of thousands of blocks)
        stack = [(r, iter(succs[r]))]
        while stack:
            b, it = stack[-1]
            for s in it:
                if s not in seen: seen.add(s); stack.append((s, iter(succs[s]))); break
            else: post.append(b); stack.pop()
    num = {b: i for i, b in enumerate(post)}   # postorder number; the virtual root above every root is len(post)
    top = len(post); idom = {r: top for r in roots}
    order = [b for b in reversed(post) if b not in idom]
    def meet(a, b):
        while a != b:
            while a < b: a = num_idom[a]
            while b < a: b = num_idom[b]
        return a
    num_idom = {top: top}
    for r in roots: num_idom[num[r]] = top
    chg = True
    while chg:
        chg = False
        for b in order:
            nb = num[b]; new = None
            for p in preds[b]:
                np_ = num.get(p)
                if np_ is None or np_ not in num_idom: continue   # a predecessor no root reaches (its set is full), or not reached yet
                new = np_ if new is None else meet(np_, new)
            if new is not None and num_idom.get(nb) != new: num_idom[nb] = new; chg = True
    kids = collections.defaultdict(list)
    for n, d in num_idom.items():
        if n != top: kids[d].append(n)
    pre, out_, t = {}, {}, 0
    stack = [(top, False)]
    while stack:   # entry and exit times in the dominator tree
        n, done = stack.pop()
        if done: out_[n] = t; t += 1; continue
        pre[n] = t; t += 1; stack.append((n, True)); stack.extend((k, False) for k in kids[n])
    def dominates(a, b):
        nb = num.get(b)
        if nb is None: return True   # no root reaches b: every block is in its set
        na = num.get(a)
        if na is None: return False
        return pre[na] <= pre[nb] and out_[nb] <= out_[na]
    return dominates


GLSL_FABS = 4
SUPPORT_RENDER_SCALE = 5   # Ryujinx's SupportBufferField.RenderScale: the support buffer struct's member of the render scales


def scale_identity(m):
    """Calls of the translator's render-scale helpers (Ryujinx HelperFunctionManager TexelFetchScale, TextureSizeUnscale; TexturePass inserts one a coordinate or size
    component of every texel fetch, image access and size query) replaced by their first argument. Each helper begins `if (render_scale[i] == 1.0) return input;`, and the
    support buffer's render scales are always 1.0 (dmsh_abi_vk.h DMSH_VK_KIND_SUPPORT; vka_bind.c vka_support_fill), so every call returns its input. The calls cost
    the driver's compiler, not the GPU: Pokopia's compute shader af8f64d9f5542ef2 walks a list with 2,612 dependent fetches, each scaled by two calls of a helper with a
    branch (5,224 calls, 1.6 MB of SPIR-V), and Qualcomm's compiler took 60-77 s on it, its memory maps past vm.max_map_count on System Driver v800.72 (the process aborted);
    without the calls, 3.7 s (docs/reference/memory.md "One driver compile can fill the process's memory maps alone"). A helper is recognised by its first block alone:
    a float loaded from the support buffer's render scales (or its absolute value) compared equal to 1.0, branching to a block that returns the first parameter, whose
    type is the function's result type. The helpers left without callers are removed. → calls replaced"""
    sup = {v for v, (ptr, sc) in m.vars.items() if m.names.get(v) == 'support_buffer' and sc == SC_UNIFORM}
    if not sup: return 0
    glsl = {x[1] for x in m.ins if x[0] & 0xffff == OP_EXT_INST_IMPORT and string_at(x, 2)[0] == 'GLSL.std.450'}
    ones = {c for c, (t, v) in m.consts.items() if m.op(t) == OP_TYPE_FLOAT and v == [0x3f800000]}
    helpers = set()
    for a, e in m.function_ranges():
        x = m.ins[a]
        if x[2] == m.entry_function(): continue
        body = m.ins[a:e + 1]
        params = [y[2] for y in body if y[0] & 0xffff == OP_FUNCTION_PARAMETER]
        ptype = [y[1] for y in body if y[0] & 0xffff == OP_FUNCTION_PARAMETER]
        if not params or ptype[0] != x[1]: continue
        labels = [i for i, y in enumerate(body) if y[0] & 0xffff == OP_LABEL]
        if len(labels) < 2: continue
        first = body[labels[0] + 1:labels[1]]
        defs = {y[2]: y for y in first if len(y) > 2}
        term = first[-1] if first else None
        if not term or term[0] & 0xffff != OP_BRANCH_CONDITIONAL: continue
        cmp_ = defs.get(term[1])
        if not cmp_ or cmp_[0] & 0xffff != OP_FORD_EQUAL: continue
        def scale_load(v):
            y = defs.get(v)
            if y and y[0] & 0xffff == OP_EXT_INST and y[3] in glsl and y[4] == GLSL_FABS: y = defs.get(y[5])
            if not y or y[0] & 0xffff != OP_LOAD: return False
            ac = defs.get(y[3])
            return bool(ac) and ac[0] & 0xffff in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and ac[3] in sup and len(ac) > 4 and const_int(m, ac[4]) == SUPPORT_RENDER_SCALE
        if not ((cmp_[3] in ones and scale_load(cmp_[4])) or (cmp_[4] in ones and scale_load(cmp_[3]))): continue
        t = next((i for i in labels if body[i][1] == term[2]), None)
        if t is None or t + 1 >= len(body): continue
        ret = body[t + 1]
        if ret[0] & 0xffff != OP_RETURN_VALUE or ret[1] != params[0]: continue
        helpers.add(x[2])
    if not helpers: return 0
    n = 0
    for k, x in enumerate(m.ins):
        if x[0] & 0xffff == OP_FUNCTION_CALL and x[3] in helpers:
            m.ins[k] = [4 << 16 | OP_COPY_OBJECT, x[1], x[2], x[4]]; n += 1
    called = {x[3] for x in m.ins if x[0] & 0xffff == OP_FUNCTION_CALL}
    for f in helpers - called:
        a, e = m.function_range(f)
        del m.ins[a:e + 1]
        m.ins = [y for y in m.ins if not (y[0] & 0xffff == OP_NAME and y[1] == f)]
    m.index()
    return n


def promote_locals(m):
    """Single-store (or unused) Function variables whose store dominates every load of them replaced by the stored value, so the translator's per-expression temporaries
    and lowered helper arguments do not leave tens of thousands of Function variables for the driver's pre-SSA passes (nir_opt_copy_prop_vars)"""
    lower_image_offsets(m)
    simplify_helpers(m)
    _promote(m)
    simplify_helpers(m)
    _promote(m)


def _promote(m):
    """promote_locals' second half. One pass a function finds everything: a variable not promoted has a use of another kind, a second store or a load its store does not
    dominate, and promoting others changes none of these (a promoted load's result becomes a stored value, and a value that is itself a variable is such a use)"""
    removed = set()
    # A function can only use its own locals. Editing backwards keeps the
    # earlier ranges valid, and module-scope debug records can be removed once.
    for a, e in reversed(m.function_ranges()):
        body = m.ins[a:e + 1]
        fvars = {x[2] for x in body if x[0] == LOCAL_HEAD and x[3] == SC_FUNCTION and x[2] not in m.decos}
        if not fvars: continue
        apart = fvars.isdisjoint
        bad, stores, loads = set(), {}, {}
        blk = None
        for idx, x in [(k, x) for k, x in enumerate(body) if x[0] == LABEL_HEAD or not apart(x)]:   # (one test for most instructions)
            head = x[0]
            if head == LABEL_HEAD:
                blk = x[1]
                if apart(x): continue
            if head & 0xffff == OP_VARIABLE and x[2] in fvars: continue
            if head == STORE_HEAD and x[1] in fvars and x[2] not in fvars:
                if x[1] in stores: bad.add(x[1])
                else: stores[x[1]] = (blk, idx, x[2])
                continue
            if head == LOAD_HEAD and x[3] in fvars:
                loads.setdefault(x[3], []).append((blk, idx, x[2]))
                continue
            for w in x[1:]:
                if w in fvars: bad.add(w)
        dominates = None
        good, remap = set(), {}
        for v in fvars - bad:
            ls = loads.get(v, ())
            if v not in stores:
                if not ls: good.add(v)
                continue
            sblk, sidx, val = stores[v]
            for lblk, lidx, _ in ls:
                if lblk == sblk:
                    if lidx < sidx: break
                    continue
                if dominates is None: dominates = _dominance(*_blocks(body))   # (only for a local that crosses blocks)
                if not dominates(sblk, lblk): break
            else:
                good.add(v)
                for _, _, lres in ls: remap[lres] = val
        if not good: continue
        for k in list(remap):
            v = remap[k]
            while v in remap: v = remap[v]
            remap[k] = v
        apart = (good | remap.keys()).isdisjoint
        def stays(x):   # the variables, their stores and their loads go; the other instructions take the stored values
            head = x[0]
            if head & 0xffff == OP_VARIABLE and x[2] in good or head == STORE_HEAD and x[1] in good or head == LOAD_HEAD and x[3] in good: return False
            _remap_operands(x, remap)
            return True
        m.ins[a:e + 1] = [x for x in body if apart(x) or stays(x)]
        removed |= good
    if removed:
        fn = m.first_function()
        m.ins[:fn] = [y for y in m.ins[:fn] if not (y[0] & 0xffff in (OP_NAME, OP_DECORATE) and y[1] in removed)]
    m.index()


def _blocks(body):
    """(a function's block labels in order, {label: the labels of the blocks that branch to it})"""
    blks = [x[1] for x in body if x[0] & 0xffff == OP_LABEL]
    preds = {b: set() for b in blks}
    blk = None
    for x in body:
        op = x[0] & 0xffff
        if op == OP_LABEL: blk = x[1]
        elif op == OP_BRANCH: preds[x[1]].add(blk)
        elif op == OP_BRANCH_CONDITIONAL: preds[x[2]].add(blk); preds[x[3]].add(blk)
        elif op == OP_SWITCH:
            preds[x[2]].add(blk)
            for t in x[4::2]: preds[t].add(blk)
    return blks, preds


def hmma_helper(m):
    """The translator's HMMA.16816 helper (HelperFunctionManager.GenerateHmma16816F16) when it has the translator's shape: 11 pointer arguments, one block, 8 + 64 accesses
    of one Workgroup array of u32 used by nothing else, two subgroup barriers → {fid, i32, u32, scratch, barrier}, else None"""
    fid = functions_named(m).get(HMMA_NAME)
    if fid is None: return None
    a, e = m.function_range(fid)
    i32 = m.ins[a][1]
    if m.int_type(i32) != (32, 1): return None
    params = [x for x in m.ins[a + 1:e] if x[0] & 0xffff == OP_FUNCTION_PARAMETER]
    if len(params) != 11 or any(m.types.get(p[1], [0, 0, 0, 0])[2:4] != [SC_FUNCTION, i32] for p in params): return None
    body = m.ins[a + 1 + len(params):e]
    if sum(1 for x in body if x[0] & 0xffff == OP_LABEL) != 1: return None
    chains = [x for x in body if x[0] & 0xffff in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN)]
    if len(chains) != 8 + 64 or len({x[3] for x in chains}) != 1: return None
    scratch = chains[0][3]; pwu = chains[0][1]
    if m.vars.get(scratch, (0, 0))[1] != SC_WORKGROUP or m.types.get(pwu, [0, 0, 0])[2] != SC_WORKGROUP: return None
    u32 = m.pointee(pwu)[1]; arr = m.pointee(m.vars[scratch][0])[1]
    if m.int_type(u32) != (32, 0) or m.op(arr) != OP_TYPE_ARRAY or m.types[arr][2] != u32 or m.consts[m.types[arr][3]][1][0] % 4: return None
    if any(scratch in x[1:] for k, x in enumerate(m.ins) if not (a <= k <= e) and not (x[0] & 0xffff in (OP_NAME, OP_DECORATE, OP_VARIABLE) or 19 <= x[0] & 0xffff <= 52)):
        return None   # the scratch array is the helper's alone
    groups, cur = [], None   # runs of barrier instructions: two equal ones (the translator's subgroupBarrier, or a memory barrier and an execution barrier)
    for x in body:
        if x[0] & 0xffff in (OP_CONTROL_BARRIER, OP_MEMORY_BARRIER):
            if cur is None: cur = []; groups.append(cur)
            cur.append(list(x))
        else: cur = None
    if len(groups) != 2 or groups[0] != groups[1]: return None
    return {'fid': fid, 'i32': i32, 'u32': u32, 'scratch': scratch, 'barrier': groups[0]}


def hmma_lds(m, keep=None):
    """Every call of the translator's HMMA.16816 helper (f16 sources and accumulator) replaced at its call site, with the gathers of A and B shared by the calls of a block
    that take the same fragments. The translator's body stores the lane's 8 fragment words into its warp's 256-word block of the scratch array, then reads 64 words one by one
    (both rows of A, both columns of B, for each output) and converts each half: 240 calls in agl's upscaler network on Donkey Kong Bananza, 35 ms a dispatch on the Adreno
    840 with Qualcomm's driver, 29 ms on Turnip (with its shuffles). Here the block is uvec4 rows: A row-major (16 rows of 8 words) and B transposed (8 rows), each row's k
    words in the order (k-word t, t + 4) for t = 0..3 so a lane's two words of a row are adjacent; C stays in the lane, which is the only one to need it. A gather is the
    stores, a subgroup barrier, 8 uvec4 reads (the lane's two rows of A and two columns of B, converted to f32 once), a barrier; a call whose A (or B) fragments are those of
    an earlier call in the block (the same value numbers, BlockValues) reuses its rows: agl's network multiplies two A tiles by two B tiles, so 8 calls gather 4 A and 6 B.
    The arithmetic is the translator's (f32 FMAs from C over k in order, one rounding to f16), so D is bit for bit the same. 8.0 ms instead of 35 on Qualcomm's driver,
    10.7 ms instead of 29 on Turnip (with shuffle_lds; 13 ms with the translator's body). The helper function is removed.
    The rows kept for later calls are bounded: after each call only the `keep` tiles (HMMA_KEEP) needed soonest stay (Belady's order over the block's calls, known here),
    and a tile needed again after it was dropped is gathered again. Kept tiles are live f32 registers (32 a tile): agl's network on Ocarina of Time multiplies 132 tiles in
    192 calls of one block, and keeping all of them (up to 11 live at once) made Qualcomm's driver spill 36 KB an invocation (57 ms a dispatch; 5.8 ms keeping 3, which
    gathers 192 tiles instead of 132; 7.8 ms keeping 4, 36 ms keeping 6; 9.0 ms keeping none). Caching the packed words instead and converting at each use was slower
    (the driver merges the conversions back). D is the same bits whatever is kept. HMMA_KEEP is 2, not 3: on Turnip, OoT's network takes 7.2 ms keeping 2 and 23.7
    keeping 3 (6.1 and 5.8 on Qualcomm's), and Splatoon Raiders' (372 calls on 222 tiles in one block, more values live around them) spills keeping 3 on both drivers:
    78 / 120 ms a dispatch (Qualcomm / Turnip) against 48 / 58 keeping 2 and 640 / over a second keeping all; DKB's blocks need no more than 2 (7.8 / 9.1 ms either way).
    → number of calls lowered (0: no helper of the translator's shape; the module is then unchanged)"""
    h = hmma_helper(m)
    if h is None: return 0
    if keep is None: keep = HMMA_KEEP
    fid, i32, u32, scratch = h['fid'], h['i32'], h['u32'], h['scratch']
    glsl = ensure_glsl(m)
    f32 = m.add_type(OP_TYPE_FLOAT, 32); v2f = m.add_type(OP_TYPE_VECTOR, f32, 2); uv4 = m.add_type(OP_TYPE_VECTOR, u32, 4)
    n = m.consts[m.types[m.pointee(m.vars[scratch][0])[1]][3]][1][0]
    arr4 = m.add_type(OP_TYPE_ARRAY, uv4, m.add_const(u32, n // 4))
    p_arr4 = m.add_type(OP_TYPE_POINTER, SC_WORKGROUP, arr4); p_uv4 = m.add_type(OP_TYPE_POINTER, SC_WORKGROUP, uv4); p_u = m.add_type(OP_TYPE_POINTER, SC_WORKGROUP, u32)
    k = next(k for k, x in enumerate(m.ins) if x[0] & 0xffff == OP_VARIABLE and x[2] == scratch)
    x = m.ins.pop(k); x[1] = p_arr4; m._insert_decl(x)   # the scratch array as uvec4s, declared after its new type
    CI = {v: m.add_const(i32, v) for v in (1, 2, 3, 8, 32)}
    CU = {v: m.add_const(u32, v) for v in (0, 1)}
    m.index()
    calls = 0
    def tile_keys(x, V):   # [OpFunctionCall, i32, result, fid, lane, base, a0..a3, b0, b1, c0, c1, d1 (out)] → its A and B tiles' keys
        key = [V.key_of_var(p) for p in x[4:14]]
        return ('A', *key[:6]), ('B', *key[:2], *key[6:8])
    for f in [x[2] for x in m.ins if x[0] & 0xffff == OP_FUNCTION and x[2] != fid]:
        a, e = m.function_range(f)
        seq = []; V = BlockValues(m)   # the tiles of each call in order (the value numbers as the lowering below sees them: its D1 store is a new value)
        for x in m.ins[a:e + 1]:
            if x[0] & 0xffff == OP_FUNCTION_CALL and x[3] == fid:
                seq.append(tile_keys(x, V)); V.see([3 << 16 | OP_STORE, x[14], ('d1', len(seq))])
            else: V.see(x)
        uses = {}   # tile → the call numbers (in this function's order) that take it; a block's tiles never match another block's (BlockValues)
        for i, ks in enumerate(seq):
            for q in ks: uses.setdefault(q, []).append(i)
        out = []; V = BlockValues(m); cache = {}; ci = 0
        def em(op, ty, *ops):
            r = m.new_id(); out.append([(3 + len(ops)) << 16 | op, ty, r, *ops]); return r
        def I(op, p, q): return em(op, i32, p, q)
        def cvt(w):   # a row's 8 words in k order → (lo, hi) f32 pairs
            u = [em(OP_EXT_INST, v2f, glsl, GLSL_UNPACK_HALF_2X16, x) for x in w]
            return [(em(OP_COMPOSITE_EXTRACT, f32, v, 0), em(OP_COMPOSITE_EXTRACT, f32, v, 1)) for v in u]
        def next_use(q, i): return next((j for j in uses[q] if j > i), None)
        for x in m.ins[a:e + 1]:
            op = x[0] & 0xffff
            if op == OP_LABEL: cache = {}
            if not (op == OP_FUNCTION_CALL and x[3] == fid): V.see(x); out.append(x); continue
            args = x[4:15]
            kA, kB = seq[ci]
            need = [q for q in (kA, kB) if q not in cache]
            if need:
                lane, bse = em(OP_LOAD, i32, args[0]), em(OP_LOAD, i32, args[1])
                g = I(OP_SHR_LOGICAL, lane, CI[2]); t = I(OP_BITWISE_AND, lane, CI[3])
                b4 = I(OP_SHR_LOGICAL, bse, CI[2])   # the warp's block in uvec4s: A rows at 2 r, B rows at 32 + 2 n
                vi = I(OP_SHR_LOGICAL, t, CI[1]); c0 = em(OP_BITCAST, u32, I(OP_SHL_LOGICAL, I(OP_BITWISE_AND, t, CI[1]), CI[1])); c1 = em(OP_IADD, u32, c0, CU[1])
                rowA = lambda r: I(OP_IADD, b4, I(OP_SHL_LOGICAL, r, CI[1]))
                rowB = lambda c: I(OP_IADD, b4, I(OP_IADD, CI[32], I(OP_SHL_LOGICAL, c, CI[1])))
                def st(row, w0, w1):   # the lane's k-words t and t + 4 of a row: components 2 (t & 1) and + 1 of its uvec4 t / 2
                    v4 = I(OP_IADD, row, vi)
                    for c, w in ((c0, w0), (c1, w1)): out.append([3 << 16 | OP_STORE, em(OP_ACCESS_CHAIN, p_u, scratch, v4, c), em(OP_BITCAST, u32, w)])
                g8 = I(OP_IADD, g, CI[8])
                if kA in need:
                    st(rowA(g), em(OP_LOAD, i32, args[2]), em(OP_LOAD, i32, args[4]))
                    st(rowA(g8), em(OP_LOAD, i32, args[3]), em(OP_LOAD, i32, args[5]))
                if kB in need: st(rowB(g), em(OP_LOAD, i32, args[6]), em(OP_LOAD, i32, args[7]))
                out.extend(list(b) for b in h['barrier'])
                def ld_row(r0):   # a row's 8 words, read as two uvec4, converted to (lo, hi) f32 pairs in k order
                    w = []
                    for p in range(2):
                        v4 = em(OP_LOAD, uv4, em(OP_ACCESS_CHAIN, p_uv4, scratch, I(OP_IADD, r0, CI[1]) if p else r0))
                        w += [em(OP_COMPOSITE_EXTRACT, u32, v4, c) for c in range(4)]
                    return cvt([w[2 * (kw % 4) + kw // 4] for kw in range(8)])
                if kA in need: cache[kA] = [ld_row(rowA(g)), ld_row(rowA(g8))]
                if kB in need:
                    t2 = I(OP_SHL_LOGICAL, t, CI[1]); cache[kB] = [ld_row(rowB(t2)), ld_row(rowB(I(OP_IADD, t2, CI[1])))]
                out.extend(list(b) for b in h['barrier'])
            A, B = cache[kA], cache[kB]
            d = []
            for q in range(2):   # D rows g, g + 8: the translator's order, C then k = 0..15 per output
                cv = em(OP_EXT_INST, v2f, glsl, GLSL_UNPACK_HALF_2X16, em(OP_BITCAST, u32, em(OP_LOAD, i32, args[8 + q])))
                acc = [em(OP_COMPOSITE_EXTRACT, f32, cv, 0), em(OP_COMPOSITE_EXTRACT, f32, cv, 1)]
                for j in range(2):
                    for kw in range(8):
                        for hh in range(2):
                            acc[j] = em(OP_EXT_INST, f32, glsl, GLSL_FMA, A[q][kw][hh], B[j][kw][hh], acc[j])
                d.append(em(OP_BITCAST, i32, em(OP_EXT_INST, u32, glsl, GLSL_PACK_HALF_2X16, em(OP_COMPOSITE_CONSTRUCT, v2f, *acc))))
            st_out = [3 << 16 | OP_STORE, args[10], d[1]]
            out.append(st_out); V.see(st_out)
            out.append([4 << 16 | OP_COPY_OBJECT, i32, x[2], d[0]])
            nu = {q: next_use(q, ci) for q in cache}   # tiles kept for later calls: at most `keep`, those needed soonest (the others are gathered again)
            cache = {q: v for q, v in cache.items() if nu[q] is not None and q in sorted((q for q in nu if nu[q] is not None), key=nu.get)[:keep]}
            calls += 1; ci += 1
        m.ins[a:e + 1] = out
    a, e = m.function_range(fid)   # the helper, no longer called
    gone = {y[2] for y in m.ins[a:e + 1] if len(y) > 2 and (y[0] & 0xffff) not in NO_RESULT_OPS} | {y[1] for y in m.ins[a:e + 1] if y[0] & 0xffff == OP_LABEL}
    del m.ins[a:e + 1]
    m.ins = [y for y in m.ins if not (y[0] & 0xffff in (OP_NAME, OP_DECORATE) and y[1] in gone)]
    m.index()
    promote_locals(m)
    return calls


# ---------- Persistent work queues (after pragmata-android-lab) ----------
# PRAGMATA's two cluster-culling compute shaders (251426e9d44fd558, 12a52b683eec95c1) hand work between subgroups through a ring in a storage buffer with relaxed atomics: right on
# the Switch 2's GPU, whose caches keep the slots in order; on others a lane can see the count before the slot, spin on it for good, and the GPU is reset
DEC_COHERENT, OP_ATOMIC_IADD, OP_ATOMIC_UMIN, OP_MEMORY_MODEL = 23, 234, 237, 14
def order_persistent_queue(m, queue):
    """Order an audited GLSL450 queue's ring and status atomics, preserving their scope and operands."""
    if m.model != 'cs' or not any(x[0] & 0xffff == OP_MEMORY_MODEL and x[2] == 1 for x in m.ins):
        raise ValueError('persistent queue ordering requires a GLSL450 compute module')
    if not any(r['id'] == queue and r['desc'] == VK_STORAGE_BUFFER for r in m.resources()):
        raise ValueError('persistent queue is not a storage buffer')

    pointers = {queue}
    atomics = []
    ring = {OP_ATOMIC_COMPARE_EXCHANGE, OP_ATOMIC_UMIN}
    supported = ring | {OP_ATOMIC_IADD, OP_ATOMIC_OR}

    def const(ident):
        return m.consts.get(ident, (None, []))[1]

    for x in m.ins:
        op = x[0] & 0xffff
        if op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_COPY_OBJECT) and x[3] in pointers:
            pointers.add(x[2])
        if not 227 <= op <= 242 or (x[1] if op == 228 else x[3]) not in pointers:
            continue
        if op not in supported:
            raise ValueError(f'unexpected persistent queue atomic opcode {op}')
        if const(x[4]) != [1] or const(x[5]) != [0] or (op == OP_ATOMIC_COMPARE_EXCHANGE and const(x[6]) != [0]):
            raise ValueError('expected relaxed Device-scope queue atomics')
        atomics.append(x)
    if not ring <= {x[0] & 0xffff for x in atomics}:
        raise ValueError('missing queue slot insertion or extraction')

    uint = m.add_type(OP_TYPE_INT, 32, 0)
    acquire = m.add_const(uint, 0x40 | 0x2)   # UniformMemory | Acquire
    acq_rel = m.add_const(uint, 0x40 | 0x8)   # UniformMemory | AcquireRelease
    for x in atomics:
        x[5] = acq_rel
        if x[0] & 0xffff == OP_ATOMIC_COMPARE_EXCHANGE:
            x[6] = acquire   # Failure only reads the old slot.

    if DEC_COHERENT not in m.decos.get(queue, {}):
        at = next(i for i, x in enumerate(m.ins) if x[0] & 0xffff in (OP_DECORATE, OP_MEMBER_DECORATE))
        m.ins.insert(at, [3 << 16 | OP_DECORATE, queue, DEC_COHERENT])
    ring_atomics = {id(x) for x in atomics if x[0] & 0xffff in ring}
    out = []
    for x in m.ins:
        out.append(x)
        if id(x) in ring_atomics:
            # Each participating lane completes its coherent slot access before the
            # existing ballot can count it toward the leader's occupancy update.
            out.append([3 << 16 | OP_MEMORY_BARRIER, x[4], acq_rel])
    m.ins = out
    m.index()
    return len(atomics), len(ring_atomics)


def find_persistent_queue(m):
    """Detect a GLSL450 compute storage buffer whose relaxed Device-scope atomics implement a persistent work queue
    (both slot insertion/extraction CAS/UMin and optional IAdd/Or status updates). Returns the variable id or None."""
    if m.model != 'cs' or not any(x[0] & 0xffff == OP_MEMORY_MODEL and x[2] == 1 for x in m.ins):
        return None
    ring = {OP_ATOMIC_COMPARE_EXCHANGE, OP_ATOMIC_UMIN}
    supported = ring | {OP_ATOMIC_IADD, OP_ATOMIC_OR}
    def const(ident):
        return m.consts.get(ident, (None, []))[1]
    for r in m.resources():
        if r['desc'] != VK_STORAGE_BUFFER:
            continue
        qid = r['id']
        pointers = {qid}
        ops = set()
        ok = True
        for x in m.ins:
            op = x[0] & 0xffff
            if op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_COPY_OBJECT) and x[3] in pointers:
                pointers.add(x[2])
            if not 227 <= op <= 242 or (x[1] if op == 228 else x[3]) not in pointers:
                continue
            if op not in supported:
                ok = False
                break
            if const(x[4]) != [1] or const(x[5]) != [0] or (op == OP_ATOMIC_COMPARE_EXCHANGE and const(x[6]) != [0]):
                ok = False
                break
            ops.add(op)
        if ok and ring <= ops:
            return qid
    return None


def cap_non_barrier_loops(m, max_iters=1024):
    """Bound non-barrier loops in a persistent-queue compute module to prevent GPU watchdog resets if a
    work-stealing ring spin-waits or a subgroup reservation overflows on non-NVIDIA GPUs. Returns capped loop count."""
    t_bool = m.add_type(OP_TYPE_BOOL)
    t_u32 = m.add_type(OP_TYPE_INT, 32, 0)
    p_fn_u32 = m.add_type(OP_TYPE_POINTER, SC_FUNCTION, t_u32)
    c0 = m.add_const(t_u32, 0)
    c1 = m.add_const(t_u32, 1)
    ccap = m.add_const(t_u32, max_iters)
    first_fn = next(i for i, x in enumerate(m.ins) if (x[0] & 0xffff) == OP_FUNCTION)
    out = list(m.ins[:first_fn])
    i = first_fn
    total = 0
    while i < len(m.ins):
        j = i + 1
        while j < len(m.ins) and (m.ins[j][0] & 0xffff) != OP_FUNCTION_END:
            j += 1
        fn = m.ins[i:j + 1]
        i = j + 1
        cont_to_loop = {}
        cur_lbl = None
        blocks = {}
        order = []
        for ins in fn:
            op = ins[0] & 0xffff
            if op == OP_LABEL:
                cur_lbl = ins[1]
                blocks[cur_lbl] = []
                order.append(cur_lbl)
            elif cur_lbl is not None:
                blocks[cur_lbl].append(ins)
        for lbl in order:
            for ins in blocks[lbl]:
                if (ins[0] & 0xffff) == OP_LOOP_MERGE:
                    ih = order.index(lbl)
                    im = order.index(ins[1])
                    if not any((x[0] & 0xffff) == OP_CONTROL_BARRIER for b in order[ih:im] for x in blocks[b]):
                        cont_to_loop[ins[2]] = (lbl, ins[1])
        if not cont_to_loop:
            out.extend(fn)
            continue
        cnt_var = m.new_id()
        entry_lbl = order[0]
        cur_lbl = None
        inited = False
        new_fn = []
        for ins in fn:
            op = ins[0] & 0xffff
            if op == OP_LABEL:
                cur_lbl = ins[1]
                new_fn.append(ins)
                if cur_lbl == entry_lbl:
                    new_fn.append([4 << 16 | OP_VARIABLE, p_fn_u32, cnt_var, SC_FUNCTION])
                continue
            if cur_lbl == entry_lbl and not inited and op != OP_VARIABLE:
                new_fn.append([3 << 16 | OP_STORE, cnt_var, c0])
                inited = True
            if cur_lbl in cont_to_loop and op in (OP_BRANCH, OP_BRANCH_CONDITIONAL):
                hdr, merge = cont_to_loop[cur_lbl]
                if op == OP_BRANCH_CONDITIONAL and ins[2] == hdr and ins[3] == merge:
                    cond = ins[1]
                elif op == OP_BRANCH and ins[1] == hdr:
                    cond = None
                else:
                    new_fn.append(ins)
                    continue
                v_cur, v_nxt, v_ok = m.new_id(), m.new_id(), m.new_id()
                new_fn.append([4 << 16 | OP_LOAD, t_u32, v_cur, cnt_var])
                new_fn.append([5 << 16 | OP_IADD, t_u32, v_nxt, v_cur, c1])
                new_fn.append([3 << 16 | OP_STORE, cnt_var, v_nxt])
                new_fn.append([5 << 16 | OP_ULESS_THAN, t_bool, v_ok, v_nxt, ccap])
                if cond is not None:
                    v_and = m.new_id()
                    new_fn.append([5 << 16 | OP_LOGICAL_AND, t_bool, v_and, cond, v_ok])
                    new_fn.append([4 << 16 | OP_BRANCH_CONDITIONAL, v_and, hdr, merge])
                else:
                    new_fn.append([4 << 16 | OP_BRANCH_CONDITIONAL, v_ok, hdr, merge])
                total += 1
            else:
                new_fn.append(ins)
        out.extend(new_fn)
    m.ins = out
    m.index()
    return total


# ---- Raw loads grouped by their base (from Swap2-Native 638847860 and cbf728c2c, GPL-3.0) ----
# Two passes over the raw load helpers' calls, run before cache_raw_loads, which handles the calls they leave. Pixel and compute shaders only
# (vk_android_build.py): a vertex shader's go to direct_raw_loads, which needs the straight main these would break up. Their measurements, Resident Evil Requiem's
# street on an Adreno 830 with Turnip: GPU 95.6 -> 88.0 ms (uniform_base_loads) and 91 -> 82 ms (group_raw_loads).
# The names with rg_ are that project's versions of functions this file has in another form.
OP_PHI, OP_TERMINATE_INVOCATION, OP_DEMOTE_TO_HELPER = 245, 4416, 5380

def _cfg(body):
    """{label: [successor labels ('exit' for a return, kill or unreachable)]}, [labels in order], {label: [instructions]}, {label: (its conditional branch's condition
    or switch selector, or None)} of one function's body"""
    succ, order, ins, cond, cur = {}, [], {}, {}, None
    for x in body:
        op = x[0] & 0xffff
        if op == OP_LABEL: cur = x[1]; order.append(cur); succ[cur], ins[cur], cond[cur] = [], [], None; continue
        if cur is None: continue
        ins[cur].append(x)
        if op == OP_BRANCH: succ[cur] = [x[1]]
        elif op == OP_BRANCH_CONDITIONAL: succ[cur] = [x[2], x[3]]; cond[cur] = x[1]
        elif op == OP_SWITCH: succ[cur] = [x[2]] + [x[k] for k in range(4, len(x), 2)]; cond[cur] = x[1]
        elif op in (OP_RETURN, OP_RETURN_VALUE, OP_KILL, 255, OP_TERMINATE_INVOCATION): succ[cur] = ['exit']
    return succ, order, ins, cond

rg_NO_RESULT_OPS = {OP_STORE, OP_CONTROL_BARRIER, OP_MEMORY_BARRIER, OP_RETURN, OP_RETURN_VALUE, 246, 247, 249, 250, 251, 252, OP_FUNCTION_END}

SC_PHYSICAL_STORAGE_BUFFER, CAP_PHYSICAL_STORAGE_BUFFER, LOOP_DONT_UNROLL, MA_ALIGNED_ = 5349, 5347, 0x2, 0x2

GMEM_MAP_LOG2, GMEM_MAP_ENTRY_WORDS = 13, 8   # the Android host's table: vka.h VKA_GMEM_MAP_ENTRIES (1 << 13); dmsh_abi.h DMSH_GMEM_MAP_ENTRY / 4 (GmemMapEntryWords)

_OPS_NONE = {0, 1, 8, 317, OP_FUNCTION, OP_FUNCTION_PARAMETER, OP_FUNCTION_END, OP_VARIABLE, OP_LABEL, OP_LOOP_MERGE, OP_SELECTION_MERGE, OP_BRANCH, OP_KILL, OP_RETURN, 255,
             OP_EMIT_VERTEX, 219, OP_TERMINATE_INVOCATION, OP_DEMOTE_TO_HELPER, 5364, 5365}

_OPS_FROM_1 = {OP_CONTROL_BARRIER, OP_MEMORY_BARRIER, 228, OP_EMIT_STREAM_VERTEX, 221, 5294, 5295}   # no result, every operand an id: barriers, OpAtomicStore, stream and mesh emits

_OPS_FROM_3 = ({OP_FUNCTION_CALL, OP_IMAGE_TEXEL_POINTER, OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_PTR_ACCESS_CHAIN, 70, 77, OP_VECTOR_INSERT_DYNAMIC, OP_COMPOSITE_CONSTRUCT,
                OP_COPY_OBJECT, 84, 86, OP_CONVERT_U_TO_PTR, OP_BITCAST, 227, OP_PHI, 365, 366} | set(range(100, 108)) | set(range(109, 118)) | set(range(126, 153))
               | set(range(154, 158)) | set(range(164, 192)) | set(range(194, 206)) | set(range(207, 216)) | set(range(229, 243)) | set(range(333, 342)) | set(range(343, 349)))

_OPS_IMAGE_MASK = {87: 5, 88: 5, 91: 5, 92: 5, 95: 5, 98: 5, 89: 6, 90: 6, 93: 6, 94: 6, 96: 6, 97: 6, 99: 4}   # image sample / fetch / gather / read / write: the image operands mask

_OPS_GROUP_LITERAL = {342} | set(range(349, 365))   # OpGroupNonUniformBallotBitCount and the arithmetic group operations: word 4 is the GroupOperation literal

def value_operands(x):
    """The positions in a function-body instruction of the operands that are ids of values or pointers (types, results, labels and literals left out), so an id is
    replaced only where it is an id: a literal (an image operands mask, a component index, an alignment) may equal one. None for an opcode this table does not know;
    the caller then leaves the function as it is"""
    op, n = x[0] & 0xffff, len(x)
    if op in _OPS_FROM_3: return range(3, n)
    if op == OP_LOAD: return (3,)
    if op in (OP_STORE, 63): return (1, 2)   # (63: OpCopyMemory; memory operands follow)
    if op in _OPS_NONE: return ()
    if op in (OP_BRANCH_CONDITIONAL, OP_SWITCH, OP_RETURN_VALUE): return (1,)
    if op == OP_EXT_INST: return range(5, n)
    if op in (OP_COMPOSITE_EXTRACT, 68): return (3,)   # (68: OpArrayLength)
    if op in (OP_COMPOSITE_INSERT, OP_VECTOR_SHUFFLE): return (3, 4)
    if op in _OPS_FROM_1: return range(1, n)
    if op in _OPS_IMAGE_MASK: return [p for p in range(1 if op == OP_IMAGE_WRITE else 3, n) if p != _OPS_IMAGE_MASK[op]]
    if op in _OPS_GROUP_LITERAL: return [p for p in range(3, n) if p != 4]
    return None

def raw_helpers(m):
    """The GlobalToStorage raw helpers of a module: its non-entry functions that make a physical pointer (OpConvertUToPtr) → [function id]"""
    if CAP_PHYSICAL_STORAGE_BUFFER not in m.caps: return []
    ent, out, cur = (m.entry_function() if m.entry else None), [], None
    for x in m.ins:
        op = x[0] & 0xffff
        if op == OP_FUNCTION: cur = x[2]
        elif op == OP_CONVERT_U_TO_PTR and cur != ent and cur not in out: out.append(cur)
    return out

def rg_dominance(blks, preds):
    """A test dominates(a, b) for a function's blocks (blks in order, the first the entry; preds {block: its predecessors}) that answers as the maximal fixed point of
    dom(b) = {b} | the intersection of dom(p) over b's predecessors, with dom(entry) = {entry} and dom(b) = {b} for a block without predecessors: the dominator tree
    (Cooper, Harvey and Kennedy's iteration) of the blocks reachable from those roots, and every block dominating one that no root reaches (a cycle entered only from
    itself). Memory O(blocks). Banana Native's (eden/v0.3.11 vk_android_spv.py rg_dominance)"""
    roots = [blks[0]] + [b for b in blks[1:] if not preds[b]]
    succs = {b: [] for b in blks}
    for b in blks[1:]:
        for p in preds[b]: succs[p].append(b)
    post, seen = [], set(roots)
    for r in roots:   # postorder, iteratively (a module has tens of thousands of blocks)
        stack = [(r, iter(succs[r]))]
        while stack:
            b, it = stack[-1]
            for s in it:
                if s not in seen: seen.add(s); stack.append((s, iter(succs[s]))); break
            else: post.append(b); stack.pop()
    num = {b: i for i, b in enumerate(post)}   # postorder number; the virtual root above every root is len(post)
    top, rootset = len(post), set(roots)
    order = [b for b in reversed(post) if b not in rootset]
    num_idom = {top: top}
    for r in roots: num_idom[num[r]] = top
    def meet(a, b):
        while a != b:
            while a < b: a = num_idom[a]
            while b < a: b = num_idom[b]
        return a
    chg = True
    while chg:
        chg = False
        for b in order:
            nb = num[b]; new = None
            for p in preds[b]:
                np_ = num.get(p)
                if np_ is None or np_ not in num_idom: continue   # a predecessor no root reaches, or not reached yet
                new = np_ if new is None else meet(np_, new)
            if new is not None and num_idom.get(nb) != new: num_idom[nb] = new; chg = True
    kids = collections.defaultdict(list)
    for n, d in num_idom.items():
        if n != top: kids[d].append(n)
    pre, out_, t = {}, {}, 0
    stack = [(top, False)]
    while stack:   # entry and exit times in the dominator tree
        n, done = stack.pop()
        if done: out_[n] = t; t += 1; continue
        pre[n] = t; t += 1; stack.append((n, True)); stack.extend((k, False) for k in kids[n])
    def dominates(a, b):
        nb = num.get(b)
        if nb is None: return True   # no root reaches b: every block is in its set
        na = num.get(a)
        if na is None: return False
        return pre[na] <= pre[nb] and out_[nb] <= out_[na]
    return dominates

def _const32(m, i):   # the value of a 32-bit integer constant, else None (value numbers below 0 are no ids)
    return m.consts[i][1][0] if i > 0 and i in m.consts and len(m.consts[i][1]) == 1 and (m.int_type(m.consts[i][0]) or (0,))[0] == 32 else None

def _align_bits(m, V, v, depth=0):   # how many low bits of value number v are known zero (at most 31)
    c = _const32(m, v)
    if c is not None: return 32 if c == 0 else min(31, (c & -c).bit_length() - 1)
    d = V.ops.get(v)
    if d is None or depth > 8: return 0
    op, a = d
    if op == OP_SHL_LOGICAL and len(a) == 2 and _const32(m, a[1]) is not None: return min(31, _align_bits(m, V, a[0], depth + 1) + (_const32(m, a[1]) & 31))
    if op == OP_BITWISE_AND and len(a) == 2: return max(_align_bits(m, V, a[0], depth + 1), _align_bits(m, V, a[1], depth + 1))
    if op in (OP_IADD, OP_ISUB, OP_BITWISE_OR, OP_BITWISE_XOR) and len(a) == 2: return min(_align_bits(m, V, a[0], depth + 1), _align_bits(m, V, a[1], depth + 1))
    if op == OP_IMUL and len(a) == 2: return min(31, _align_bits(m, V, a[0], depth + 1) + _align_bits(m, V, a[1], depth + 1))
    return 0

def _dyn_offset(m, V, v, depth=0):
    """(d, k) when the 32-bit value number v is d + k exactly (mod 2^32), k a constant: v = d + k, or v = (d + k) & mask with mask = ~(2^j - 1) and d's low j bits
    known zero (then v = d + (k & mask): Ampere's ALdcBindless offset ((Rb << 4) + off) & -4), each d itself taken apart the same way (the second word of a 64-bit
    read is (((Rb << 4) + off) & -4) + 4). Else None"""
    d = V.ops.get(v)
    if d is None or depth > 8: return None
    op, a = d
    if op == OP_IADD and len(a) == 2:
        k0, k1 = _const32(m, a[0]), _const32(m, a[1])
        if (k0 is None) != (k1 is None):
            x, k = (a[1], k0) if k0 is not None else (a[0], k1)
            inner = _dyn_offset(m, V, x, depth + 1)
            return (inner[0], (inner[1] + k) & 0xffffffff) if inner else (x, k)
    if op == OP_BITWISE_AND and len(a) == 2:
        for t, mk in ((a[0], a[1]), (a[1], a[0])):
            mask = _const32(m, mk)
            if mask is None or mask == 0: continue
            j = (mask & -mask).bit_length() - 1
            if mask != (0xffffffff >> j << j): continue   # (ones from bit j up)
            inner = _dyn_offset(m, V, t, depth + 1)
            if inner and _align_bits(m, V, inner[0]) >= j: return (inner[0], inner[1] & mask)
    return None

def _address_parts(m, V, defs, lo, hi):
    """(B, H, c): the 64-bit address (lo, hi) is (H:B) + c, c a 32-bit constant, when its low word is B + c and its high word H + (B + c < B ? 1 : 0), as the translator
    writes an address with an offset; else the two words as they are and c = 0. B and H are value numbers of V (equal numbers hold equal bits).
    An offset that is a dynamic part d plus a constant k (_dyn_offset), added with its sign (the high word H + (o >> 31, arithmetic) + the carry: Ampere's bindless
    reads, o = ((Rb << 4) + k) & -4), gives (B', H, k), B' a number of its own for (B, d): words at one B' are at (H:B) + d + k, k apart. That holds while d + k
    does not wrap past 2^31 between two words of a run (offsets past 2 GB less GMEM_RUN_SPAN)"""
    vl, vh = V(lo), V(hi)
    sl, sh = V.adds.get(vl), V.adds.get(vh)
    if not sl or not sh: return (vl, vh, 0)
    def carry_of(s, b):   # whether number s is (vl < b ? 1 : 0)
        d = V.ops.get(s)
        if d is None or d[0] != OP_SELECT or _const32(m, d[1][1]) != 1 or _const32(m, d[1][2]) != 0: return False
        lt = V.ops.get(d[1][0])
        return lt is not None and lt[0] == OP_ULESS_THAN and lt[1][0] == vl and (lt[1][1] == b or (_const32(m, b) is not None and _const32(m, lt[1][1]) == _const32(m, b)))
    k0, k1 = _const32(m, sl[0]), _const32(m, sl[1])
    if (k0 is None) != (k1 is None):   # (exactly one of the low word's addends a constant)
        b, c = (sl[1], k0) if k0 is not None else (sl[0], k1)
        for h, s in ((sh[0], sh[1]), (sh[1], sh[0])):
            if carry_of(s, b) or carry_of(s, sl[0] if k0 is not None else sl[1]): return (b, h, c)   # (a sum is below one addend exactly when it is below the other)
        return (vl, vh, 0)
    for b, o in ((sl[0], sl[1]), (sl[1], sl[0])):
        dk = _dyn_offset(m, V, o)
        if dk is None: continue
        for hs, s in ((sh[0], sh[1]), (sh[1], sh[0])):
            if not carry_of(s, b): continue
            hp = V.adds.get(hs)   # H + (o >> 31)
            if not hp: continue
            for h, g in ((hp[0], hp[1]), (hp[1], hp[0])):
                sg = V.ops.get(g)
                if sg and sg[0] == OP_SHR_ARITH and sg[1][0] == o and _const32(m, sg[1][1]) == 31: return (V.num('dyn', b, dk[0]), h, dk[1])
    return (vl, vh, 0)

_PURE_OPS = {126, OP_ISUB, OP_IMUL, OP_SHR_LOGICAL, OP_SHR_ARITH, OP_SHL_LOGICAL, OP_BITWISE_OR, OP_BITWISE_XOR, OP_BITWISE_AND, 200, OP_SELECT} | set(range(164, 169)) \
    | set(range(170, 180))

class _Numbers:
    """Value numbers of one function's values for cache_raw_loads' addresses, by BlockValues' rules (a load of a Function variable is the value last stored to it in
    the block, or its (variable, version, block), a version every store, copy and call taking the variable moves; a bit cast or copy is its operand; an OpIAdd is
    its operands' numbers), each number one integer: an id, or a negative number for a load or a sum. Two values with one number hold the same bits; comparing two
    numbers is one comparison whatever the expression's depth (BlockValues' numbers are nested tuples). The other pure operations (_PURE_OPS: shifts, masks, selects,
    comparisons) are numbered by their opcode, result type and operands' numbers too, so a value the translator computes again from the same operands (Ampere's
    bindless base, decoded again at every read through one handle) has one number; ops maps such a number to (opcode, operand numbers). see(x) for every instruction of
    the function, in order"""
    def __init__(self): self.tab, self.adds, self.ops, self.vn, self.fvars, self.fbase, self.ver, self.stored, self.blk = {}, {}, {}, {}, set(), {}, {}, {}, 0
    def __call__(self, i): return self.vn.get(i, i)
    def num(self, *k): return self.tab.setdefault(k, -1 - len(self.tab))
    def bump(self, p):
        b = self.fbase.get(p, p); self.ver[b] = self.ver.get(b, 0) + 1; self.stored.pop(b, None)
    def see(self, m, x):
        op = x[0] & 0xffff
        if op == OP_LABEL: self.stored = {}; self.blk += 1
        elif (op == OP_VARIABLE and x[3] == SC_FUNCTION) or (op == OP_FUNCTION_PARAMETER and m.op(x[1]) == OP_TYPE_POINTER): self.fvars.add(x[2])
        elif op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and (x[3] in self.fvars or x[3] in self.fbase): self.fbase[x[2]] = self.fbase.get(x[3], x[3])
        elif op in (OP_STORE, 63, 64) and (x[1] in self.fvars or x[1] in self.fbase):
            self.bump(x[1])
            if op == OP_STORE and x[1] in self.fvars: self.stored[x[1]] = self(x[2])
        elif op == OP_LOAD and x[3] in self.fvars: self.vn[x[2]] = self.stored[x[3]] if x[3] in self.stored else self.num('ld', x[3], self.ver.get(x[3], 0), self.blk)
        elif op in (OP_BITCAST, OP_COPY_OBJECT): self.vn[x[2]] = self(x[3])
        elif op == OP_IADD:
            a, b = self(x[3]), self(x[4])
            self.vn[x[2]] = v = self.num(OP_IADD, a, b); self.adds[v] = (a, b); self.ops[v] = (op, (a, b))
        elif op in _PURE_OPS:
            a = tuple(self(i) for i in x[3:])
            self.vn[x[2]] = v = self.num(op, x[1], *a); self.ops[v] = (op, a)
        elif op == OP_FUNCTION_CALL:
            for p in x[4:]:
                if p in self.fvars or p in self.fbase: self.bump(p)

UNIFORM_RAW_MIN_CALLS = 12    # fewer raw loads than this: the shader keeps cache_raw_loads' form alone

UNIFORM_RAW_MAX_BASES = 8     # pointers looked up at most (each 13 steps)

UNIFORM_BASE_SPAN = 4096      # bytes: at most one page boundary inside

def uniform_base_loads(m, shapes):
    """Raw loads at one address for the whole draw or dispatch, any stage: an address that is a function of constant buffer words at constant indices (Ampere's bindless
    constant buffers: the translator decodes the descriptor again at every read) names the same word in every invocation. The entry block loads each such word once and the
    calls take it; everything there comes from uniform values, through NonWritable memory (the table and the loads), so a driver can move it to the draw's preamble
    (Turnip's nir_opt_preamble moves no loop and no load of memory the shader may write: the searches are unrolled, the table is decorated).
    A word reads exactly what the helper reads. The words of one base are cut into groups of at most UNIFORM_BASE_SPAN bytes from the first to past the last, and the table
    is searched for a group's first word (entry A) and its last (entry B). Entries start at page boundaries (the host maps pools by pages of 4 KiB or more), so at most
    one entry starts inside a group after its first word: the search of any of its words answers B from B's start on and A below it, and the word is read when it lies below
    that entry's end, else it is 0. Words of up to four neighbours in one entry are read at once; a chunk that is not wholly inside one is read word by word.
    Not done in a shader with a raw store or atomic, or another helper that writes memory: a read may not move over it. Run before loop_pool_search and
    cache_raw_loads, which then handle the calls that stay. -> {calls, bases (groups), words, chunks} or None: the module is not touched"""
    if not shapes: return None
    m.index()
    ent = m.entry_function(); a, e = m.function_range(ent); body = m.ins[a:e + 1]
    calls = [k for k, x in enumerate(body) if x[0] & 0xffff == OP_FUNCTION_CALL]
    def writes(f):   # a helper that may write memory (a raw store or atomic): a read may not move over it
        fa, fe = m.function_range(f); d = {x[2]: x for x in m.ins[fa:fe + 1] if len(x) > 2 and (x[0] & 0xffff) not in rg_NO_RESULT_OPS}
        return any(op in _RUN_BREAKERS or op == OP_FUNCTION_CALL or op == OP_STORE and _store_class(m, d, x[1]) not in (6, 7, None) for x in m.ins[fa:fe + 1] for op in [x[0] & 0xffff])
    raw = set(raw_helpers(m))
    if any(f not in shapes and (f in raw or writes(f)) for f in {body[k][3] for k in calls}): return None
    calls = [k for k in calls if body[k][3] in shapes]
    if len({(h['table'], h['tptr'], h['ity']) for h in shapes.values()}) != 1: return None
    h = next(iter(shapes.values()))
    defs = {x[2]: (k, x) for k, x in enumerate(body) if len(x) > 2 and (x[0] & 0xffff) not in rg_NO_RESULT_OPS and x[0] & 0xffff != OP_LABEL}
    tab, memo = {}, {}
    def num(*k): return tab.setdefault(k, len(tab))
    def tag(t): i = m.int_type(t); return ('i', i[0]) if i else t
    def key(i):   # the number of a value that is the same in every invocation, else None
        if i in memo: return memo[i]
        r = None
        if i in m.consts: t, w = m.consts[i]; r = num('c', len(w), *w)
        elif i in defs:
            x = defs[i][1]; op = x[0] & 0xffff
            if op in (OP_BITCAST, OP_COPY_OBJECT): r = key(x[3])
            elif op == OP_LOAD:
                q = defs.get(x[3]); q = q and q[1]
                if q and q[0] & 0xffff in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and q[3] in m.vars and m.vars[q[3]][1] in (SC_UNIFORM, SC_PUSH_CONSTANT):
                    ix = [key(j) for j in q[4:]]
                    if None not in ix: r = num('ld', q[3], *ix)
            elif op == OP_IADD or op in _PURE_OPS:
                o = [key(j) for j in x[3:]]
                if None not in o: r = num(op, tag(x[1]), *o)
        memo[i] = r; return r
    def strip(i):
        while i in defs and defs[i][1][0] & 0xffff in (OP_BITCAST, OP_COPY_OBJECT): i = defs[i][1][3]
        return i
    def parts(lo, hi):   # (B, H, c)
        dl, dh = defs.get(strip(lo)), defs.get(strip(hi))
        if dl and dh and dl[1][0] & 0xffff == OP_IADD and dh[1][0] & 0xffff == OP_IADD:
            for b, c in (dl[1][3:5], dl[1][4:2:-1]):
                k = _const32(m, c)
                if k is None or _const32(m, b) is not None: continue
                for hh, s in (dh[1][3:5], dh[1][4:2:-1]):
                    s = defs.get(strip(s)); s = s and s[1]
                    if not s or s[0] & 0xffff != OP_SELECT or _const32(m, s[4]) != 1 or _const32(m, s[5]) != 0: continue
                    lt = defs.get(s[3]); lt = lt and lt[1]
                    if lt and lt[0] & 0xffff == OP_ULESS_THAN and key(lt[3]) == key(lo) and key(lt[4]) in (key(b), key(c)): return b, hh, k
        return lo, hi, 0
    bases = collections.OrderedDict()
    for k in calls:
        x = body[k]
        if key(x[4]) is None or key(x[5]) is None: continue
        b, hh, c = parts(x[4], x[5])
        if c % 4 or c >= 65536: continue
        bases.setdefault((key(b), key(hh)), {'ids': (b, hh), 'calls': []})['calls'].append((c, k))
    bases = [b for b in sorted(bases.values(), key=lambda b: -len(b['calls'])) if len(b['calls']) >= 2][:UNIFORM_RAW_MAX_BASES]
    n = sum(len(b['calls']) for b in bases)
    if n < UNIFORM_RAW_MIN_CALLS: return None
    bty, u32, u64, ity, tptr, table = m.add_type(OP_TYPE_BOOL), m.add_type(OP_TYPE_INT, 32, 0), m.add_type(OP_TYPE_INT, 64, 0), h['ity'], h['tptr'], h['table']
    v2 = m.add_type(OP_TYPE_VECTOR, u32, 2); tword = m.pointee(tptr)[1]
    groups = []
    for b in bases:   # the base's words in groups of UNIFORM_BASE_SPAN bytes at most
        g = None
        for c, k in sorted(b['calls']):
            if g is None or c + 4 - g['calls'][0][0] > UNIFORM_BASE_SPAN: g = {'ids': b['ids'], 'calls': []}; groups.append(g)
            g['calls'].append((c, k))
    bases = groups
    for b in bases:
        b['chunks'], run = [], []
        for c in [*sorted({c for c, _ in b['calls']}), None]:
            if run and (c is None or c != run[-1] + 4 or len(run) == 4): b['chunks'].append(run); run = []
            if c is not None: run.append(c)
    decos, vec, pst = [], {}, {}
    def new_type(op, *w): i = m.new_id(); m._insert_decl([(2 + len(w)) << 16 | op, i, *w]); m.types[i] = [(2 + len(w)) << 16 | op, i, *w]; return i
    for c in sorted({1} | {len(c) for b in bases for c in b['chunks']}):
        vec[c] = u32 if c == 1 else m.add_type(OP_TYPE_VECTOR, u32, c)
        t = new_type(OP_TYPE_STRUCT, vec[c])
        decos += [[3 << 16 | OP_DECORATE, t, 2], [5 << 16 | OP_MEMBER_DECORATE, t, 0, 35, 0], [4 << 16 | OP_MEMBER_DECORATE, t, 0, 24]]   # Block; Offset 0; NonWritable
        pst[c] = (new_type(OP_TYPE_POINTER, SC_PHYSICAL_STORAGE_BUFFER, t), m.add_type(OP_TYPE_POINTER, SC_PHYSICAL_STORAGE_BUFFER, vec[c]))
    U = {v: m.add_const(u32, v) for v in sorted({0, 1} | {c for b in bases for ch in b['chunks'] for c in ch})}
    I = {v: m.add_const(ity, v) for v in sorted({*range(6), GMEM_MAP_ENTRY_WORDS} | {1 << s for s in range(GMEM_MAP_LOG2)})}
    if 24 not in m.decos.get(table, {}): decos.append([3 << 16 | OP_DECORATE, table, 24])   # NonWritable
    out, new = [], {}
    def op_(o, *w): out.append([(len(w) + 1) << 16 | o, *w])
    def val(o, ty, *w): r = m.new_id(); out.append([(len(w) + 3) << 16 | o, ty, r, *w]); return r
    def cast(v, frm, to): return v if frm == to else val(OP_BITCAST, to, v)
    def copy(i):   # the value i computed again here
        if i not in defs: return i
        if i in new: return new[i]
        x = list(defs[i][1]); ps = value_operands(x)
        for p in ps: x[p] = copy(x[p])
        x[2] = new[i] = m.new_id(); out.append(x); return x[2]
    def typed(i): return cast(copy(i), defs[i][1][1] if i in defs else m.consts[i][0], u32)
    def word(idx, w):
        q = val(OP_ACCESS_CHAIN, tptr, table, I[0], val(OP_IADD, ity, val(OP_IMUL, ity, idx, I[GMEM_MAP_ENTRY_WORDS]), I[w]))
        return cast(val(OP_LOAD, tword, q), tword, u32)
    def lt(ahi, alo, bhi, blo, eq=False):
        return val(OP_LOGICAL_OR, bty, val(OP_ULESS_THAN, bty, ahi, bhi),
                   val(OP_LOGICAL_AND, bty, val(OP_IEQUAL, bty, ahi, bhi), val(OP_ULESS_THAN_EQUAL if eq else OP_ULESS_THAN, bty, alo, blo)))
    def plus(lo, hi, c):
        if c == 0: return lo, hi
        l = val(OP_IADD, u32, lo, U[c])
        return l, val(OP_IADD, u32, hi, val(OP_SELECT, u32, val(OP_ULESS_THAN, bty, l, lo), U[1], U[0]))
    def wide(lo, hi): return val(OP_BITCAST, u64, val(OP_COMPOSITE_CONSTRUCT, v2, lo, hi))
    def find(lo, hi):   # the entry the helper's search answers for hi:lo -> its start, end, delta (two words each)
        idx = I[0]
        for s in range(GMEM_MAP_LOG2 - 1, -1, -1):
            c = val(OP_IADD, ity, idx, I[1 << s]); idx = val(OP_SELECT, ity, lt(word(c, 1), word(c, 0), hi, lo, eq=True), c, idx)
        return [word(idx, q) for q in range(6)]
    k0 = next(k for k, x in enumerate(body) if x[0] & 0xffff == OP_LABEL) + 1
    while body[k0][0] & 0xffff == OP_VARIABLE: k0 += 1
    block = body[k0 - 1 - sum(1 for x in body[:k0] if x[0] & 0xffff == OP_VARIABLE)][1]; first_block = block
    got = {}
    for bi, b in enumerate(bases):
        lo, hi = typed(b['ids'][0]), typed(b['ids'][1])
        A = find(*plus(lo, hi, b['chunks'][0][0])); B = find(*plus(lo, hi, b['chunks'][-1][-1]))
        def in_b(a): return lt(B[1], B[0], a[1], a[0], eq=True)
        def pick(q): return [val(OP_SELECT, u32, q, y, x) for x, y in zip(A[2:], B[2:])]   # (end and delta of the word's entry)
        def read(a, en, z):
            p = val(OP_CONVERT_U_TO_PTR, pst[z][0], val(OP_IADD, u64, wide(*a), wide(*en[2:])))
            return val(OP_LOAD, vec[z], val(OP_ACCESS_CHAIN, pst[z][1], p, I[0]), MA_ALIGNED_, 4)
        for ch in b['chunks']:
            z = len(ch); a0 = plus(lo, hi, ch[0]); q0 = in_b(a0); en = pick(q0); an = a0
            if z == 1: ok = lt(a0[1], a0[0], en[1], en[0])
            else:   # the last word in the same entry and below its end
                an = plus(lo, hi, ch[-1])
                ok = val(OP_LOGICAL_AND, bty, val(OP_LOGICAL_AND, bty, lt(an[1], an[0], en[1], en[0]), val(OP_LOGICAL_OR, bty, q0, val(OP_LOGICAL_NOT, bty, in_b(an)))),
                         lt(a0[1], a0[0], an[1], an[0]))
            inside, merge = m.new_id(), m.new_id(); other = m.new_id() if z > 1 else merge
            op_(OP_SELECTION_MERGE, merge, 0); op_(OP_BRANCH_CONDITIONAL, ok, inside, other); op_(OP_LABEL, inside)
            v = read(a0, en, z); op_(OP_BRANCH, merge)
            if z == 1: miss = (U[0], block)
            else:
                op_(OP_LABEL, other); here, ws = other, []
                for c in ch:
                    aw = plus(lo, hi, c); ew = pick(in_b(aw)); t, f = m.new_id(), m.new_id()
                    okw = lt(aw[1], aw[0], ew[1], ew[0])
                    op_(OP_SELECTION_MERGE, f, 0); op_(OP_BRANCH_CONDITIONAL, okw, t, f); op_(OP_LABEL, t)
                    r = read(aw, ew, 1); op_(OP_BRANCH, f); op_(OP_LABEL, f)
                    ws.append(val(OP_PHI, u32, r, t, U[0], here)); here = f
                miss = (val(OP_COMPOSITE_CONSTRUCT, vec[z], *ws), here); op_(OP_BRANCH, merge)
            op_(OP_LABEL, merge)
            r = val(OP_PHI, vec[z], v, inside, *miss); block = merge
            for j, c in enumerate(ch): got[bi, c] = r if z == 1 else val(OP_COMPOSITE_EXTRACT, u32, r, j)
    rep = {}
    for bi, b in enumerate(bases):
        for c, k in b['calls']: x = body[k]; rep[k] = [4 << 16 | (OP_COPY_OBJECT if x[1] == u32 else OP_BITCAST), x[1], x[2], got[bi, c]]
    tail = []
    for k in range(k0, len(body)):
        x = rep.get(k, body[k])
        if x[0] & 0xffff == OP_PHI and block != first_block: x = [x[0], x[1], x[2], *(block if i % 2 and v == first_block else v for i, v in enumerate(x[3:]))]
        tail.append(x)
    a, e = m.function_range(ent)
    m.ins[a:e + 1] = [*body[:k0], *out, *tail]
    k = max(k for k, y in enumerate(m.ins) if y[0] & 0xffff in (OP_DECORATE, OP_MEMBER_DECORATE)) + 1
    m.ins[k:k] = decos
    m.index()
    return {'calls': n, 'bases': len(bases), 'words': len(got), 'chunks': sum(len(b['chunks']) for b in bases)}

GROUP_MIN_CALLS = 3           # fewer reads at one base: cache_raw_loads' form

def _group_entry_fn(m, h, T):
    """group_raw_loads' function: (low, high of a group's first address F) -> {uvec4 physical address of F through entry A, through entry B; uvec4 b, a, e, 0}: the
    helper's search as a loop (the form vka_gmpage.h starts from the page map) answers A for F, B is the entry after it, b its start less F, a and e the ends of A and
    B less F (0 at or below F, 0x7fffffff when 4 GiB or more above)"""
    ins, bty, u32, v2, v4, u64, U = [], T['bool'], T['u32'], T['v2'], T['v4'], T['u64'], T['U']
    ity, tptr, table = h['ity'], h['tptr'], h['table']; tword = m.pointee(tptr)[1]
    first_step, last_entry = 1 << (GMEM_MAP_LOG2 - 1), (1 << GMEM_MAP_LOG2) - 1
    I = {v: m.add_const(ity, v) for v in (0, 1, 2, 3, 4, 5, GMEM_MAP_ENTRY_WORDS, first_step, last_entry)}
    fty = m.add_type(OP_TYPE_FUNCTION_, T['st'], u32, u32)
    def op(o, *w): ins.append([(len(w) + 1) << 16 | o, *w])
    def val(o, ty, *w): r = m.new_id(); ins.append([(len(w) + 3) << 16 | o, ty, r, *w]); return r
    def word(idx, w):
        p = val(OP_ACCESS_CHAIN, tptr, table, I[0], val(OP_IADD, ity, val(OP_IMUL, ity, idx, I[GMEM_MAP_ENTRY_WORDS]), I[w])); v = val(OP_LOAD, tword, p)
        return v if tword == u32 else val(OP_BITCAST, u32, v)
    def lt(ahi, alo, bhi, blo, eq=False):
        return val(OP_LOGICAL_OR, bty, val(OP_ULESS_THAN, bty, ahi, bhi),
                   val(OP_LOGICAL_AND, bty, val(OP_IEQUAL, bty, ahi, bhi), val(OP_ULESS_THAN_EQUAL if eq else OP_ULESS_THAN, bty, alo, blo)))
    fid, lo, hi, E, SH, SB, SC, SM, x0, s0, x1, s1 = (m.new_id() for _ in range(12))
    ins += [[5 << 16 | OP_FUNCTION, T['st'], fid, 0, fty], [3 << 16 | OP_FUNCTION_PARAMETER, u32, lo], [3 << 16 | OP_FUNCTION_PARAMETER, u32, hi]]
    op(OP_LABEL, E); op(OP_BRANCH, SH); op(OP_LABEL, SH)
    ins.append([7 << 16 | OP_PHI, ity, x0, I[0], E, x1, SC]); ins.append([7 << 16 | OP_PHI, ity, s0, I[first_step], E, s1, SC])
    op(OP_LOOP_MERGE, SM, SC, LOOP_DONT_UNROLL); op(OP_BRANCH, SB); op(OP_LABEL, SB)
    nx = val(OP_IADD, ity, x0, s0); take = lt(word(nx, 1), word(nx, 0), hi, lo, eq=True)
    ins.append([6 << 16 | OP_SELECT, ity, x1, take, nx, x0]); ins.append([5 << 16 | OP_SHR_LOGICAL, ity, s1, s0, I[1]])
    more = val(OP_INOT_EQUAL, bty, s1, I[0])
    op(OP_BRANCH, SC); op(OP_LABEL, SC); op(OP_BRANCH_CONDITIONAL, more, SH, SM); op(OP_LABEL, SM)
    has = val(OP_ULESS_THAN, bty, x1, I[last_entry]); nxt = val(OP_SELECT, ity, has, val(OP_IADD, ity, x1, I[1]), x1)
    A = [word(x1, w) for w in (2, 3, 4, 5)]; B = [word(nxt, w) for w in range(6)]
    start = [val(OP_SELECT, u32, has, w, U[0xffffffff]) for w in B[:2]]   # (the last entry has none after it)
    def above(w):   # a table address less F
        l = val(OP_ISUB, u32, w[0], lo); g = val(OP_ISUB, u32, val(OP_ISUB, u32, w[1], hi), val(OP_SELECT, u32, val(OP_ULESS_THAN, bty, w[0], lo), U[1], U[0]))
        far = val(OP_SELECT, u32, val(OP_INOT_EQUAL, bty, g, U[0]), U[0x7fffffff], l)
        return val(OP_SELECT, u32, lt(w[1], w[0], hi, lo, eq=True), U[0], far)
    def phys(d):
        l = val(OP_IADD, u32, lo, d[0]); return l, val(OP_IADD, u32, val(OP_IADD, u32, hi, d[1]), val(OP_SELECT, u32, val(OP_ULESS_THAN, bty, l, lo), U[1], U[0]))
    pa = val(OP_COMPOSITE_CONSTRUCT, v4, *phys(A[2:]), *phys(B[4:])); lim = val(OP_COMPOSITE_CONSTRUCT, v4, above(start), above(A[:2]), above(B[2:4]), U[0])
    op(OP_RETURN_VALUE, val(OP_COMPOSITE_CONSTRUCT, T['st'], pa, lim)); op(OP_FUNCTION_END)
    m.ins += ins
    return fid

class _ReadNumbers(_Numbers):
    """_Numbers with the loads of variables the module never writes (inputs, constant and storage buffers: ro) numbered by the place they read: one number for a
    descriptor read again at every use"""
    def __init__(self, ro): super().__init__(); self.ro, self.root = ro, {}
    def see(self, m, x):
        op = x[0] & 0xffff
        if op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and (x[3] in self.ro or x[3] in self.root): self.root[x[2]] = 1; self.vn[x[2]] = self.num('at', *(self(i) for i in x[3:]))
        elif op == OP_LOAD and (x[3] in self.ro or x[3] in self.root): self.vn[x[2]] = self.num('read', x[1], self(x[3]))
        elif op == OP_COMPOSITE_EXTRACT: self.vn[x[2]] = self.num(op, x[1], self(x[3]), *(('n', i) for i in x[4:]))
        else: super().see(m, x)

def _unwritten(m):
    """The module's input, constant buffer and push constant variables, and its storage buffers when nothing in the module writes memory another variable may reach: two
    storage buffers, or one and a raw address, can be the same bytes, so one write anywhere (a store, a copy, an atomic, a pointer handed to a function or chosen by a
    phi or select, whose use is not followed) leaves none of them out"""
    sc, wrote = {v: c for v, (_, c) in ((v, m.vars[v][:2]) for v in m.vars)}, False
    for x in m.ins:
        op = x[0] & 0xffff
        if op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN, OP_COPY_OBJECT) and x[3] in sc: sc[x[2]] = sc[x[3]]
        elif op == OP_CONVERT_U_TO_PTR: sc[x[2]] = SC_PHYSICAL_STORAGE_BUFFER
        elif op in (OP_STORE, 63, 64): wrote |= sc.get(x[1], SC_STORAGE_BUFFER) not in (SC_FUNCTION, SC_PRIVATE, SC_OUTPUT)
        elif 227 <= op <= 242: wrote |= sc.get(x[1] if op == 228 else x[3], SC_STORAGE_BUFFER) not in (SC_FUNCTION, SC_PRIVATE)
        elif op in (OP_FUNCTION_CALL, OP_PHI, OP_SELECT): wrote |= any(sc.get(i, SC_FUNCTION) not in (SC_FUNCTION, SC_PRIVATE, SC_OUTPUT, 0, 1) for i in x[3:])
    def buffer_block(v): return 3 in m.decos.get(m.pointee(m.vars[v][0])[1] if m.op(m.pointee(m.vars[v][0])[1]) != OP_TYPE_ARRAY else m.types[m.pointee(m.vars[v][0])[1]][2], {})   # (a storage buffer in the Uniform class)
    return {v for v in m.vars if sc[v] in (1, SC_PUSH_CONSTANT) or (sc[v] == SC_UNIFORM and not buffer_block(v)) or (sc[v] in (SC_UNIFORM, SC_STORAGE_BUFFER) and not wrote)}

def group_raw_loads(m, shapes):
    """Raw loads at one base + constants, anywhere in the entry function: the pool table searched once for a group of them, and no search left at a load. cache_raw_loads'
    functions carry a search loop each, which Turnip inlines at every call: Resident Evil Requiem's material pixel shader acee113d1dc7611a has 454 loads at two bases,
    351 loops, 95,000 instructions, and its registers spill. A group is GROUP_MIN_CALLS calls or more whose addresses are one (B, H) of _address_parts plus constants, at
    most UNIFORM_BASE_SPAN bytes from the first word to past the last: at most one entry starts inside it after its first word (uniform_base_loads), so the entry A of
    the first word and the entry after it answer for every word. _group_entry_fn finds both in a block that dominates the calls (the address is computed again there from
    values that reach it; where one does not, the group is the calls the first one dominates). Each load stays where it is, under a branch when its word lies in an entry
    (else it is 0, as the helper's): nothing is read that the helper does not read, and no read moves over a write. Up to four neighbours that follow each other with
    nothing but plain values between them are read at once when they lie in one entry. A call in a loop's header block stays (the header must keep its merge).
    Run after loop_pool_search and before cache_raw_loads, which handles the calls that stay -> {calls, groups, vectors} or None: the module is not touched"""
    if not shapes: return None
    m.index()
    ent = m.entry_function(); a, e = m.function_range(ent); body = m.ins[a:e + 1]
    if len({(h['table'], h['tptr'], h['ity']) for h in shapes.values()}) != 1: return None
    h = next(iter(shapes.values()))
    defs = {x[2]: x for x in body if len(x) > 2 and (x[0] & 0xffff) not in rg_NO_RESULT_OPS and x[0] & 0xffff != OP_LABEL}
    ro = _unwritten(m)
    V, blk_of, pos_of, cur, header, calls, runs, run = _ReadNumbers(ro), {}, {}, None, set(), [], [], []
    for k, x in enumerate(body):
        op = x[0] & 0xffff
        if op == OP_LABEL: cur = x[1]
        elif op == OP_LOOP_MERGE: header.add(cur)
        if op == OP_FUNCTION_CALL and x[3] in shapes and len(x) == 6:
            ad = _address_parts(m, V, defs, x[4], x[5]); c = {'k': k, 'x': x, 'key': ad[:2], 'c': ad[2], 'b': cur}; calls.append(c)
            if run and run[-1]['key'] == c['key'] and c['c'] == run[-1]['c'] + 4 and len(run) < 4: run.append(c)
            else: run = [c]; runs.append(run)
        elif op == OP_LABEL or op in _RUN_BREAKERS or op == OP_FUNCTION_CALL or (op == OP_STORE and _store_class(m, defs, x[1]) not in (SC_FUNCTION, SC_PRIVATE)): run = []
        V.see(m, x)
        if x[0] & 0xffff in (OP_PHI,) or (len(x) > 2 and defs.get(x[2]) is x): blk_of[x[2]] = cur; pos_of[x[2]] = k
    if len(calls) < GMEM_CACHE_MIN_CALLS: return None
    succ, order, _, _ = _cfg(body); preds = {b: [] for b in order}
    for b in order:
        for t in succ[b]:
            if t != 'exit' and b not in preds[t]: preds[t].append(b)
    dom = rg_dominance(order, preds); label_at = {x[1]: k for k, x in enumerate(body) if x[0] & 0xffff == OP_LABEL}
    end_of = {}   # where a block's tail (its merge and branch) begins
    for k, x in enumerate(body):
        op = x[0] & 0xffff
        if op == OP_LABEL: cur = x[1]
        elif cur is not None and op in (OP_SELECTION_MERGE, OP_LOOP_MERGE, OP_BRANCH, OP_BRANCH_CONDITIONAL, OP_SWITCH, OP_RETURN, OP_KILL, 255) and cur not in end_of: end_of[cur] = k
    def reach(i, b, k, seen):   # whether value i can be had at instruction k of block b: there already, or computed again from such values
        if i not in defs: return True
        if (blk_of[i] == b and pos_of[i] < k) or (blk_of[i] != b and dom(blk_of[i], b)): return True
        if i in seen: return seen[i]
        x = defs[i]; op = x[0] & 0xffff; seen[i] = False
        if op in _PURE_OPS or op in (OP_IADD, OP_BITCAST, OP_COPY_OBJECT, OP_COMPOSITE_EXTRACT): seen[i] = all(reach(x[p], b, k, seen) for p in value_operands(x))
        return seen[i]
    def place(cs):   # (block, position) for the search of the calls cs (in program order; the first is the address's), or None
        bs = list(dict.fromkeys(c['b'] for c in cs)); best = None
        for b in order:
            if all(dom(b, t) for t in bs) and (best is None or dom(best, b)): best = b
        if best is None: return None
        k = cs[0]['k'] if best == cs[0]['b'] else end_of.get(best)
        if k is None or any(c['b'] == best and c['k'] < k for c in cs): return None
        seen = {}
        return (best, k) if all(reach(i, best, k, seen) for i in cs[0]['x'][4:6]) else None
    by = collections.OrderedDict()
    for c in calls:
        if c['b'] not in header: by.setdefault(c['key'], []).append(c)
    groups = []
    for cs in by.values():
        cs = sorted(cs, key=lambda c: (c['c'], c['k']))
        while len(cs) >= GROUP_MIN_CALLS:
            c0 = cs[0]['c']; g = [c for c in cs if c['c'] + 4 - c0 <= UNIFORM_BASE_SPAN and (c['c'] - c0) % 4 == 0]; ids = {c['k'] for c in g}; cs = [c for c in cs if c['k'] not in ids]
            g.sort(key=lambda c: c['k'])
            while len(g) >= GROUP_MIN_CALLS:
                at, mine = place(g), g
                if at is None:   # at the first call, for those it dominates
                    f = g[0]; mine = [c for c in g if c['b'] == f['b'] or dom(f['b'], c['b'])]; at = (f['b'], f['k'])
                ks = {c['k'] for c in mine}; g = [c for c in g if c['k'] not in ks]
                if len(mine) >= GROUP_MIN_CALLS: groups.append({'at': at, 'calls': mine, 'c0': min(c['c'] for c in mine)})
    if not groups: return None
    bty, u32, u64 = m.add_type(OP_TYPE_BOOL), m.add_type(OP_TYPE_INT, 32, 0), m.add_type(OP_TYPE_INT, 64, 0)
    T = {'bool': bty, 'u32': u32, 'u64': u64, 'v2': m.add_type(OP_TYPE_VECTOR, u32, 2), 'v4': m.add_type(OP_TYPE_VECTOR, u32, 4)}
    T['st'] = m.new_id(); y = [4 << 16 | OP_TYPE_STRUCT, T['st'], T['v4'], T['v4']]; m._insert_decl(y); m.types[T['st']] = y
    U = T['U'] = {v: m.add_const(u32, v) for v in sorted({0, 1, 0x7fffffff, 0xffffffff} | {c['c'] - g['c0'] for g in groups for c in g['calls']} | {g['calls'][0]['c'] - g['c0'] for g in groups})}
    U64 = {}
    for v in sorted({c['c'] - g['c0'] for g in groups for c in g['calls']} - {0}):
        U64[v] = next((i for i, (t, w) in m.consts.items() if t == u64 and w == [v, 0]), None)
        if U64[v] is None: U64[v] = m.new_id(); m._insert_decl([5 << 16 | OP_CONSTANT, u64, U64[v], v, 0]); m.consts[U64[v]] = (u64, [v, 0])
    group_of, before = {}, {}
    for g in groups:
        before.setdefault(g['at'][1], []).append(g)
        for c in g['calls']: group_of[c['k']] = g
    vecs, chunk_at, inner = {}, {}, set()
    for r in runs:   # runs wholly in one group
        r = [c for c in r if group_of.get(c['k']) is group_of.get(r[0]['k'])] if r[0]['k'] in group_of else []
        if len(r) > 1 and [c['c'] for c in r] == list(range(r[0]['c'], r[0]['c'] + 4 * len(r), 4)): chunk_at[r[0]['k']] = r; inner |= {c['k'] for c in r[1:]}
    pv = {n: (t, m.add_type(OP_TYPE_POINTER, SC_PHYSICAL_STORAGE_BUFFER, t)) for n in sorted({1} | {len(r) for r in chunk_at.values()}) for t in [u32 if n == 1 else m.add_type(OP_TYPE_VECTOR, u32, n)]}
    fid = _group_entry_fn(m, h, T)
    out, last, cur = [], {}, None   # last: a block's label -> the label of the block its tail is in now
    def op_(o, *w): out.append([(len(w) + 1) << 16 | o, *w])
    def val(o, ty, *w): r = m.new_id(); out.append([(len(w) + 3) << 16 | o, ty, r, *w]); return r
    def start(l): op_(OP_LABEL, l); last[cur] = l
    def search(g):
        new, (b, k) = {}, g['at']
        def copy(i):
            if i not in defs or (blk_of[i] == b and pos_of[i] < k) or (blk_of[i] != b and dom(blk_of[i], b)): return i
            if i not in new:
                x = list(defs[i])
                for p in value_operands(x): x[p] = copy(x[p])
                x[2] = new[i] = m.new_id(); out.append(x)
            return new[i]
        c = g['calls'][0]; lo, hi = (val(OP_BITCAST, u32, copy(i)) if (defs[i][1] if i in defs else m.consts[i][0]) != u32 else copy(i) for i in c['x'][4:6]); d = c['c'] - g['c0']
        if d: lo, hi = val(OP_ISUB, u32, lo, U[d]), val(OP_ISUB, u32, hi, val(OP_SELECT, u32, val(OP_ULESS_THAN, bty, lo, U[d]), U[1], U[0]))
        r = val(OP_FUNCTION_CALL, T['st'], fid, lo, hi)
        g['p'] = [val(OP_COMPOSITE_EXTRACT, u32, r, 0, j) for j in range(4)]; g['l'] = [val(OP_COMPOSITE_EXTRACT, u32, r, 1, j) for j in range(3)]
    def read(g, d, inb, n):
        p = [val(OP_SELECT, u32, inb, g['p'][2 + j], g['p'][j]) for j in (0, 1)]; q = val(OP_BITCAST, u64, val(OP_COMPOSITE_CONSTRUCT, T['v2'], *p))
        return val(OP_LOAD, pv[n][0], val(OP_CONVERT_U_TO_PTR, pv[n][1], val(OP_IADD, u64, q, U64[d]) if d else q), MA_ALIGNED_, 4)
    def one(g, d):   # the word d bytes after the group's first
        frm = last[cur]; inb = val(OP_ULESS_THAN_EQUAL, bty, g['l'][0], U[d]); ok = val(OP_ULESS_THAN, bty, U[d], val(OP_SELECT, u32, inb, g['l'][2], g['l'][1]))
        t, f = m.new_id(), m.new_id(); op_(OP_SELECTION_MERGE, f, 0); op_(OP_BRANCH_CONDITIONAL, ok, t, f); start(t); v = read(g, d, inb, 1); op_(OP_BRANCH, f); start(f)
        return val(OP_PHI, u32, v, t, U[0], frm)
    def give(c, v): x = c['x']; out.append([4 << 16 | (OP_COPY_OBJECT if x[1] == u32 else OP_BITCAST), x[1], x[2], v])
    for k, x in enumerate(body):
        for g in before.get(k, ()): search(g)
        if x[0] & 0xffff == OP_LABEL: cur = x[1]; last[cur] = cur
        if k in inner: continue
        g = group_of.get(k)
        if g is None: out.append(x); continue
        if k not in chunk_at: c = next(c for c in g['calls'] if c['k'] == k); give(c, one(g, c['c'] - g['c0'])); continue
        r = chunk_at[k]; n, d, e_ = len(r), r[0]['c'] - g['c0'], r[-1]['c'] - g['c0']
        inb = val(OP_ULESS_THAN_EQUAL, bty, g['l'][0], U[d]); below = val(OP_ULESS_THAN, bty, U[e_], val(OP_SELECT, u32, inb, g['l'][2], g['l'][1]))
        ok = val(OP_LOGICAL_AND, bty, below, val(OP_LOGICAL_OR, bty, inb, val(OP_ULESS_THAN, bty, U[e_], g['l'][0])))
        t, f, z = m.new_id(), m.new_id(), m.new_id(); op_(OP_SELECTION_MERGE, z, 0); op_(OP_BRANCH_CONDITIONAL, ok, t, f)
        start(t); v = read(g, d, inb, n); op_(OP_BRANCH, z); start(f)
        ws = [one(g, c['c'] - g['c0']) for c in r]; w = val(OP_COMPOSITE_CONSTRUCT, pv[n][0], *ws); frm = last[cur]; op_(OP_BRANCH, z); start(z)
        v = val(OP_PHI, pv[n][0], v, t, w, frm)
        for j, c in enumerate(r): give(c, val(OP_COMPOSITE_EXTRACT, u32, v, j))
    old = {id(x) for x in body}
    out = [[*x[:3], *(last.get(v, v) if i % 2 else v for i, v in enumerate(x[3:]))] if x[0] & 0xffff == OP_PHI and id(x) in old else x for x in out]
    a, e = m.function_range(ent); m.ins[a:e + 1] = out
    if 24 not in m.decos.get(h['table'], {}):   # NonWritable
        k = max(k for k, y in enumerate(m.ins) if y[0] & 0xffff in (OP_DECORATE, OP_MEMBER_DECORATE)) + 1; m.ins[k:k] = [[3 << 16 | OP_DECORATE, h['table'], 24]]
    m.index()
    return {'calls': len(group_of), 'groups': len(groups), 'vectors': len(chunk_at)}


def group_raw_global(m, tables):
    """uniform_base_loads and group_raw_loads on the calls of the 32-bit raw load helpers of the pool tables -> their counts, {} when the module is left as it is"""
    if not tables: return {}
    ent = m.entry_function()
    shapes = {x[2]: h for x in list(m.ins) if x[0] & 0xffff == OP_FUNCTION and x[2] != ent for h in [_raw_load_helper(m, x[2], tables)] if h}
    if not shapes: return {}
    r = {'uniform': uniform_base_loads(m, shapes), 'grouped': group_raw_loads(m, shapes)}
    return {k: v for k, v in r.items() if v}
