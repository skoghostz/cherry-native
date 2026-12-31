// Capture the output bits at a vertex return or just before a geometry emit,
// while the invocations still have their own output variables.
#include "vka_tf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// An NVN2 control section's capture table, [+0xc4, +0xc8) within the section: a u32 1, then for the +0x54 buffers their strides (u16), streams and entry counts, then per
// buffer its entries' attributes, first components and component counts. +0xa7 set: each entry is one component, attribute 0x20 + 4 x location + component (Xenoblade
// Chronicles: Definitive Edition's d17f276da81a0425 drew nothing without it; the layout after nxnative's dmsh_ampere.py transform_feedback, MIT). An output must start at x
static int nvn2_layout(const uint8_t *c, size_t n, vka_tf_layout *l) {
    if (n < 0xcc) return 0;
    uint32_t a, e, one; memcpy(&a, c + 0xc4, 4); memcpy(&e, c + 0xc8, 4);
    if (!a || a == e) return 0;
    unsigned bufs = c[0x54], raw = c[0xa7];
    if (a < 0xcc || e > n || a + 4 + 4 * bufs > e || bufs < 1 || bufs > 4) return 0;
    memcpy(&one, c + a, 4); if (one != 1) return 0;
    const uint8_t *streams = c + a + 4 + 2 * bufs, *counts = streams + bufs, *t = counts + bufs;
    int active = 0;
    for (unsigned b = 0; b < bufs; b++) {
        uint16_t stride; memcpy(&stride, c + a + 4 + 2 * b, 2);
        unsigned cnt = counts[b], words = 0, no = 0;
        if (streams[b] || !cnt || cnt > 128 || t + 3 * cnt > c + e) return 0;
        const uint8_t *at = t, *from = t + cnt, *wide = from + cnt; t = wide + cnt;
        for (unsigned i = 0; i < cnt; i++) {
            if (!raw) {
                if (at[i] < 0x20 || at[i] >= 0x40 || from[i] || wide[i] < 1 || wide[i] > 4) return 0;
                l->location[b][no] = at[i] - 0x20; l->components[b][no++] = wide[i]; words += wide[i];
                continue;
            }
            if (at[i] < 0x20 || at[i] >= 0xa0 || from[i] || wide[i] != 1) return 0;
            unsigned loc = (at[i] - 0x20u) >> 2, k = at[i] & 3; words++;
            if (k && no && l->location[b][no - 1] == loc && l->components[b][no - 1] == k) { l->components[b][no - 1]++; continue; }   // the next component of the same output
            if (k) return 0;
            l->location[b][no] = (uint8_t)loc; l->components[b][no++] = 1;
        }
        if (4 * words != stride) return 0;
        l->stride[b] = stride; l->count[b] = (uint8_t)no; active++;
    }
    return active;
}
int vka_tf_layout_read(const uint8_t *ctl, size_t size, vka_tf_layout *l) {
    memset(l, 0, sizeof *l);
    if (ctl && size >= 0xcc) {
        uint32_t h[2]; memcpy(h, ctl, sizeof h);
        if (h[0] == 0x98761234 && h[1] == 0xc9) { int r = nvn2_layout(ctl, size, l); if (!r) memset(l, 0, sizeof *l); return r; }
    }
    if (!ctl || size < 0x6ec) return 0;
    uint32_t header[2];
    memcpy(header, ctl, sizeof header);
    if (header[0] != 0x98761234 || header[1] != 1) return 0;
    memcpy(l->stride, ctl + 0x6dc, sizeof l->stride);
    int active = 0;
    for (int b = 0; b < 4; b++) {
        if (!l->stride[b]) continue;
        unsigned count = ctl[0x6e8 + b], words = 0;
        if (!count || count > 128) return 0;
        l->count[b] = count;
        for (unsigned i = 0; i < count; i++) {
            unsigned loc = ctl[0xdc + b * 128 + i], n = ctl[0x4dc + b * 128 + i];
            if (loc < 0x20 || loc >= 0x40 || n < 1 || n > 4) return 0;
            l->location[b][i] = loc - 0x20;
            l->components[b][i] = n;
            words += n;
        }
        if (4 * words != l->stride[b]) return 0;
        active++;
    }
    return active;
}

enum {
    MemoryModel=14, EntryPoint=15, TypeVoid=19, TypeBool=20, TypeInt=21, TypeFloat=22, TypeVector=23,
    TypeRuntimeArray=29, TypeStruct=30, TypePointer=32, TypeFunction=33, Constant=43,
    ExecutionMode=16, Capability=17, FunctionParameter=55, Store=62, CopyMemory=63, CopyMemorySized=64, InBoundsAccessChain=66,
    DecorationGroup=73, GroupMemberDecorate=75, ImageWrite=99, EmitVertex=218, EndPrimitive=219, EmitStreamVertex=220, EndStreamPrimitive=221,
    AtomicLoad=227, AtomicCompareExchange=230, AtomicXor=242, AtomicFlagTestAndSet=318, AtomicFlagClear=319, ExecutionModeId=331,
    Function=54, FunctionEnd=56, FunctionCall=57, Variable=59, Load=61,
    AccessChain=65, Decorate=71, MemberDecorate=72, Extract=81, Bitcast=124,
    IAdd=128, ISub=130, IMul=132, UDiv=134, UMod=137, LogicalAnd=167, Select=169,
    IEqual=170, ULess=176, AtomicStore=228, SelectionMerge=247, Label=248, Branch=249, BranchConditional=250, Return=253
};
enum { Input=1, Uniform=2, Output=3, Private=6, FunctionStorage=7, StorageBuffer=12, BuiltIn=11, Stream=29, Location=30 };
enum { Invocations=0, Xfb=11, InputPoints=19, InputLines=20, Triangles=22, OutputVertices=26, OutputPoints=27, OutputTriangleStrip=29 };
enum { PrimitiveId=7, Layer=9, ViewportIndex=10, GeometryStreams=54 };
typedef struct { uint32_t *data; size_t n, cap; int failed; } words;
static void append(words *v, const uint32_t *p, size_t n) {
    if (v->failed || !n) return;
    if (v->n + n > v->cap) {
        size_t cap = (v->n + n) * 2;
        uint32_t *next = realloc(v->data, cap * sizeof *next);
        if (!next) { v->failed = 1; return; }
        v->data = next; v->cap = cap;
    }
    memcpy(v->data + v->n, p, n * sizeof *p); v->n += n;
}
#define EMIT(v, op, ...) do { uint32_t a_[] = {0, ##__VA_ARGS__}; \
    a_[0] = ((sizeof a_ / sizeof *a_) << 16) | (op); append(v, a_, sizeof a_ / sizeof *a_); } while (0)

typedef struct {
    words globals, code;
    uint32_t next, u32, boolean, word_ptr, job, constants[513];
} builder;
static uint32_t constant(builder *b, uint32_t n) {
    if (n >= sizeof b->constants / sizeof b->constants[0]) {
        uint32_t id = b->next++;
        EMIT(&b->globals, Constant, b->u32, id, n);
        return id;
    }
    uint32_t *id = &b->constants[n];
    if (!*id) { *id = b->next++; EMIT(&b->globals, Constant, b->u32, *id, n); }
    return *id;
}
static uint32_t binary(builder *b, int op, uint32_t a, uint32_t c) {
    uint32_t id = b->next++;
    EMIT(&b->code, op, op == ULess || op == IEqual || op == LogicalAnd ? b->boolean : b->u32, id, a, c);
    return id;
}
static uint32_t minimum(builder *b, uint32_t a, uint32_t c) {
    uint32_t cmp = binary(b, ULess, a, c), id = b->next++;
    EMIT(&b->code, Select, b->u32, id, cmp, a, c);
    return id;
}
static uint32_t address(builder *b, uint32_t buffer, uint32_t index) {
    uint32_t id = b->next++;
    EMIT(&b->code, AccessChain, b->word_ptr, id, buffer, constant(b, 0), index);
    return id;
}
static uint32_t read_word(builder *b, unsigned index) {
    uint32_t ptr = address(b, b->job, constant(b, index)), id = b->next++;
    EMIT(&b->code, Load, b->u32, id, ptr);
    return id;
}
static uint32_t begin_if(builder *b, uint32_t cond) {
    uint32_t body = b->next++, end = b->next++;
    EMIT(&b->code, SelectionMerge, end, 0);
    EMIT(&b->code, BranchConditional, cond, body, end);
    EMIT(&b->code, Label, body);
    return end;
}
static void end_if(builder *b, uint32_t end) {
    EMIT(&b->code, Branch, end); EMIT(&b->code, Label, end);
}
typedef struct { size_t def; uint32_t location, builtin, pointer_type; int component, in_entry; } symbol;
typedef struct { uint32_t var, type, scalar, width; } interface;
// The translator writes its outputs through variables and access chains. A store
// whose pointer we cannot trace to invocation-local or output storage cannot be
// replayed safely on a device that executes a geometry invocation several times.
static const char *geometry_instruction(const uint32_t *w, const uint32_t *x, unsigned n,
                                        symbol *sym, uint32_t bound, vka_tf_geometry *g) {
    unsigned op = x[0] & 0xffff;
    if (op == ExecutionMode) {
        if (n < 3) return "short execution mode";
        unsigned mode = x[2];
        if (mode == Invocations && (n != 4 || x[3] != 1)) return "multiple geometry invocations";
        if (mode == InputPoints || mode == InputLines || mode == Triangles) g->input = mode == InputPoints ? 1 : mode == InputLines ? 2 : 3;
        if (mode >= OutputPoints && mode <= OutputTriangleStrip) g->primitive = mode - OutputPoints + 1;
        if (mode == OutputVertices && n == 4) g->max_vertices = x[3];
        if (mode == Xfb) return "native transform feedback execution mode";
    }
    if ((op >= DecorationGroup && op <= GroupMemberDecorate) || op == ExecutionModeId) return "grouped decorations or indirect execution modes";
    if (op == Decorate || op == MemberDecorate) {
        unsigned i = op == Decorate ? 2 : 3;
        if (n > i + 1) {
            unsigned d = x[i], v = x[i+1];
            if (d == Stream && v) return "nonzero output stream";
            if (d == BuiltIn && (v == Layer || v == ViewportIndex || v == 5253 || v == 5258 || v == 5262 || v == 5279))
                return "layer or viewport routing";
            if (op == MemberDecorate && d == BuiltIn && v == PrimitiveId) return "PrimitiveId in an interface block";
        }
    }
    if (op == Constant && n == 4 && x[2] < bound) sym[x[2]].def = x - w;
    if (op == EmitStreamVertex || op == EndStreamPrimitive) {
        if (n != 2 || x[1] >= bound) return "unreadable geometry stream";
        const uint32_t *c = w + sym[x[1]].def;
        if (c[0] != (4u << 16 | Constant) || c[3]) return "geometry stream other than constant zero";
    }
    if ((op == Variable || op == AccessChain || op == InBoundsAccessChain || op == FunctionParameter) && n >= 3 && x[2] < bound)
        sym[x[2]].pointer_type = x[1];
    if (op == Store || op == CopyMemory || op == CopyMemorySized) {
        if (n < 3 || x[1] >= bound || sym[x[1]].pointer_type >= bound) return "unreadable store";
        const uint32_t *t = w + sym[sym[x[1]].pointer_type].def;
        if (t[0] != (4u << 16 | TypePointer) || (t[2] != Output && t[2] != Private && t[2] != FunctionStorage))
            return "geometry shader writes memory";
    }
    if (op == ImageWrite || (op >= AtomicLoad && op <= AtomicXor) || op == AtomicFlagTestAndSet || op == AtomicFlagClear || op == 5614 || op == 5615 || op == 6035)
        return "geometry shader uses image writes or atomics";
    return NULL;
}
static uint32_t load_uint(builder *b, uint32_t var) {
    uint32_t id = b->next++;
    EMIT(&b->code, Load, b->u32, id, var);
    return id;
}
static uint32_t load_index(builder *b, const interface *in) {
    uint32_t id = b->next++;
    EMIT(&b->code, Load, in->type, id, in->var);
    if (in->type == b->u32) return id;
    uint32_t u = b->next++;
    EMIT(&b->code, Bitcast, b->u32, u, id);
    return u;
}
#define FAIL(...) do { snprintf(err, err_size, __VA_ARGS__); goto done; } while (0)
static uint32_t *rewrite(const uint32_t *w, size_t nw, const vka_tf_layout *l, vka_tf_geometry *gs,
                     size_t *out_words, char *err, size_t err_size) {
    builder b = {0}; words annotations = {0}, out = {0};
    symbol *sym = NULL; uint32_t *result = NULL;
    size_t ep = 0, types = 0, funcs = 0;
    uint32_t entry = 0, tvoid = 0, fn_void = 0, input_ptr = 0, tint = 0;
    uint32_t priv_ptr = 0;
    unsigned scope = 1;  // Device with GLSL450; QueueFamily with the Vulkan memory model
    interface src[32] = {0}, builtin[2] = {0};
    if (nw < 5 || w[0] != 0x07230203 || !w[3] || w[3] > (1u << 22)) FAIL("invalid SPIR-V header");
    uint32_t bound = b.next = w[3];
    if (!(sym = calloc(bound, sizeof *sym))) FAIL("out of memory");
    for (size_t i = 5; i < nw;) {
        const uint32_t *x = w + i; unsigned op = x[0] & 0xffff, n = x[0] >> 16;
        if (!n || n > nw - i) FAIL("truncated SPIR-V instruction");
        if (gs) {
            const char *why = geometry_instruction(w, x, n, sym, bound, gs);
            if (why) FAIL("%s", why);
        }
        if (op == MemoryModel && n == 3 && x[2] == 3) scope = 5;
        else if (op == EntryPoint) {
            if (ep || n < 4 || x[1] != (gs ? 3u : 0u)) FAIL("unexpected shader entry point");
            ep = i; entry = x[2];
            const char *name = (const char *)(x + 3), *end = memchr(name, 0, (n - 3) * sizeof *x);
            if (!end) FAIL("unterminated entry point name");
            for (unsigned j = 4 + (unsigned)(end - name) / 4; j < n; j++) {
                if (x[j] >= bound) FAIL("invalid entry point interface ID");
                sym[x[j]].in_entry = 1;
            }
        } else if (op == Decorate && n >= 4 && x[1] < bound) {
            if (x[2] == Location && x[3] < 32) sym[x[1]].location = 1 + x[3];
            if (x[2] == BuiltIn) sym[x[1]].builtin = x[3];
            if (x[2] == 31 && x[3]) sym[x[1]].component = 1;
        } else if (op == MemberDecorate && n >= 5 && (x[3] == Location || (x[3] == BuiltIn && (x[4] == 42 || x[4] == 43)))) {
            FAIL("interface block with vertex indices or member locations");
        } else if (op >= TypeVoid && op <= 39 && n >= 2 && x[1] < bound) {
            if (!types) types = i;
            sym[x[1]].def = i;
            if (op == TypeVoid) tvoid = x[1];
            if (op == TypeBool) b.boolean = x[1];
            if (op == TypeInt && n == 4 && x[2] == 32) { if (x[3]) tint = x[1]; else b.u32 = x[1]; }
            if (op == TypeFunction && n == 3 && x[2] == tvoid) fn_void = x[1];
            if (op == TypePointer && n == 4 && x[2] == Private && x[3] == b.u32) priv_ptr = x[1];
            if (op == TypePointer && n == 4 && x[2] == Input && x[3] == tint) input_ptr = x[1];
        } else if (op == Variable && !funcs && n >= 4 && x[1] < bound && x[2] < bound) {
            symbol *s = &sym[x[2]]; interface *v = NULL;
            if (x[3] == Output && s->location) v = &src[s->location - 1];
            if (gs && x[3] == Input && s->builtin == PrimitiveId) v = &builtin[0];
            if (!gs && x[3] == Input && (s->builtin == 42 || s->builtin == 43)) v = &builtin[s->builtin - 42];
            if (v) {
                if (v->var || s->component) FAIL("component-packed shader interface");
                const uint32_t *ptr = w + sym[x[1]].def;
                if ((*ptr & 0xffff) != TypePointer || *ptr >> 16 != 4 || ptr[3] >= bound) FAIL("invalid interface pointer");
                v->var = x[2]; v->type = ptr[3]; v->scalar = v->type; v->width = 1;
                const uint32_t *t = w + sym[v->type].def;
                if ((*t & 0xffff) == TypeVector && *t >> 16 == 4) { v->scalar = t[2]; v->width = t[3]; }
                if (v->scalar >= bound) FAIL("invalid interface scalar");
                t = w + sym[v->scalar].def;
                if (((*t & 0xffff) != TypeFloat && (*t & 0xffff) != TypeInt) || *t >> 16 < 3 || t[2] != 32 || v->width > 4)
                    FAIL("only 32-bit scalar and vector outputs can be captured");
            }
        } else if (op == Function && !funcs) funcs = i;
        i += n;
    }
    if (!ep || !types || !funcs || !fn_void) FAIL("missing shader function");
    if (gs && (!gs->input || !gs->primitive || !gs->max_vertices)) FAIL("unsupported geometry input or output modes");
    if (gs && builtin[0].var && (builtin[0].width != 1 || (builtin[0].type != tint && builtin[0].type != b.u32)))
        FAIL("invalid PrimitiveId input");
    if (!b.u32) { b.u32 = b.next++; EMIT(&b.globals, TypeInt, b.u32, 32, 0); }
    if (!b.boolean) { b.boolean = b.next++; EMIT(&b.globals, TypeBool, b.boolean); }
    uint32_t iface[2 + 32 + 5 + 2], ni = 0;  // indices, captured outputs, storage buffers
    for (int i = 0; i < (gs ? 1 : 2); i++) {
        if (!builtin[i].var) {
            if (!tint) { tint = b.next++; EMIT(&b.globals, TypeInt, tint, 32, 1); }
            if (!input_ptr) { input_ptr = b.next++; EMIT(&b.globals, TypePointer, input_ptr, Input, tint); }
            builtin[i] = (interface){b.next++, tint, tint, 1};
            EMIT(&b.globals, Variable, input_ptr, builtin[i].var, Input);
            EMIT(&annotations, Decorate, builtin[i].var, BuiltIn, gs ? PrimitiveId : 42u + i);
        }
        if (builtin[i].var >= bound || !sym[builtin[i].var].in_entry) iface[ni++] = builtin[i].var;
    }
    unsigned storage = w[1] >= 0x10300 ? StorageBuffer : Uniform;
    uint32_t array = b.next++, block = b.next++, block_ptr = b.next++;
    EMIT(&b.globals, TypeRuntimeArray, array, b.u32);
    EMIT(&b.globals, TypeStruct, block, array);
    EMIT(&annotations, Decorate, array, 6, 4);       // ArrayStride
    EMIT(&annotations, Decorate, block, storage == Uniform ? 3 : 2); // BufferBlock / Block
    EMIT(&annotations, MemberDecorate, block, 0, 35, 0); // Offset
    EMIT(&b.globals, TypePointer, block_ptr, storage, block);
    b.word_ptr = b.next++;
    EMIT(&b.globals, TypePointer, b.word_ptr, storage, b.u32);
    uint32_t buffer[5] = {0};
    for (unsigned i = 0; i < 5; i++) if (!i || (!gs && l->stride[i - 1])) {
        buffer[i] = b.next++;
        EMIT(&b.globals, Variable, block_ptr, buffer[i], storage);
        EMIT(&annotations, Decorate, buffer[i], 34, 0); // DescriptorSet
        EMIT(&annotations, Decorate, buffer[i], 33, TF_JOB_BINDING + i);
        if (w[1] >= 0x10400) iface[ni++] = buffer[i];
    }
    b.job = buffer[0];
    uint32_t capture = b.next++;
    EMIT(&b.code, Function, tvoid, capture, 0, fn_void);
    EMIT(&b.code, Label, b.next++);
    uint32_t index[2] = {0}, linear, end, limit = 0, offset[4] = {0}, per, primitive;
    uint32_t emitted = 0, strip = 0, finish = 0, claim = 0;
    if (gs) {
        // Private counts belong to one execution, including its helper functions.
        // Only the execution that claimed the input starts its emit count at zero.
        uint32_t zero = constant(&b, 0);
        if (!priv_ptr) { priv_ptr = b.next++; EMIT(&b.globals, TypePointer, priv_ptr, Private, b.u32); }
        emitted = b.next++; strip = b.next++;
        EMIT(&b.globals, Variable, priv_ptr, emitted, Private, constant(&b, UINT32_MAX));
        EMIT(&b.globals, Variable, priv_ptr, strip, Private, zero);
        if (w[1] >= 0x10400) { iface[ni++] = emitted; iface[ni++] = strip; }
        uint32_t pid = load_index(&b, &builtin[0]), inputs = read_word(&b, TF_FIRST);
        uint32_t n = load_uint(&b, emitted), ordinal = load_uint(&b, strip);
        uint32_t max = constant(&b, gs->max_vertices);
        end = begin_if(&b, binary(&b, ULess, n, max));
        linear = binary(&b, IAdd, binary(&b, IMul, pid, max), n);
        uint32_t tag = binary(&b, IAdd, binary(&b, IAdd, constant(&b, TF_JOB_WORDS), inputs), linear);
        EMIT(&b.code, Store, address(&b, b.job, tag), ordinal);
        EMIT(&b.code, Store, emitted, binary(&b, IAdd, n, constant(&b, 1)));
        EMIT(&b.code, Store, strip, binary(&b, IAdd, ordinal, constant(&b, 1)));
    } else {
        for (int i = 0; i < 2; i++) {
            uint32_t id = load_index(&b, &builtin[i]);
            index[i] = binary(&b, ISub, id, read_word(&b, i ? TF_BASE_INSTANCE : TF_FIRST));
        }
        per = read_word(&b, TF_PER_INSTANCE);
        primitive = read_word(&b, TF_PRIMITIVE);
        linear = binary(&b, IAdd, binary(&b, IMul, index[1], per), index[0]);
        limit = read_word(&b, TF_REQUESTED);
        for (unsigned i = 0; i < 4; i++) if (l->stride[i]) {
            offset[i] = read_word(&b, i);
            uint32_t cap = read_word(&b, TF_CAPACITY + i);
            uint32_t bytes = binary(&b, ISub, cap, minimum(&b, cap, offset[i]));
            limit = minimum(&b, limit, binary(&b, UDiv, bytes, constant(&b, l->stride[i])));
        }
        limit = binary(&b, ISub, limit, binary(&b, UMod, limit, primitive));
        uint32_t valid = binary(&b, LogicalAnd, binary(&b, ULess, index[0], per), binary(&b, ULess, linear, limit));
        end = begin_if(&b, valid);
    }
    // The vertex path can have duplicate writers. The geometry path has
    // elected a single writer for all records belonging to this primitive.
    uint32_t store_scope = constant(&b, scope), relaxed = constant(&b, 0);
    for (unsigned i = 0; i < 4; i++) if (l->stride[i]) {
        uint32_t base = read_word(&b, TF_PREFIX + i);
        if (!gs) base = binary(&b, IAdd, base, binary(&b, UDiv, offset[i], constant(&b, 4)));
        base = binary(&b, IAdd, base, binary(&b, IMul, linear, constant(&b, l->stride[i] / 4)));
        unsigned word = 0;
        for (unsigned j = 0; j < l->count[i]; j++) {
            const interface *s = &src[l->location[i][j]];
            if (gs && (!s->var || s->width < l->components[i][j])) FAIL("unreadable feedback output at location %u", l->location[i][j]);
            uint32_t val = b.next++;
            if (s->var) {
                if (!sym[s->var].in_entry) { iface[ni++] = s->var; sym[s->var].in_entry = 1; }
                EMIT(&b.code, Load, s->type, val, s->var);
            }
            for (unsigned c = 0; c < l->components[i][j]; c++, word++) {
                uint32_t u = val;
                if (c >= s->width) {
                    u = constant(&b, c == 3 ? 0x3f800000 : 0);
                } else {
                    if (s->width > 1) { u = b.next++; EMIT(&b.code, Extract, s->scalar, u, val, c); }
                    if (s->scalar != b.u32) { uint32_t bits = b.next++; EMIT(&b.code, Bitcast, b.u32, bits, u); u = bits; }
                }
                uint32_t dst = address(&b, gs ? b.job : buffer[i + 1], binary(&b, IAdd, base, constant(&b, word)));
                if (gs) { EMIT(&b.code, Store, dst, u); }
                else { EMIT(&b.code, AtomicStore, dst, store_scope, relaxed, u); }
            }
        }
    }
    end_if(&b, end);
    if (gs) {
        EMIT(&b.code, Return); EMIT(&b.code, FunctionEnd);
        // A tiled device can run the whole invocation several times. Elect one
        // writer even when two executions disagree at a floating-point cull
        // boundary. The winner supplies every word and the count. Later runs
        // still emit for the driver and cannot overwrite a finished count.
        claim = b.next++;
        EMIT(&b.code, Function, tvoid, claim, 0, fn_void);
        EMIT(&b.code, Label, b.next++);
        uint32_t pid = load_index(&b, &builtin[0]);
        end = begin_if(&b, binary(&b, ULess, pid, read_word(&b, TF_FIRST)));
        uint32_t ptr = address(&b, b.job, binary(&b, IAdd, constant(&b, TF_JOB_WORDS), pid));
        uint32_t old = b.next++;
        EMIT(&b.code, AtomicCompareExchange, b.u32, old, ptr, store_scope, relaxed, relaxed, constant(&b, 1), relaxed);
        uint32_t init = b.next++;
        EMIT(&b.code, Select, b.u32, init, binary(&b, IEqual, old, relaxed), relaxed, constant(&b, UINT32_MAX));
        EMIT(&b.code, Store, emitted, init);
        end_if(&b, end);
        EMIT(&b.code, Return); EMIT(&b.code, FunctionEnd);
        finish = b.next++;
        EMIT(&b.code, Function, tvoid, finish, 0, fn_void);
        EMIT(&b.code, Label, b.next++);
        uint32_t n = load_uint(&b, emitted);
        end = begin_if(&b, binary(&b, ULess, n, constant(&b, UINT32_MAX)));
        pid = load_index(&b, &builtin[0]);
        ptr = address(&b, b.job, binary(&b, IAdd, constant(&b, TF_JOB_WORDS), pid));
        EMIT(&b.code, AtomicStore, ptr, store_scope, relaxed, binary(&b, IAdd, n, constant(&b, 1)));
        end_if(&b, end);
    } else {
        // Every invocation read the immutable snapshot. Only vertex zero advances the
        // live state. A GPU render condition that suppresses the draw advances nothing.
        uint32_t first_vertex = binary(&b, IEqual, index[0], constant(&b, 0));
        uint32_t first_instance = binary(&b, IEqual, index[1], constant(&b, 0));
        end = begin_if(&b, binary(&b, LogicalAnd, first_vertex, first_instance));
        for (unsigned i = 0; i < 4; i++) if (l->stride[i]) {
            uint32_t bytes = binary(&b, IMul, limit, constant(&b, l->stride[i]));
            uint32_t v = binary(&b, IAdd, offset[i], bytes);
            EMIT(&b.code, AtomicStore, address(&b, b.job, constant(&b, 8 + i)), store_scope, relaxed, v);
        }
        uint32_t verts = binary(&b, IAdd, read_word(&b, 4), limit);
        const uint32_t args[] = {verts, constant(&b, 1), constant(&b, 0), constant(&b, 0)};
        for (unsigned i = 0; i < 4; i++) {
            uint32_t ptr = address(&b, b.job, constant(&b, 12 + i));
            EMIT(&b.code, AtomicStore, ptr, store_scope, relaxed, args[i]);
        }
        end_if(&b, end);
    }
    EMIT(&b.code, Return); EMIT(&b.code, FunctionEnd);

    append(&out, w, 5);
    int in_main = 0, first_block = 0;
    for (size_t i = 5; i < nw;) {
        unsigned n = w[i] >> 16, op = w[i] & 0xffff;
        if (i == types) append(&out, annotations.data, annotations.n);
        if (i == funcs) append(&out, b.globals.data, b.globals.n);
        if (op == Function) {
            in_main = n == 5 && w[i + 2] == entry;
            first_block = gs && in_main;
        }
        if (first_block && op == Label) first_block = 2;
        else if (first_block == 2 && op != Variable && op != 8 && op != 317) {  // after entry variables and OpLine/OpNoLine
            EMIT(&out, FunctionCall, tvoid, b.next++, claim);
            first_block = 0;
        }
        if (op == FunctionEnd) in_main = 0;
        if (in_main && op == Return) EMIT(&out, FunctionCall, tvoid, b.next++, gs ? finish : capture);
        if (gs && (op == EmitVertex || op == EmitStreamVertex)) EMIT(&out, FunctionCall, tvoid, b.next++, capture);
        if (gs && (op == EndPrimitive || op == EndStreamPrimitive)) EMIT(&out, Store, strip, constant(&b, 0));
        if (i == ep) {
            if (n + ni > 65535) FAIL("shader entry point interface is full");
            uint32_t head = ((n + ni) << 16) | EntryPoint;
            append(&out, &head, 1); append(&out, w + i + 1, n - 1); append(&out, iface, ni);
        } else if (gs && op == EmitStreamVertex) { EMIT(&out, EmitVertex); }
        else if (gs && op == EndStreamPrimitive) { EMIT(&out, EndPrimitive); }
        else {
            // A stream-zero emit is an ordinary emit on Vulkan. Remove the
            // accompanying Stream decoration and GeometryStreams capability.
            int stream_decl = gs && ((op == Capability && n == 2 && w[i+1] == GeometryStreams) ||
                                     (op == Decorate && n == 4 && w[i+2] == Stream) ||
                                     (op == MemberDecorate && n == 5 && w[i+3] == Stream));
            if (!stream_decl) append(&out, w + i, n);
        }
        i += n;
    }
    append(&out, b.code.data, b.code.n);
    if (out.failed || b.globals.failed || annotations.failed || b.code.failed) FAIL("out of memory");
    out.data[3] = b.next;
    result = out.data; out.data = NULL; *out_words = out.n;
done:
    free(sym); free(out.data); free(annotations.data); free(b.code.data); free(b.globals.data);
    return result;
}

uint32_t *vka_tf_spv(const uint32_t *w, size_t nw, const vka_tf_layout *l,
                     size_t *out_words, char *err, size_t err_size) {
    return rewrite(w, nw, l, NULL, out_words, err, err_size);
}
uint32_t *vka_tf_gs_spv(const uint32_t *w, size_t nw, const vka_tf_layout *l, vka_tf_geometry *gs,
                        size_t *out_words, char *err, size_t err_size) {
    *gs = (vka_tf_geometry){0};
    return rewrite(w, nw, l, gs, out_words, err, err_size);
}
