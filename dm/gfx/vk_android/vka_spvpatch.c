// SPIR-V rewrites the replay makes at pipeline time (plain C, no Vulkan: unit-tested on the Mac by dm/host/tests/t_android_spvpatch.c).
//
// vka_spv_vin_retype: vertex inputs fed integer formats. The translator declares every vertex input a vec4 of floats (the library's vin_types say float for all of
// Donkey Kong Bananza's 65,846 inputs) and a shader that uses one as integer bits bit-casts it. On Maxwell an attribute of an integer format (UINT8 … SINT32) puts the
// integer, widened by its own sign, into the 32-bit register the shader reads, so those bits are what the bit-cast must see (bone indices, packed data). Vulkan gives a float
// input only a float, normalized or scaled format, and a USCALED stand-in hands the shader the bits of 5.0 instead of 5. So for a pipeline whose integer attributes feed float
// inputs, the vertex module is rewritten: those inputs become uvec4 / ivec4 (Input variables of the integer vector type), and each load of one, or of a component through an
// access chain, is followed by an OpBitcast back to the float type the body expects. The bits are then Maxwell's, and the attribute keeps its own integer format.
// nvn_mtl.m reaches the same bits by converting such attributes on the CPU into float32 bits (vconv_int); the Apple chain's dmsh_vin is the reverse case (integer inputs fed float formats).
#include "vka_spvpatch.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

enum { OpExtInst = 12, OpName = 5, OpMemberName = 6, OpEntryPoint = 15, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypePointer = 32, OpFunction = 54,
       OpVariable = 59, OpLoad = 61, OpAccessChain = 65, OpInBoundsAccessChain = 66, OpDecorate = 71, OpMemberDecorate = 72, OpBitcast = 124,
       OpDecorateId = 332, OpDecorateString = 5632, OpMemberDecorateString = 5633 };
enum { DecLocation = 30, SCInput = 1 };
enum { OpConstantFalse = 42, OpSpecConstantTrue = 48, OpSpecConstantFalse = 49, OpSpecConstant = 50, OpSpecConstantComposite = 51, OpSpecConstantOp = 52, DecSpecId = 1 };

typedef struct { uint32_t *w; size_t n, cap; } vec_t;
static int put(vec_t *v, uint32_t x) {
    if (v->n == v->cap) { size_t c = v->cap ? 2 * v->cap : 4096; uint32_t *p = realloc(v->w, c * 4); if (!p) return 0; v->w = p; v->cap = c; }
    v->w[v->n++] = x; return 1;
}
static int put_n(vec_t *v, const uint32_t *x, size_t n) { for (size_t i = 0; i < n; i++) if (!put(v, x[i])) return 0; return 1; }

uint32_t *vka_spv_vin_retype(const uint32_t *w, size_t nw, uint32_t umask, uint32_t smask, size_t *out_nw, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    uint32_t *cls = NULL; vec_t o = {0};   // cls[id]: 0 untouched, 1 a retyped input or a chain into one, as uint, 2 as int (bit 4: the id is a pointer to a vec4)
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    uint32_t bound = w[3];
    if (!(cls = calloc(bound, 4))) { snprintf(err, errn, "out of memory"); return NULL; }
    if ((umask | smask) == 0 || (umask & smask)) FAIL("no input, or an input both uint and int");
    // Pass 1: locations, the types, the Input variables
    uint32_t *loc = calloc(bound, 4); if (!loc) FAIL("out of memory");
    for (uint32_t i = 0; i < bound; i++) loc[i] = ~0u;
    uint32_t t_f32 = 0, t_u32 = 0, t_i32 = 0, t_v4f = 0, t_v4u = 0, t_v4i = 0, p_in_v4f = 0;
    uint32_t p_in[2][2] = {{0}};   // [uint/int][scalar/vec4] Input pointers that exist
    size_t first_fn = nw;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) { free(loc); FAIL("bad instruction at word %zu", i); }
        if (op == OpDecorate && len >= 4 && w[i + 2] == DecLocation && w[i + 1] < bound) loc[w[i + 1]] = w[i + 3];
        else if (op == OpTypeFloat && len >= 3 && w[i + 2] == 32) t_f32 = w[i + 1];
        else if (op == OpTypeInt && len >= 4 && w[i + 2] == 32) { if (w[i + 3]) t_i32 = w[i + 1]; else t_u32 = w[i + 1]; }
        else if (op == OpTypeVector && len >= 4 && w[i + 3] == 4) {
            if (w[i + 2] == t_f32 && t_f32) t_v4f = w[i + 1]; else if (w[i + 2] == t_u32 && t_u32) t_v4u = w[i + 1]; else if (w[i + 2] == t_i32 && t_i32) t_v4i = w[i + 1]; }
        else if (op == OpTypePointer && len >= 4 && w[i + 2] == SCInput) {
            uint32_t t = w[i + 3];
            if (t == t_v4f && t) p_in_v4f = w[i + 1];
            for (int c = 0; c < 2; c++) { if (t == (c ? t_i32 : t_u32) && t) p_in[c][0] = w[i + 1]; if (t == (c ? t_v4i : t_v4u) && t) p_in[c][1] = w[i + 1]; }
        }
        else if (op == OpFunction && first_fn == nw) first_fn = i;
        i += len;
    }
    if (!t_f32 || !t_v4f || !p_in_v4f) { free(loc); FAIL("no vec4 float input type"); }
    // New ids for the types the module lacks
    uint32_t nb = bound;
    int need_c[2] = {(umask != 0), (smask != 0)};
    uint32_t t_s[2] = {t_u32, t_i32}, t_v[2] = {t_v4u, t_v4i};
    uint32_t mk_s[2] = {0}, mk_v[2] = {0}, mk_p[2][2] = {{0}};
    for (int c = 0; c < 2; c++) if (need_c[c]) {
        if (!t_s[c]) t_s[c] = mk_s[c] = nb++;
        if (!t_v[c]) t_v[c] = mk_v[c] = nb++;
        if (!p_in[c][0]) p_in[c][0] = mk_p[c][0] = nb++;
        if (!p_in[c][1]) p_in[c][1] = mk_p[c][1] = nb++;
    }
    // The input variables to retype: Location in a mask, type pointer-to-vec4-float
    uint32_t moved[32]; int nmoved = 0, found = 0;
    for (size_t i = 5; i < first_fn;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpVariable && len >= 4 && w[i + 3] == SCInput && w[i + 2] < bound && w[i + 1] == p_in_v4f) {
            uint32_t id = w[i + 2], l = loc[id];
            if (l < 32 && ((umask | smask) >> l & 1)) { cls[id] = (umask >> l & 1 ? 1 : 2) | 16; if (nmoved < 32) moved[nmoved++] = id; found |= 1u << l; }
        }
        i += len;
    }
    free(loc);
    if ((uint32_t)found != (umask | smask)) FAIL("inputs %#x are not vec4 float Input variables", (umask | smask) & ~(uint32_t)found);
    // Pass 2: copy, retyping. The globals up to the first function, minus the moved variables; then the new types and the variables; then the functions
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *in = w + i;
        if (i == first_fn) {
            for (int c = 0; c < 2; c++) if (need_c[c]) {
                if (mk_s[c]) { uint32_t x[4] = {4u << 16 | OpTypeInt, mk_s[c], 32, (uint32_t)c}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
                if (mk_v[c]) { uint32_t x[4] = {4u << 16 | OpTypeVector, mk_v[c], t_s[c], 4}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
                if (mk_p[c][0]) { uint32_t x[4] = {4u << 16 | OpTypePointer, mk_p[c][0], SCInput, t_s[c]}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
                if (mk_p[c][1]) { uint32_t x[4] = {4u << 16 | OpTypePointer, mk_p[c][1], SCInput, t_v[c]}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
            }
            for (int k = 0; k < nmoved; k++) { uint32_t x[4] = {4u << 16 | OpVariable, p_in[(cls[moved[k]] & 3) - 1][1], moved[k], SCInput}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
        }
        if (op == OpVariable && len >= 4 && w[i + 2] < bound && cls[w[i + 2]] && i < first_fn) { i += len; continue; }   // re-emitted above
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 4 && w[i + 3] < bound && cls[w[i + 3]]) {
            int c = (cls[w[i + 3]] & 3) - 1; uint32_t rt = w[i + 1], r = w[i + 2];
            // The chain's result: a component (pointer to float) or the vector itself (no index)
            if (r >= bound) FAIL("bad id");
            int vec = len == 4;
            if (!vec && len != 5) FAIL("an access chain of %u indexes into a retyped input", len - 4);
            (void)rt;
            cls[r] = (uint32_t)(c + 1) | (vec ? 16 : 0);
            if (!put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len + 1] = p_in[c][vec];
            i += len; continue;
        }
        if (op == OpLoad && len >= 4 && w[i + 3] < bound && cls[w[i + 3]]) {
            int c = (cls[w[i + 3]] & 3) - 1, vec = (cls[w[i + 3]] & 16) != 0;
            uint32_t ft = w[i + 1], r = w[i + 2], tmp = nb++;
            if (!put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len + 1] = vec ? t_v[c] : t_s[c]; o.w[o.n - len + 2] = tmp;
            uint32_t x[4] = {4u << 16 | OpBitcast, ft, r, tmp}; if (!put_n(&o, x, 4)) FAIL("out of memory");
            i += len; continue;
        }
        // Any other use of a retyped variable or chain (a call argument, a copy): not understood, refused. Debug names, decorations and the entry point's interface are fine
        if (op != OpName && op != OpMemberName && op != OpEntryPoint && op != OpDecorate && op != OpMemberDecorate && op != OpDecorateId && op != OpDecorateString && op != OpMemberDecorateString
            && i >= first_fn)
            for (uint32_t k = 1; k < len; k++) if (!(op == OpExtInst && k == 4) && w[i + k] < bound && cls[w[i + k]] && op != OpVariable) FAIL("opcode %u uses a retyped input (id %u)", op, w[i + k]);
        if (!put_n(&o, in, len)) FAIL("out of memory");
        i += len;
    }
    o.w[3] = nb;
    free(cls);
    *out_nw = o.n; return o.w;
fail:
    free(cls); free(o.w);
    return NULL;
#undef FAIL
}

// vka_spv_subgroup_single: subgroup operations in a stage the device has none for. The Adreno 840 lists subgroup operations for the fragment and compute stages only
// (VkPhysicalDeviceSubgroupProperties::supportedStages 0xf0), and the translator emits them wherever the Maxwell code votes or shuffles: in Donkey Kong Bananza four geometry
// shaders (the terrain's culling shader 5d537f7630ec3671 among them) count each warp's surviving triangles with a ballot, let one lane add them to the chunk's indirect draw
// record and hand the base to the others with a shuffle. The driver takes the module and gives no meaningful lanes, so triangles were dropped or written over each other:
// black holes in the cave walls. Outside pixel shaders they are rewritten as subgroups of one invocation, which every warp-level algorithm must already handle (a warp with
// one active lane): the invocation's id is 0, the subgroup size 1, a ballot is its predicate in bit 0, the equal / less-or-equal / greater-or-equal masks are bit 0, the
// less / greater masks 0, a shuffle or broadcast returns its own value, all / any return the predicate, all-equal and elect true.
//
// A pixel shader is rewritten instead as a subgroup of four: its 2x2 quad, the one group of invocations a pixel shader can always exchange values in (through fine
// derivatives). Maxwell's quad operations need the neighbours, not a lane of its own: Fast Fusion's pixel shaders (111 of them) take screen-space differences with
// SHFL.BFLY 1 / 2 and FSWZADD, whose operation each lane picks by its id (`lane & 3`), and as subgroups of one every lane read its own value and took lane 0's operation: a
// flat orange band over the desert on drivers without fragment subgroups (#308). In the quad model the id is the pixel's place in its quad, (x & 1) | (y & 1) << 1 from
// FragCoord; the size is 4; the masks are those of that id within 4 lanes; a ballot gathers the four lanes' predicates (a helper invocation, HelperInvocation, counts as
// inactive), all / any / all-equal / elect / broadcast-first follow from it and from the active lanes; a shuffle, broadcast, xor, up or down reads its source lane through the
// quad, and a source outside the quad (undefined in a subgroup of four) returns the lane's own value. A quad read is exact: the 32-bit value goes as two 16-bit halves, each
// a float integer below 65536, whose differences and sums are exact in float32, so any bits arrive (NaN, infinities, denormals, a 0.25 beside 16777216); each lane reads the
// other row's own and opposite-column values before choosing, so lanes asking for different columns get their own. As with any derivative, the quad must be uniform at
// the instruction (no lane of it in another branch). Ballot counts, finds and inverse ballots, and 64-bit or 16-bit values, are refused (none met).
enum { OpTypeBool = 20, OpConstantTrue = 41, OpConstant = 43, OpConstantComposite = 44, OpCompositeConstruct = 80, OpCompositeExtract = 81, OpCopyObject = 83,
       OpConvertFToU = 109, OpFNegate = 127, OpFAdd = 129, OpSelect = 169, OpIEqual = 170, OpINotEqual = 171,
       OpShiftRightLogical = 194, OpShiftLeftLogical = 196, OpBitwiseOr = 197, OpBitwiseXor = 198, OpBitwiseAnd = 199, OpDPdxFine = 210, OpDPdyFine = 211, OpCapabilitySP = 17, CapDerivativeControl = 51,
       OpGNUElect = 333, OpGNUAll = 334, OpGNUAny = 335, OpGNUAllEqual = 336, OpGNUBroadcast = 337, OpGNUBroadcastFirst = 338, OpGNUBallot = 339,
       OpGNUShuffle = 345, OpGNUShuffleXor = 346, OpGNUShuffleUp = 347, OpGNUShuffleDown = 348 };
enum { QL_ConvertUToF = 112, QL_IAdd = 128, QL_ISub = 130, QL_LogicalOr = 166, QL_LogicalAnd = 167, QL_LogicalNot = 168, QL_ULessThan = 176, QL_ULessThanEqual = 178,
       QL_Not = 200, QL_Label = 248, QL_DecVolatile = 21, QL_BIHelper = 23 };
enum { DecBuiltIn = 11, BIFc = 15, BISubgroupSize = 36, BISubgroupLocalInvocationId = 41, BIEq = 4416, BIGe = 4417, BIGt = 4418, BILe = 4419, BILt = 4420 };
static int is_annot_op(uint32_t op) {
    return op == OpDecorate || op == OpMemberDecorate || op == 73 || op == 74 || op == 75 || op == OpDecorateId || op == OpDecorateString || op == OpMemberDecorateString;
}
// the subgroup built-ins: 1 the invocation's id, 2 the size, 3.. the masks (eq, ge, gt, le, lt); 0 not one
enum { SB_ID = 1, SB_SIZE = 2, SB_EQ = 3, SB_GE = 4, SB_GT = 5, SB_LE = 6, SB_LT = 7 };
static int sb_code(uint32_t b) {
    switch (b) { case BISubgroupLocalInvocationId: return SB_ID; case BISubgroupSize: return SB_SIZE; case BIEq: return SB_EQ; case BIGe: return SB_GE;
                 case BIGt: return SB_GT; case BILe: return SB_LE; case BILt: return SB_LT; default: return 0; }
}
static uint32_t sb_single(int code) { return code == SB_SIZE || code == SB_EQ || code == SB_LE || code == SB_GE; }   // its value in a subgroup of one: 1 (bit 0) or 0
int vka_spv_subgroup_rows(const uint32_t *w, size_t nw) {
    enum { BINumSubgroups = 38, BISubgroupId = 40 };
    if (nw < 5 || w[0] != 0x07230203) return 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) return 0;
        if (op == OpDecorate && len >= 4 && w[i + 2] == DecBuiltIn && (w[i + 3] == BINumSubgroups || w[i + 3] == BISubgroupId)) return 1;
        if (op == OpFunction) return 0;   // decorations come before the functions
        i += len;
    }
    return 0;
}

// The pixel shader's quad as a subgroup of four: instruction emitters. Each returns the new id (0 once out of memory; q->bad is then set)
typedef struct {
    vec_t *o; uint32_t *nb; int bad;
    uint32_t u32, f32, bl, v4u, v4f, fc, hv;   // types; the FragCoord and HelperInvocation variables
    uint32_t c0, c1, c2, c3, c4, c15, c16, clo, cq;   // uint 0, 1, 2, 3, 4, 15, 16, 0xffff, ~3
    const uint8_t *tk; const uint32_t *tvc, *tvn;   // type kinds (1 float, 2 int, 3 uint, 4 bool), a vector's component type and count
    uint32_t ql, px, py, act;   // the lane's id in its quad, its x and y in it, the active lanes (made where first needed in a block)
} qlane_t;
static uint32_t qe(qlane_t *q, uint32_t op, uint32_t t, int n, uint32_t a, uint32_t b, uint32_t c) {
    uint32_t r = (*q->nb)++, x[6] = {(uint32_t)(3 + n) << 16 | op, t, r, a, b, c};
    if (!put_n(q->o, x, 3 + (size_t)n)) { q->bad = 1; return 0; }
    return r;
}
#define Q1(op, t, a) qe(q, op, t, 1, a, 0, 0)
#define Q2(op, t, a, b) qe(q, op, t, 2, a, b, 0)
#define Q3(op, t, a, b, c) qe(q, op, t, 3, a, b, c)
static void quad_lane(qlane_t *q) {   // ql = (x & 1) | (y & 1) << 1 of FragCoord
    uint32_t fc = Q1(OpLoad, q->v4f, q->fc), fx = Q2(OpCompositeExtract, q->f32, fc, 0), fy = Q2(OpCompositeExtract, q->f32, fc, 1);
    q->px = Q2(OpBitwiseAnd, q->u32, Q1(OpConvertFToU, q->u32, fx), q->c1); q->py = Q2(OpBitwiseAnd, q->u32, Q1(OpConvertFToU, q->u32, fy), q->c1);
    q->ql = Q2(OpBitwiseOr, q->u32, q->px, Q2(OpShiftLeftLogical, q->u32, q->py, q->c1));
}
// the four lanes' values of float f: [0] own, [1] the other column's (same row), [2] the other row's (same column), [3] the other row's other column. Fine derivatives:
// dPdxFine is the right pixel's value minus the left one's in both, so the left one adds it and the right one subtracts it; the other row's opposite-column value is read
// from the own row's opposite-column value, so each lane has both values of the other row whatever the other row's lanes ask for
static void quad_gather(qlane_t *q, uint32_t f, uint32_t g[4]) {
    uint32_t x0 = Q2(OpIEqual, q->bl, q->px, q->c0), y0 = Q2(OpIEqual, q->bl, q->py, q->c0);
    uint32_t dx = Q1(OpDPdxFine, q->f32, f); g[0] = f; g[1] = Q2(OpFAdd, q->f32, f, Q3(OpSelect, q->f32, x0, dx, Q1(OpFNegate, q->f32, dx)));
    uint32_t dy = Q1(OpDPdyFine, q->f32, f); g[2] = Q2(OpFAdd, q->f32, f, Q3(OpSelect, q->f32, y0, dy, Q1(OpFNegate, q->f32, dy)));
    uint32_t dz = Q1(OpDPdyFine, q->f32, g[1]); g[3] = Q2(OpFAdd, q->f32, g[1], Q3(OpSelect, q->f32, y0, dz, Q1(OpFNegate, q->f32, dz)));
}
// the bits of uint v in lane t of the quad (t's low two bits), or v where ok (a bool, 0 for always) is false
static uint32_t quad_read_u(qlane_t *q, uint32_t v, uint32_t t, uint32_t ok) {
    uint32_t col = Q2(OpIEqual, q->bl, Q2(OpBitwiseAnd, q->u32, t, q->c1), q->px);
    uint32_t row = Q2(OpIEqual, q->bl, Q2(OpBitwiseAnd, q->u32, Q2(OpShiftRightLogical, q->u32, t, q->c1), q->c1), q->py);
    uint32_t half[2] = {Q2(OpBitwiseAnd, q->u32, v, q->clo), Q2(OpShiftRightLogical, q->u32, v, q->c16)}, got[2];
    for (int h = 0; h < 2; h++) {
        uint32_t g[4]; quad_gather(q, Q1(QL_ConvertUToF, q->f32, half[h]), g);
        uint32_t own_row = Q3(OpSelect, q->f32, col, g[0], g[1]), other_row = Q3(OpSelect, q->f32, col, g[2], g[3]);
        got[h] = Q1(OpConvertFToU, q->u32, Q3(OpSelect, q->f32, row, own_row, other_row));
    }
    uint32_t r = Q2(OpBitwiseOr, q->u32, got[0], Q2(OpShiftLeftLogical, q->u32, got[1], q->c16));
    return ok ? Q3(OpSelect, q->u32, ok, r, v) : r;
}
// the same for a value of type t (32-bit float / int / uint, bool, or a vector of them); 0 with q->bad = 2 for another type
static uint32_t quad_read(qlane_t *q, uint32_t t, uint32_t v, uint32_t lane, uint32_t ok) {
    switch (q->tk[t]) {
    case 1: case 2: return Q1(OpBitcast, t, quad_read_u(q, Q1(OpBitcast, q->u32, v), lane, ok));
    case 3: return quad_read_u(q, v, lane, ok);
    case 4: return Q2(OpINotEqual, q->bl, quad_read_u(q, Q3(OpSelect, q->u32, v, q->c1, q->c0), lane, ok), q->c0);
    default: break;
    }
    if (q->tvn[t] < 2 || q->tvn[t] > 4 || !q->tk[q->tvc[t]]) { q->bad = 2; return 0; }
    uint32_t c[4], n = q->tvn[t];
    for (uint32_t k = 0; k < n; k++) c[k] = quad_read(q, q->tvc[t], Q2(OpCompositeExtract, q->tvc[t], v, k), lane, ok);
    uint32_t r = (*q->nb)++, x[3] = {(3 + n) << 16 | OpCompositeConstruct, t, r};
    if (!put_n(q->o, x, 3) || !put_n(q->o, c, n)) { q->bad = 1; return 0; }
    return r;
}
static uint32_t quad_bits(qlane_t *q, uint32_t pred) {   // bit k: the predicate of quad lane k
    uint32_t g[4]; quad_gather(q, Q1(QL_ConvertUToF, q->f32, Q3(OpSelect, q->u32, pred, q->c1, q->c0)), g);
    uint32_t r = 0;
    for (uint32_t k = 0; k < 4; k++) {
        uint32_t lane = k ? Q2(OpBitwiseXor, q->u32, q->ql, k == 1 ? q->c1 : k == 2 ? q->c2 : q->c3) : q->ql;
        uint32_t b = Q2(OpShiftLeftLogical, q->u32, Q1(OpConvertFToU, q->u32, g[k]), lane);
        r = r ? Q2(OpBitwiseOr, q->u32, r, b) : b;
    }
    return r;
}
static uint32_t quad_active(qlane_t *q) {   // the lanes that are not helper invocations
    if (!q->act) q->act = quad_bits(q, Q1(QL_LogicalNot, q->bl, Q1(OpLoad, q->bl, q->hv)));
    return q->act;
}
static uint32_t quad_first(qlane_t *q, uint32_t m) {   // the lowest set bit's index of a 4-bit mask (3 when only bit 3 or none)
    uint32_t b2 = Q2(OpINotEqual, q->bl, Q2(OpBitwiseAnd, q->u32, m, q->c4), q->c0), b1 = Q2(OpINotEqual, q->bl, Q2(OpBitwiseAnd, q->u32, m, q->c2), q->c0);
    uint32_t b0 = Q2(OpINotEqual, q->bl, Q2(OpBitwiseAnd, q->u32, m, q->c1), q->c0);
    return Q3(OpSelect, q->u32, b0, q->c0, Q3(OpSelect, q->u32, b1, q->c1, Q3(OpSelect, q->u32, b2, q->c2, q->c3)));
}
static uint32_t quad_mask(qlane_t *q, int code) {   // a subgroup mask's first word in a subgroup of four
    uint32_t eq = Q2(OpShiftLeftLogical, q->u32, q->c1, q->ql);
    if (code == SB_EQ) return eq;
    uint32_t lt = Q2(QL_ISub, q->u32, eq, q->c1), le = Q2(QL_ISub, q->u32, Q2(OpShiftLeftLogical, q->u32, eq, q->c1), q->c1);
    if (code == SB_LT) return lt;
    if (code == SB_LE) return le;
    return Q2(OpBitwiseAnd, q->u32, q->c15, Q1(QL_Not, q->u32, code == SB_GE ? lt : le));
}

static uint32_t quad_to_u(qlane_t *q, uint32_t t, uint32_t v) {   // a 32-bit scalar's bits as a uint (a bool as 0 / 1)
    return q->tk[t] == 3 ? v : q->tk[t] == 4 ? Q3(OpSelect, q->u32, v, q->c1, q->c0) : Q1(OpBitcast, q->u32, v);
}
static uint32_t quad_all_equal(qlane_t *q, uint32_t t, uint32_t v, uint32_t act) {   // every active lane's value has the same bits as this one's
    if (!q->tk[t]) {
        if (q->tvn[t] < 2 || q->tvn[t] > 4 || !q->tk[q->tvc[t]]) { q->bad = 2; return 0; }
        uint32_t r = 0;
        for (uint32_t k = 0; k < q->tvn[t]; k++) {
            uint32_t e = quad_all_equal(q, q->tvc[t], Q2(OpCompositeExtract, q->tvc[t], v, k), act);
            r = r ? Q2(QL_LogicalAnd, q->bl, r, e) : e;
        }
        return r;
    }
    uint32_t vu = quad_to_u(q, t, v), r = 0;
    for (uint32_t k = 1; k < 4; k++) {
        uint32_t lane = Q2(OpBitwiseXor, q->u32, q->ql, k == 1 ? q->c1 : k == 2 ? q->c2 : q->c3);
        uint32_t same = Q2(OpIEqual, q->bl, quad_read_u(q, vu, lane, 0), vu);
        uint32_t idle = Q2(OpIEqual, q->bl, Q2(OpBitwiseAnd, q->u32, Q2(OpShiftRightLogical, q->u32, act, lane), q->c1), q->c0);
        uint32_t e = Q2(QL_LogicalOr, q->bl, same, idle);
        r = r ? Q2(QL_LogicalAnd, q->bl, r, e) : e;
    }
    return r;
}

uint32_t *vka_spv_subgroup_single(const uint32_t *w, size_t nw, size_t *out_nw, int *changed, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    uint8_t *bi = NULL, *chain = NULL, *tk = NULL; uint32_t *tvc = NULL, *tvn = NULL, *rty = NULL; vec_t o = {0}; *changed = 0;
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    uint32_t bound = w[3], nb = bound;
    // bi[id]: the subgroup built-in variable's code (bit 3: a vec4 mask); chain[id]: an access chain into a mask, its code (bits 0-2) and component (bits 4-5)
    bi = calloc(bound, 1); chain = calloc(bound, 1); tk = calloc(bound, 1); tvc = calloc(bound, 4); tvn = calloc(bound, 4); rty = calloc(bound, 4);
    int32_t *cval = malloc((size_t)bound * 4);
    if (!bi || !chain || !tk || !tvc || !tvn || !rty || !cval) { free(cval); FAIL("out of memory"); }
    for (uint32_t i = 0; i < bound; i++) cval[i] = -1;
    uint32_t t_u32 = 0, t_v4u = 0, t_bool = 0, t_f32 = 0, t_v4f = 0, p_in_v4f = 0, p_in_bool = 0, fc_bi = 0, fc_var = 0, hv_bi = 0, hv_var = 0;
    size_t first_fn = nw, first_annot = nw, ep_at = nw; int any = 0, is_frag = 0, has_dc = 0, need_hv = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) { free(cval); FAIL("bad instruction at word %zu", i); }
        if (op == OpCapabilitySP && len >= 2 && w[i + 1] == CapDerivativeControl) has_dc = 1;
        if (op == OpEntryPoint && len >= 3 && w[i + 1] == 4) { is_frag = 1; ep_at = i; }
        else if (op == OpDecorate && len >= 4 && w[i + 2] == DecBuiltIn && w[i + 1] < bound) {
            if (sb_code(w[i + 3])) bi[w[i + 1]] = (uint8_t)(sb_code(w[i + 3]) | (w[i + 3] >= BIEq ? 8 : 0));
            else if (w[i + 3] == BIFc) fc_bi = w[i + 1];
            else if (w[i + 3] == QL_BIHelper) hv_bi = w[i + 1];
        }
        else if (op == OpTypeInt && len >= 4 && w[i + 2] == 32 && w[i + 1] < bound) { tk[w[i + 1]] = w[i + 3] ? 2 : 3; if (!w[i + 3]) t_u32 = w[i + 1]; }
        else if (op == OpTypeFloat && len >= 3 && w[i + 2] == 32 && w[i + 1] < bound) { tk[w[i + 1]] = 1; t_f32 = w[i + 1]; }
        else if (op == OpTypeBool && len >= 2 && w[i + 1] < bound) { tk[w[i + 1]] = 4; t_bool = w[i + 1]; }
        else if (op == OpTypeVector && len >= 4 && w[i + 1] < bound) {
            tvc[w[i + 1]] = w[i + 2]; tvn[w[i + 1]] = w[i + 3];
            if (w[i + 3] == 4 && w[i + 2] == t_u32 && t_u32) t_v4u = w[i + 1];
            if (w[i + 3] == 4 && w[i + 2] == t_f32 && t_f32) t_v4f = w[i + 1];
        }
        else if (op == OpTypePointer && len >= 4 && w[i + 2] == SCInput) { if (w[i + 3] == t_v4f && t_v4f) p_in_v4f = w[i + 1]; if (w[i + 3] == t_bool && t_bool) p_in_bool = w[i + 1]; }
        else if (op == OpVariable && len >= 4 && w[i + 3] == SCInput && fc_bi && w[i + 2] == fc_bi) fc_var = w[i + 2];
        else if (op == OpVariable && len >= 4 && w[i + 3] == SCInput && hv_bi && w[i + 2] == hv_bi) hv_var = w[i + 2];
        else if (op == OpConstant && len >= 4 && w[i + 2] < bound) cval[w[i + 2]] = (int32_t)w[i + 3];
        else if (op >= OpGNUElect && op <= OpGNUShuffleDown) {
            any = 1;
            if (op == OpGNUElect || op == OpGNUAll || op == OpGNUAny || op == OpGNUAllEqual || op == OpGNUBroadcastFirst || op == OpGNUBallot) need_hv = 1;
        }
        // a value's type: the first operand of an instruction in a function (or a constant) that is a 32-bit scalar or vector type, its result the second
        if ((first_fn < nw || op == OpConstant) && len >= 3 && w[i + 1] < bound && w[i + 2] < bound && (tk[w[i + 1]] || tvn[w[i + 1]])) rty[w[i + 2]] = w[i + 1];
        if (is_annot_op(op) && first_annot == nw) first_annot = i;
        if (op == OpFunction && first_fn == nw) first_fn = i;
        i += len;
    }
    for (uint32_t i = 0; i < bound && !any; i++) any = bi[i] != 0;
    if (!any) { free(bi); free(chain); free(cval); free(tk); free(tvc); free(tvn); free(rty); return NULL; }   // nothing to do
    if (!t_u32) { free(cval); FAIL("no 32-bit unsigned type"); }
    if (first_annot > first_fn) first_annot = first_fn;
    need_hv = need_hv && is_frag;
    uint32_t mk_v4 = t_v4u ? 0 : nb++, mk_bool = t_bool ? 0 : nb++; if (!t_v4u) t_v4u = mk_v4; if (!t_bool) t_bool = mk_bool;
    uint32_t c0 = nb++, c1 = nb++, cv0 = nb++, cv1 = nb++, ctrue = nb++;   // uint 0, uint 1, uvec4(0), uvec4(1, 0, 0, 0), true
    uint32_t mk_f32 = (is_frag && !t_f32) ? nb++ : 0; if (mk_f32) t_f32 = mk_f32;
    uint32_t mk_v4f = (is_frag && !t_v4f) ? nb++ : 0; if (mk_v4f) t_v4f = mk_v4f;
    uint32_t mk_pfc = (is_frag && !p_in_v4f) ? nb++ : 0; if (mk_pfc) p_in_v4f = mk_pfc;
    uint32_t mk_fc = (is_frag && !fc_var) ? nb++ : 0; if (mk_fc) fc_var = mk_fc;
    uint32_t mk_pbl = (need_hv && !p_in_bool) ? nb++ : 0; if (mk_pbl) p_in_bool = mk_pbl;
    uint32_t mk_hv = (need_hv && !hv_var) ? nb++ : 0; if (mk_hv) hv_var = mk_hv;
    uint32_t c2 = 0, c3 = 0, c4 = 0, c15 = 0, c16 = 0, clo = 0, cq = 0;
    if (is_frag) { c2 = nb++; c3 = nb++; c4 = nb++; c15 = nb++; c16 = nb++; clo = nb++; cq = nb++; }
    if (mk_bool && mk_bool < bound) tk[mk_bool] = 4;
    if (!put_n(&o, w, 5)) { free(cval); FAIL("out of memory"); }
    // quad reads go through fine derivatives (a coarse one is the same for the whole quad); DerivativeControl is core in Vulkan
    if (is_frag && !has_dc) { uint32_t x[2] = {2u << 16 | OpCapabilitySP, CapDerivativeControl}; if (!put_n(&o, x, 2)) { free(cval); FAIL("out of memory"); } }
    qlane_t qs = {&o, &nb, 0, t_u32, t_f32, t_bool, t_v4u, t_v4f, fc_var, hv_var, c0, c1, c2, c3, c4, c15, c16, clo, cq, tk, tvc, tvn, 0, 0, 0, 0}, *q = &qs;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *in = w + i;
        if (i == ep_at && (mk_fc || mk_hv)) {
            size_t at = o.n;
            if (!put_n(&o, in, len) || (mk_fc && !put(&o, fc_var)) || (mk_hv && !put(&o, hv_var))) { free(cval); FAIL("out of memory"); }
            o.w[at] = (uint32_t)(o.n - at) << 16 | OpEntryPoint; i += len; continue;
        }
        if (i == first_annot) {
            if (mk_fc) { uint32_t y[] = {4u << 16 | OpDecorate, fc_var, DecBuiltIn, BIFc}; if (!put_n(&o, y, 4)) { free(cval); FAIL("out of memory"); } }
            if (mk_hv) {   // HelperInvocation changes during the shader (a demote), so SPIR-V 1.6 asks for Volatile on it
                uint32_t y[] = {4u << 16 | OpDecorate, hv_var, DecBuiltIn, QL_BIHelper, 3u << 16 | OpDecorate, hv_var, QL_DecVolatile};
                if (!put_n(&o, y, w[1] >= 0x10600 ? 7 : 4)) { free(cval); FAIL("out of memory"); }
            }
        }
        if (i == first_fn) {
            if (mk_bool) { uint32_t x[2] = {2u << 16 | OpTypeBool, mk_bool}; if (!put_n(&o, x, 2)) { free(cval); FAIL("out of memory"); } }
            if (mk_f32) { uint32_t x[3] = {3u << 16 | OpTypeFloat, mk_f32, 32}; if (!put_n(&o, x, 3)) { free(cval); FAIL("out of memory"); } }
            if (mk_v4) { uint32_t x[4] = {4u << 16 | OpTypeVector, mk_v4, t_u32, 4}; if (!put_n(&o, x, 4)) { free(cval); FAIL("out of memory"); } }
            if (mk_v4f) { uint32_t x[4] = {4u << 16 | OpTypeVector, mk_v4f, t_f32, 4}; if (!put_n(&o, x, 4)) { free(cval); FAIL("out of memory"); } }
            if (mk_pfc) { uint32_t x[4] = {4u << 16 | OpTypePointer, mk_pfc, SCInput, t_v4f}; if (!put_n(&o, x, 4)) { free(cval); FAIL("out of memory"); } }
            if (mk_fc) { uint32_t x[4] = {4u << 16 | OpVariable, p_in_v4f, mk_fc, SCInput}; if (!put_n(&o, x, 4)) { free(cval); FAIL("out of memory"); } }
            if (mk_pbl) { uint32_t x[4] = {4u << 16 | OpTypePointer, mk_pbl, SCInput, t_bool}; if (!put_n(&o, x, 4)) { free(cval); FAIL("out of memory"); } }
            if (mk_hv) { uint32_t x[4] = {4u << 16 | OpVariable, p_in_bool, mk_hv, SCInput}; if (!put_n(&o, x, 4)) { free(cval); FAIL("out of memory"); } }
            uint32_t x[] = {4u << 16 | OpConstant, t_u32, c0, 0, 4u << 16 | OpConstant, t_u32, c1, 1, 7u << 16 | OpConstantComposite, t_v4u, cv0, c0, c0, c0, c0,
                            7u << 16 | OpConstantComposite, t_v4u, cv1, c1, c0, c0, c0, 3u << 16 | OpConstantTrue, t_bool, ctrue};
            if (!put_n(&o, x, sizeof x / 4)) { free(cval); FAIL("out of memory"); }
            if (is_frag) {
                uint32_t y[] = {4u << 16 | OpConstant, t_u32, c2, 2, 4u << 16 | OpConstant, t_u32, c3, 3, 4u << 16 | OpConstant, t_u32, c4, 4,
                                4u << 16 | OpConstant, t_u32, c15, 15, 4u << 16 | OpConstant, t_u32, c16, 16, 4u << 16 | OpConstant, t_u32, clo, 0xffff,
                                4u << 16 | OpConstant, t_u32, cq, ~3u};
                if (!put_n(&o, y, sizeof y / 4)) { free(cval); FAIL("out of memory"); }
            }
        }
        if (i >= first_fn) {
            if (op == QL_Label) { q->ql = 0; q->act = 0; }   // the quad's values are made again in each block (an id must dominate its uses)
            if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 4 && w[i + 3] < bound && bi[w[i + 3]]) {   // a component of a mask
                if (len != 5 || w[i + 4] >= bound || cval[w[i + 4]] < 0 || cval[w[i + 4]] > 3) { free(cval); FAIL("an access chain into a subgroup mask with a non-constant index"); }
                chain[w[i + 2]] = (uint8_t)((bi[w[i + 3]] & 7) | cval[w[i + 4]] << 4);
                i += len; continue;   // dropped: its loads become values
            }
            if (op == OpLoad && len >= 4 && w[i + 3] < bound && (bi[w[i + 3]] || chain[w[i + 3]])) {
                int code = chain[w[i + 3]] ? chain[w[i + 3]] & 7 : bi[w[i + 3]] & 7, comp = chain[w[i + 3]] >> 4, whole = !chain[w[i + 3]] && (bi[w[i + 3]] & 8);
                uint32_t v;
                if (!is_frag) v = whole ? (sb_single(code) ? cv1 : cv0) : (comp == 0 && sb_single(code)) ? c1 : c0;
                else if (code == SB_SIZE) v = c4;
                else {
                    if (!q->ql) quad_lane(q);
                    uint32_t m = code == SB_ID ? q->ql : quad_mask(q, code);
                    if (whole) { uint32_t r = nb++, x[] = {7u << 16 | OpCompositeConstruct, t_v4u, r, m, c0, c0, c0}; if (!put_n(&o, x, 7)) q->bad = 1; v = r; }
                    else v = comp == 0 ? m : c0;
                    if (q->bad) { free(cval); FAIL("out of memory"); }
                }
                uint32_t x[4] = {4u << 16 | OpCopyObject, w[i + 1], w[i + 2], v}; if (!put_n(&o, x, 4)) { free(cval); FAIL("out of memory"); }
                i += len; *changed = 1; continue;
            }
            if (op >= OpGNUElect && op <= OpGNUShuffleDown) {
                uint32_t rt = w[i + 1], r = w[i + 2], v = 0;
                if (is_frag) {
                    if (op == OpGNUElect ? len < 4 : (op == OpGNUShuffle || op == OpGNUShuffleXor || op == OpGNUShuffleUp || op == OpGNUShuffleDown || op == OpGNUBroadcast) ? len < 6 : len < 5) { free(cval); FAIL("short subgroup instruction %u", op); }
                    if (!q->ql) quad_lane(q);
                    uint32_t a = len > 4 ? w[i + 4] : 0, b = len > 5 ? w[i + 5] : 0;
                    switch (op) {
                    case OpGNUElect: v = Q2(OpIEqual, t_bool, q->ql, quad_first(q, quad_active(q))); break;
                    case OpGNUAll: { uint32_t act = quad_active(q); v = Q2(OpIEqual, t_bool, Q2(OpBitwiseAnd, t_u32, quad_bits(q, a), act), act); break; }
                    case OpGNUAny: v = Q2(OpINotEqual, t_bool, Q2(OpBitwiseAnd, t_u32, quad_bits(q, a), quad_active(q)), c0); break;
                    case OpGNUAllEqual: {
                        uint32_t vt = a < bound ? rty[a] : 0;
                        if (!vt) { free(cval); FAIL("subgroup all-equal of a value of unknown type"); }
                        v = quad_all_equal(q, vt, a, quad_active(q)); break; }
                    case OpGNUBroadcast: v = quad_read(q, rt, a, b, 0); break;
                    case OpGNUBroadcastFirst: v = quad_read(q, rt, a, quad_first(q, quad_active(q)), 0); break;
                    case OpGNUBallot: {
                        if (rt != t_v4u) { free(cval); FAIL("a ballot of an unexpected type"); }
                        uint32_t m = Q2(OpBitwiseAnd, t_u32, quad_bits(q, a), quad_active(q)), rr = nb++, x[] = {7u << 16 | OpCompositeConstruct, t_v4u, rr, m, c0, c0, c0};
                        if (!put_n(&o, x, 7)) q->bad = 1;
                        v = rr; break; }
                    case OpGNUShuffle: v = quad_read(q, rt, a, b, Q2(OpIEqual, t_bool, Q2(OpBitwiseAnd, t_u32, b, cq), c0)); break;
                    case OpGNUShuffleXor: { uint32_t t = Q2(OpBitwiseXor, t_u32, q->ql, b); v = quad_read(q, rt, a, t, Q2(OpIEqual, t_bool, Q2(OpBitwiseAnd, t_u32, t, cq), c0)); break; }
                    case OpGNUShuffleUp: v = quad_read(q, rt, a, Q2(QL_ISub, t_u32, q->ql, b), Q2(QL_ULessThanEqual, t_bool, b, q->ql)); break;
                    case OpGNUShuffleDown: { uint32_t t = Q2(QL_IAdd, t_u32, q->ql, b); v = quad_read(q, rt, a, t, Q2(QL_ULessThan, t_bool, t, c4)); break; }
                    default: free(cval); FAIL("subgroup instruction %u not rewritten", op);
                    }
                    if (q->bad == 2) { free(cval); FAIL("subgroup instruction %u on a value of type %u (not 32-bit) not rewritten", op, rt); }
                    if (q->bad) { free(cval); FAIL("out of memory"); }
                    uint32_t x[4] = {4u << 16 | OpCopyObject, rt, r, v}; if (!put_n(&o, x, 4)) { free(cval); FAIL("out of memory"); }
                    i += len; *changed = 1; continue;
                }
                switch (op) {
                case OpGNUElect: case OpGNUAllEqual: v = ctrue; break;
                case OpGNUAll: case OpGNUAny: case OpGNUBroadcast: case OpGNUBroadcastFirst: case OpGNUShuffle: case OpGNUShuffleXor: case OpGNUShuffleUp: case OpGNUShuffleDown:
                    if (len < 5) { free(cval); FAIL("short subgroup instruction %u", op); }
                    v = w[i + 4]; break;
                case OpGNUBallot: {
                    if (len < 5 || rt != t_v4u) { free(cval); FAIL("a ballot of an unexpected type"); }
                    uint32_t tmp = nb++;
                    uint32_t x[] = {6u << 16 | OpSelect, t_u32, tmp, w[i + 4], c1, c0, 7u << 16 | OpCompositeConstruct, t_v4u, r, tmp, c0, c0, c0};
                    if (!put_n(&o, x, sizeof x / 4)) { free(cval); FAIL("out of memory"); }
                    i += len; *changed = 1; continue; }
                default: free(cval); FAIL("subgroup instruction %u not rewritten", op);
                }
                uint32_t x[4] = {4u << 16 | OpCopyObject, rt, r, v}; if (!put_n(&o, x, 4)) { free(cval); FAIL("out of memory"); }
                i += len; *changed = 1; continue;
            }
        }
        if (!put_n(&o, in, len)) { free(cval); FAIL("out of memory"); }
        i += len;
    }
    o.w[3] = nb;
    free(bi); free(chain); free(cval); free(tk); free(tvc); free(tvn); free(rty);
    *out_nw = o.n; return o.w;
fail:
    free(bi); free(chain); free(tk); free(tvc); free(tvn); free(rty); free(o.w);
    return NULL;
#undef FAIL
}
#undef Q1
#undef Q2
#undef Q3

// vka_spv_gs_claim: a geometry shader that writes memory, made to write it once per primitive. The Adreno 840 runs a geometry shader several times for each primitive (three
// times for a triangle in and three vertices out, counted with an atomic add per gl_PrimitiveIDIn), each run executing the whole body: whatever the shader writes to memory
// is written that many times. Donkey Kong Bananza's terrain culling shader 5d537f7630ec3671 added each surviving triangle 3 times to its chunk's indirect draw record and wrote
// its indices 3 times, past the chunk's index buffer into the next chunk's: black holes in the cave walls. Vulkan says nothing of how many times a geometry shader runs, so the
// module claims its primitive first: one word per primitive in a storage buffer the replay binds at set 0 binding `binding` (VKA_GS_CLAIM_BINDING, zeroed for each draw), set by an atomic exchange
// at gl_PrimitiveIDIn; only the run that finds it 0 writes memory. Every store and copy into Uniform / StorageBuffer / PhysicalStorageBuffer / Image memory, image write and
// atomic is put under that condition (its block split around it); the other runs see an atomic's result as the memory's value (a compare-exchange its comparator, so a
// compare-exchange loop ends). What the shader emits is left alone: every run emits as before. Returns the count of memory writes (0: nothing to do, *out NULL), -1 with err
// on failure; with out and a count above 0, the rewritten module (malloc'd, *out_nw words)
enum { OpUndef = 1, OpExecutionMode = 16, OpTypeRuntimeArray = 29, OpTypeStruct = 30, OpTypeForwardPointer = 39,
       OpFunctionEnd = 56, OpFunctionParameter = 55, OpImageTexelPointer = 60, OpStore = 62, OpCopyMemory = 63, OpCopyMemorySized = 64, OpPtrAccessChain = 67,
       OpInBoundsPtrAccessChain = 70, OpImageWrite = 99, OpConvertUToPtr = 120, OpPhi = 245, OpLoopMerge = 246, OpSelectionMerge = 247, OpLabel = 248,
       OpBranch = 249, OpBranchConditional = 250, OpSwitch = 251, OpKill = 252, OpReturn = 253, OpReturnValue = 254, OpUnreachable = 255, OpTerminateInvocation = 4416,
       OpAtomicStore = 228, OpAtomicExchange = 229, OpAtomicCompareExchange = 230, OpAtomicCompareExchangeWeak = 231, OpAtomicXor = 242,
       OpAtomicFMinEXT = 5614, OpAtomicFMaxEXT = 5615, OpAtomicFAddEXT = 6035, OpDecorationGroup = 73, OpGroupDecorate = 74, OpGroupMemberDecorate = 75 };
enum { SCUniform = 2, SCPrivate = 6, SCImage = 11, SCStorageBuffer = 12, SCPhysicalStorageBuffer = 5349, DecBufferBlock = 3, DecArrayStride = 6, DecOffset = 35,
       DecBinding = 33, DecDescriptorSet = 34, BIPrimitiveId = 7 };
static int sc_mem(uint32_t sc) { return sc == SCUniform || sc == SCImage || sc == SCStorageBuffer || sc == SCPhysicalStorageBuffer; }
static int is_term(uint32_t op) { return op == OpBranch || op == OpBranchConditional || op == OpSwitch || op == OpKill || op == OpReturn || op == OpReturnValue || op == OpUnreachable || op == OpTerminateInvocation; }
static int is_annot(uint32_t op) { return op == OpDecorate || op == OpMemberDecorate || op == OpDecorationGroup || op == OpGroupDecorate || op == OpGroupMemberDecorate || op == OpDecorateId || op == OpDecorateString || op == OpMemberDecorateString; }
// One pass of the rewrite, run twice: the first records in rec where each split block of the input ends, the second gives that to the phis (last) that name such a block
// as their parent (the new ids are the same in both passes)
static int claim_pass(const uint32_t *w, size_t nw, uint32_t binding, const uint32_t *last, uint32_t *rec, vec_t *o, int *found, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    uint32_t bound = w[3], nb = bound;
    uint32_t *psc = calloc(bound, 4), *ty = calloc(bound, 4);   // psc[pointer type]: storage class + 1; ty[id]: the type of a pointer-valued id
    if (!psc || !ty) FAIL("out of memory");
    uint32_t t_bool = 0, t_u32 = 0, t_i32 = 0, p_in_i32 = 0, p_priv_bool = 0, p_uni_u32 = 0, main_fn = 0, prim_var = 0;
    size_t first_fn = nw, first_annot = nw, ep_at = nw;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) FAIL("bad instruction at word %zu", i);
        if ((op == OpTypePointer || op == OpTypeForwardPointer) && len >= 3 && w[i + 1] < bound) psc[w[i + 1]] = w[i + 2] + 1;
        if (op == OpTypePointer && len >= 4) {
            if (w[i + 2] == SCInput && w[i + 3] && w[i + 3] == t_i32) p_in_i32 = w[i + 1];
            if (w[i + 2] == SCPrivate && w[i + 3] && w[i + 3] == t_bool) p_priv_bool = w[i + 1];
            if (w[i + 2] == SCUniform && w[i + 3] && w[i + 3] == t_u32) p_uni_u32 = w[i + 1];
        }
        else if ((op == OpVariable || op == OpAccessChain || op == OpInBoundsAccessChain || op == OpPtrAccessChain || op == OpInBoundsPtrAccessChain || op == OpConvertUToPtr ||
                  op == OpBitcast || op == OpCopyObject || op == OpImageTexelPointer || op == OpFunctionParameter) && len >= 3 && w[i + 2] < bound) ty[w[i + 2]] = w[i + 1];
        if (op == OpTypeBool) t_bool = w[i + 1];
        else if (op == OpTypeInt && len >= 4 && w[i + 2] == 32) { if (w[i + 3]) t_i32 = w[i + 1]; else t_u32 = w[i + 1]; }
        else if (op == OpEntryPoint && len >= 3) { if (main_fn) FAIL("more than one entry point"); main_fn = w[i + 2]; ep_at = i; }
        else if (op == OpDecorate && len >= 4 && w[i + 2] == DecBuiltIn && w[i + 3] == BIPrimitiveId) prim_var = w[i + 1];
        else if (op == OpExecutionMode && len >= 4 && w[i + 2] == 0 && w[i + 3] > 1) FAIL("%u invocations a primitive: they would share its claim", w[i + 3]);   // Invocations
        if (is_annot(op) && first_annot == nw) first_annot = i;
        if (op == OpFunction && first_fn == nw) first_fn = i;
        i += len;
    }
    if (!main_fn || first_fn == nw || !t_u32) FAIL("no entry point, function or 32-bit unsigned type");
    if (first_annot > first_fn) first_annot = first_fn;
    if (prim_var && (!p_in_i32 || ty[prim_var] != p_in_i32)) FAIL("a PrimitiveId input that is not a 32-bit int");
    // New ids: types missing, the claim buffer's types and variable, the constants, the guard variable
    uint32_t mk_bool = t_bool ? 0 : nb++, mk_i32 = t_i32 ? 0 : nb++; if (!t_bool) t_bool = mk_bool; if (!t_i32) t_i32 = mk_i32;
    uint32_t mk_pin = p_in_i32 && !mk_i32 ? 0 : nb++, mk_ppb = p_priv_bool && !mk_bool ? 0 : nb++, mk_pu = p_uni_u32 ? 0 : nb++;
    if (mk_pin) p_in_i32 = mk_pin; if (mk_ppb) p_priv_bool = mk_ppb; if (mk_pu) p_uni_u32 = mk_pu;
    uint32_t mk_prim = prim_var ? 0 : nb++; if (!prim_var) prim_var = mk_prim;
    uint32_t rta = nb++, st = nb++, pst = nb++, cvar = nb++, c0 = nb++, c1 = nb++, gvar = nb++;
    if (!put_n(o, w, 5)) FAIL("out of memory");
    uint32_t cur = 0, cur_orig = 0; int in_fn = 0, in_main_entry = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *in = w + i;
        if (i == ep_at && !mk_prim) { if (!put_n(o, in, len)) FAIL("out of memory"); i += len; continue; }
        if (i == ep_at) {   // the PrimitiveId input joins the interface
            if (!put(o, (len + 1) << 16 | OpEntryPoint) || !put_n(o, in + 1, len - 1) || !put(o, prim_var)) FAIL("out of memory");
            i += len; continue;
        }
        if (i == first_annot) {
            uint32_t x[] = {4u << 16 | OpDecorate, rta, DecArrayStride, 4, 3u << 16 | OpDecorate, st, DecBufferBlock, 5u << 16 | OpMemberDecorate, st, 0, DecOffset, 0,
                            4u << 16 | OpDecorate, cvar, DecDescriptorSet, 0, 4u << 16 | OpDecorate, cvar, DecBinding, binding};
            if (!put_n(o, x, sizeof x / 4)) FAIL("out of memory");
            if (mk_prim) { uint32_t y[] = {4u << 16 | OpDecorate, mk_prim, DecBuiltIn, BIPrimitiveId}; if (!put_n(o, y, 4)) FAIL("out of memory"); }
        }
        if (i == first_fn) {
            if (mk_bool) { uint32_t x[] = {2u << 16 | OpTypeBool, mk_bool}; if (!put_n(o, x, 2)) FAIL("out of memory"); }
            if (mk_i32) { uint32_t x[] = {4u << 16 | OpTypeInt, mk_i32, 32, 1}; if (!put_n(o, x, 4)) FAIL("out of memory"); }
            if (mk_pin) { uint32_t x[] = {4u << 16 | OpTypePointer, mk_pin, SCInput, t_i32}; if (!put_n(o, x, 4)) FAIL("out of memory"); }
            if (mk_ppb) { uint32_t x[] = {4u << 16 | OpTypePointer, mk_ppb, SCPrivate, t_bool}; if (!put_n(o, x, 4)) FAIL("out of memory"); }
            if (mk_pu) { uint32_t x[] = {4u << 16 | OpTypePointer, mk_pu, SCUniform, t_u32}; if (!put_n(o, x, 4)) FAIL("out of memory"); }
            if (mk_prim) { uint32_t x[] = {4u << 16 | OpVariable, p_in_i32, mk_prim, SCInput}; if (!put_n(o, x, 4)) FAIL("out of memory"); }
            uint32_t x[] = {3u << 16 | OpTypeRuntimeArray, rta, t_u32, 3u << 16 | OpTypeStruct, st, rta, 4u << 16 | OpTypePointer, pst, SCUniform, st,
                            4u << 16 | OpVariable, pst, cvar, SCUniform, 4u << 16 | OpConstant, t_u32, c0, 0, 4u << 16 | OpConstant, t_u32, c1, 1,
                            4u << 16 | OpVariable, p_priv_bool, gvar, SCPrivate};
            if (!put_n(o, x, sizeof x / 4)) FAIL("out of memory");
        }
        if (op == OpFunction) { in_fn = 1; in_main_entry = w[i + 2] == main_fn ? 1 : 0; }
        else if (op == OpFunctionEnd) in_fn = 0;
        if (op == OpLabel) { cur = cur_orig = w[i + 1]; if (!put_n(o, in, len)) FAIL("out of memory"); i += len; continue; }
        if (in_main_entry == 1 && op != OpVariable && cur) {   // the claim, after the entry block's variables
            uint32_t pid = nb++, ptr = nb++, old = nb++, first = nb++;
            uint32_t x[] = {4u << 16 | OpLoad, t_i32, pid, prim_var, 6u << 16 | OpAccessChain, p_uni_u32, ptr, cvar, c0, pid,
                            7u << 16 | OpAtomicExchange, t_u32, old, ptr, c1, c0, c1, 5u << 16 | OpIEqual, t_bool, first, old, c0, 3u << 16 | OpStore, gvar, first};
            if (!put_n(o, x, sizeof x / 4)) FAIL("out of memory");
            in_main_entry = 2;
        }
        if (op == OpPhi && last) {   // a parent block that was split ends in its last piece
            if (!put_n(o, in, 3)) FAIL("out of memory");
            for (uint32_t k = 3; k + 1 < len; k += 2) { uint32_t par = in[k + 1]; if (!put(o, in[k]) || !put(o, par < bound && last[par] ? last[par] : par)) FAIL("out of memory"); }
            i += len; continue;
        }
        #define SC(id) ((id) < bound && ty[id] < bound && psc[ty[id]] ? psc[ty[id]] - 1 : 0u)
        int drop = 0, atomic = 0;
        if (in_fn && (op == OpStore || op == OpCopyMemory || op == OpCopyMemorySized || op == OpAtomicStore) && len >= 2 && sc_mem(SC(in[1]))) drop = 1;
        else if (in_fn && op == OpImageWrite) drop = 1;
        else if (in_fn && ((op >= OpAtomicExchange && op <= OpAtomicXor) || op == OpAtomicFMinEXT || op == OpAtomicFMaxEXT || op == OpAtomicFAddEXT) && len >= 4 && sc_mem(SC(in[3]))) atomic = 1;
        if (drop || atomic) {
            (*found)++;
            for (size_t j = i; j < nw;) { uint32_t oj = w[j] & 0xffff; if (oj == OpLoopMerge) FAIL("a memory write in a loop header block"); if (is_term(oj)) break; j += w[j] >> 16; }
            uint32_t g = nb++, a = nb++, l = nb++, fb = 0;
            if (atomic) {
                uint32_t sc = SC(in[3]);
                if ((op == OpAtomicCompareExchange || op == OpAtomicCompareExchangeWeak) && len >= 9) fb = in[8];
                else { fb = nb++;
                    if (sc == SCImage) { uint32_t x[] = {3u << 16 | OpUndef, in[1], fb}; if (!put_n(o, x, 3)) FAIL("out of memory"); }
                    else if (sc == SCPhysicalStorageBuffer) { uint32_t x[] = {6u << 16 | OpLoad, in[1], fb, in[3], 2, 4}; if (!put_n(o, x, 6)) FAIL("out of memory"); }   // Aligned 4
                    else { uint32_t x[] = {4u << 16 | OpLoad, in[1], fb, in[3]}; if (!put_n(o, x, 4)) FAIL("out of memory"); } }
            }
            uint32_t x[] = {4u << 16 | OpLoad, t_bool, g, gvar, 3u << 16 | OpSelectionMerge, l, 0, 4u << 16 | OpBranchConditional, g, a, l, 2u << 16 | OpLabel, a};
            if (!put_n(o, x, sizeof x / 4)) FAIL("out of memory");
            if (atomic) { uint32_t r = in[2]; if (!put(o, in[0]) || !put(o, in[1]) || !put(o, nb) || !put_n(o, in + 3, len - 3)) FAIL("out of memory");
                uint32_t ra = nb++, y[] = {2u << 16 | OpBranch, l, 2u << 16 | OpLabel, l, 7u << 16 | OpPhi, in[1], r, ra, a, fb, cur};
                if (!put_n(o, y, sizeof y / 4)) FAIL("out of memory"); }
            else { if (!put_n(o, in, len)) FAIL("out of memory"); uint32_t y[] = {2u << 16 | OpBranch, l, 2u << 16 | OpLabel, l}; if (!put_n(o, y, 4)) FAIL("out of memory"); }
            cur = l; if (rec && cur_orig < bound) rec[cur_orig] = l;
            i += len; continue;
        }
        #undef SC
        if (!put_n(o, in, len)) FAIL("out of memory");
        i += len;
    }
    o->w[3] = nb;
    free(psc); free(ty);
    return 0;
fail:
    free(psc); free(ty);
    return -1;
#undef FAIL
}
int vka_spv_gs_claim(const uint32_t *w, size_t nw, uint32_t binding, uint32_t **out, size_t *out_nw, char *err, size_t errn) {
    if (out) *out = NULL;
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return -1; }
    uint32_t *rec = calloc(w[3], 4); vec_t o = {0}; int found = 0;
    if (!rec) { snprintf(err, errn, "out of memory"); return -1; }
    if (claim_pass(w, nw, binding, NULL, rec, &o, &found, err, errn)) { free(rec); free(o.w); return -1; }
    if (found && out) {
        free(o.w); o = (vec_t){0}; int f2 = 0;
        if (claim_pass(w, nw, binding, rec, NULL, &o, &f2, err, errn)) { free(rec); free(o.w); return -1; }
        *out = o.w; *out_nw = o.n; o.w = NULL;
    }
    free(rec); free(o.w);
    return found;
}

// vka_spv_fout_retype: float colour outputs drawn into integer targets. On Maxwell / Ampere a colour output is a 32-bit register per component and the target's format decides
// how its bits are read: a pixel shader the translator types as float (its outputs computed with float instructions, or moved through float registers) still writes the bits
// it holds into a UINT / SINT target. Vulkan leaves a float output to an integer attachment undefined, and the library's MOD_UINT / MOD_UINT_MIXED variants exist only for
// shaders whose outputs come from integer bits or constants (vk_android_build.py ps_variants). So for a pipeline where a float output meets an integer attachment, the module's
// Output variables at those locations (a float or a float vector) become the unsigned / signed integer type of as many components, each store into one (whole, or a component
// through an access chain) stores the OpBitcast of its value, and each load of one is bit-cast back. The bits reach the target unchanged, as on the Switch.
// Mario Kart World's fragment dcb0504c844f1ecc (DrivePassShaderDefault, paired with task-less mesh programs: by their shape ShadingRateWrite) writes its UINT target 0 this way
enum { SCOutput = 3 };
uint32_t *vka_spv_fout_retype(const uint32_t *w, size_t nw, uint32_t umask, uint32_t smask, size_t *out_nw, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    uint32_t *cls = NULL, *loc = NULL, *ty = NULL; vec_t o = {0};   // cls[id]: 1 uint / 2 int, bit 4 the whole variable (else a component chain); ty: for each float type id its components (1..4), 0 none
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    uint32_t bound = w[3];
    if ((umask | smask) == 0 || (umask & smask)) { snprintf(err, errn, "no output, or an output both uint and int"); return NULL; }
    if (!(cls = calloc(bound, 4)) || !(loc = calloc(bound, 4)) || !(ty = calloc(bound, 4))) FAIL("out of memory");
    for (uint32_t i = 0; i < bound; i++) loc[i] = ~0u;
    uint32_t t_f32 = 0, t_int[2] = {0}, t_ivec[2][5] = {{0}}, p_out_int[2][5] = {{0}};   // [uint/int][components]; the existing types
    uint32_t *ptee = calloc(bound, 4); if (!ptee) FAIL("out of memory");                // Output pointer type → its pointee
    size_t first_fn = nw;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) { free(ptee); FAIL("bad instruction at word %zu", i); }
        if (op == OpDecorate && len >= 4 && w[i + 2] == DecLocation && w[i + 1] < bound) loc[w[i + 1]] = w[i + 3];
        else if (op == OpTypeFloat && len >= 3 && w[i + 2] == 32 && w[i + 1] < bound) { t_f32 = w[i + 1]; ty[t_f32] = 1; }
        else if (op == OpTypeInt && len >= 4 && w[i + 2] == 32) t_int[w[i + 3] ? 1 : 0] = w[i + 1];
        else if (op == OpTypeVector && len >= 4 && w[i + 3] >= 2 && w[i + 3] <= 4 && w[i + 1] < bound) {
            if (w[i + 2] == t_f32 && t_f32) ty[w[i + 1]] = w[i + 3];
            for (int c = 0; c < 2; c++) if (w[i + 2] == t_int[c] && t_int[c]) t_ivec[c][w[i + 3]] = w[i + 1];
        }
        else if (op == OpTypePointer && len >= 4 && w[i + 2] == SCOutput && w[i + 1] < bound) {
            ptee[w[i + 1]] = w[i + 3];
            for (int c = 0; c < 2; c++) { if (w[i + 3] == t_int[c] && t_int[c]) p_out_int[c][1] = w[i + 1]; for (int n = 2; n <= 4; n++) if (w[i + 3] == t_ivec[c][n] && t_ivec[c][n]) p_out_int[c][n] = w[i + 1]; }
        }
        else if (op == OpFunction && first_fn == nw) first_fn = i;
        i += len;
    }
    for (int c = 0; c < 2; c++) t_ivec[c][1] = t_int[c];
    // The output variables to retype: Location in a mask, a pointer to a float or float vector
    uint32_t moved[32], mcomp[32]; int nmoved = 0; uint32_t found = 0, need[2] = {0};   // need[c]: bit n = the integer type of n components (and its pointers) is used
    for (size_t i = 5; i < first_fn;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpVariable && len >= 4 && w[i + 3] == SCOutput && w[i + 1] < bound && w[i + 2] < bound) {
            uint32_t id = w[i + 2], l = loc[id], pt = ptee[w[i + 1]], n = pt < bound ? ty[pt] : 0;
            if (l < 32 && ((umask | smask) >> l & 1)) {
                if (!n) { free(ptee); FAIL("output %u is not a float or float vector", l); }
                if (len > 4) { free(ptee); FAIL("output %u has an initializer", l); }   // (the translator emits none; re-emitted without it, unwritten components would change)
                if (nmoved == 32) { free(ptee); FAIL("too many outputs"); }
                int c = umask >> l & 1 ? 0 : 1;
                cls[id] = (uint32_t)(c + 1) | 16; mcomp[nmoved] = n; moved[nmoved++] = id;
                found |= 1u << l; need[c] |= 1u << n | 2u;   // (the scalar for component chains)
            }
        }
        i += len;
    }
    free(ptee);
    if (found != (umask | smask)) FAIL("outputs %#x are not float Output variables", (umask | smask) & ~found);
    // New ids for the types the module lacks
    uint32_t nb = bound, mk_t[2][5] = {{0}}, mk_p[2][5] = {{0}};
    for (int c = 0; c < 2; c++) for (int n = 1; n <= 4; n++) if (need[c] >> n & 1) {
        if (!t_ivec[c][n]) t_ivec[c][n] = mk_t[c][n] = nb++;
        if (!p_out_int[c][n]) p_out_int[c][n] = mk_p[c][n] = nb++;
    }
    if ((need[0] && !t_ivec[0][1]) || (need[1] && !t_ivec[1][1])) FAIL("no scalar type");
    // Pass 2: copy, retyping (the new types and the moved variables go right before the first function, as in vka_spv_vin_retype)
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *in = w + i;
        if (i == first_fn) {
            for (int c = 0; c < 2; c++) {
                if (mk_t[c][1]) { uint32_t x[4] = {4u << 16 | OpTypeInt, mk_t[c][1], 32, (uint32_t)c}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
                for (int n = 2; n <= 4; n++) if (mk_t[c][n]) { uint32_t x[4] = {4u << 16 | OpTypeVector, mk_t[c][n], t_ivec[c][1], (uint32_t)n}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
                for (int n = 1; n <= 4; n++) if (mk_p[c][n]) { uint32_t x[4] = {4u << 16 | OpTypePointer, mk_p[c][n], SCOutput, t_ivec[c][n]}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
            }
            for (int k = 0; k < nmoved; k++) { uint32_t x[4] = {4u << 16 | OpVariable, p_out_int[(cls[moved[k]] & 3) - 1][mcomp[k]], moved[k], SCOutput}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
        }
        if (op == OpVariable && len >= 4 && w[i + 2] < bound && cls[w[i + 2]] && i < first_fn) { i += len; continue; }   // re-emitted above
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 4 && w[i + 3] < bound && cls[w[i + 3]]) {
            int c = (cls[w[i + 3]] & 3) - 1; uint32_t r = w[i + 2];
            if (r >= bound) FAIL("bad id");
            if (len != 5 || !(cls[w[i + 3]] & 16)) FAIL("an access chain of %u indexes into a retyped output", len - 4);
            cls[r] = (uint32_t)(c + 1);   // a component: pointer to the integer scalar
            if (!put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len + 1] = p_out_int[c][1];
            i += len; continue;
        }
        if (op == OpStore && len >= 3 && w[i + 1] < bound && cls[w[i + 1]]) {
            uint32_t p = w[i + 1], c = (cls[p] & 3) - 1, n = 1;
            if (cls[p] & 16) { for (int k = 0; k < nmoved; k++) if (moved[k] == p) n = mcomp[k]; }
            uint32_t tmp = nb++;
            uint32_t x[4] = {4u << 16 | OpBitcast, t_ivec[c][n], tmp, w[i + 2]}; if (!put_n(&o, x, 4)) FAIL("out of memory");
            if (!put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len + 2] = tmp;
            i += len; continue;
        }
        if (op == OpLoad && len >= 4 && w[i + 3] < bound && cls[w[i + 3]]) {
            uint32_t p = w[i + 3], c = (cls[p] & 3) - 1, n = 1, ft = w[i + 1], r = w[i + 2], tmp = nb++;
            if (cls[p] & 16) { for (int k = 0; k < nmoved; k++) if (moved[k] == p) n = mcomp[k]; }
            if (!put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len + 1] = t_ivec[c][n]; o.w[o.n - len + 2] = tmp;
            uint32_t x[4] = {4u << 16 | OpBitcast, ft, r, tmp}; if (!put_n(&o, x, 4)) FAIL("out of memory");
            i += len; continue;
        }
        if (op != OpName && op != OpMemberName && op != OpEntryPoint && op != OpDecorate && op != OpMemberDecorate && op != OpDecorateId && op != OpDecorateString && op != OpMemberDecorateString
            && i >= first_fn)
            for (uint32_t k = 1; k < len; k++) if (!(op == OpExtInst && k == 4) && w[i + k] < bound && cls[w[i + k]]) FAIL("opcode %u uses a retyped output (id %u)", op, w[i + k]);
        if (!put_n(&o, in, len)) FAIL("out of memory");
        i += len;
    }
    o.w[3] = nb;
    free(cls); free(loc); free(ty);
    *out_nw = o.n; return o.w;
fail:
    free(cls); free(loc); free(ty); free(o.w);
    return NULL;
#undef FAIL
}

// vka_spv_spec_freeze: Qualcomm's Adreno 840 driver (Vulkan 1.4, driver 2150932524) reads SubgroupLocalInvocationId as 0 in every invocation of a compute or mesh shader
// whose module has a specialization constant (any SpecId, used or not, with or without VkSpecializationInfo), and the subgroup masks derived from it (Eq/Ge/Gt/Le/Lt) as
// those of lane 0; the subgroup operations themselves (shuffle, ballot, scans) still use the real lanes, and pixel shaders are not affected. Such a module with its
// specialization constants made plain constants reads its lanes right: SpecId spec_id takes value (a bool one: nonzero is true), the others keep their defaults, and the SpecId
// decorations are dropped. A malloc'd copy (*out_nw words); NULL when the module reads no lane built-in or has no SpecId (nothing to do), or has a specialization constant
// composite or operation (not folded here)
uint32_t *vka_spv_spec_freeze(const uint32_t *w, size_t nw, uint32_t spec_id, uint32_t value, size_t *out_nw) {
    if (nw < 5 || w[0] != 0x07230203) return NULL;
    enum { MAXSPEC = 16 }; uint32_t sid[MAXSPEC], sval[MAXSPEC]; int ns = 0, lane = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) return NULL;
        if (op == OpDecorate && len >= 4 && w[i + 2] == DecSpecId) { if (ns == MAXSPEC) return NULL; sid[ns] = w[i + 1]; sval[ns++] = w[i + 3]; }
        else if (op == OpDecorate && len >= 4 && w[i + 2] == DecBuiltIn && (w[i + 3] == BISubgroupLocalInvocationId || (w[i + 3] >= BIEq && w[i + 3] <= BILt))) lane = 1;
        else if (op == OpSpecConstantComposite || op == OpSpecConstantOp) return NULL;
        i += len;
    }
    if (!lane || !ns) return NULL;
    uint32_t *o = malloc(nw * 4); if (!o) return NULL;
    size_t n = 0; memcpy(o, w, 5 * 4); n = 5;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpDecorate && len >= 4 && w[i + 2] == DecSpecId) { i += len; continue; }
        memcpy(o + n, w + i, len * 4);
        if ((op == OpSpecConstantTrue || op == OpSpecConstantFalse || op == OpSpecConstant) && len >= 3) {
            int k = 0; while (k < ns && sid[k] != w[i + 2]) k++;
            int mine = k < ns && sval[k] == spec_id;
            if (op == OpSpecConstant) { o[n] = len << 16 | OpConstant; if (mine && len == 4) o[n + 3] = value; }
            else o[n] = len << 16 | (mine ? (value ? OpConstantTrue : OpConstantFalse) : op == OpSpecConstantTrue ? OpConstantTrue : OpConstantFalse);
        }
        n += len; i += len;
    }
    *out_nw = n; return o;
}

// vka_spv_img_retype: shader images and textures the translator types as float, bound to textures of an integer format. On Maxwell / Ampere a formatted surface access
// (SULD.P / SUST.P) and a texture fetch move 32-bit registers, and the bound texture's format decides how their bits are read and written: a float typed shader that packs RGB9E5
// or R11G11B10 texels into integer bits and stores them through an R32_UINT texture view writes those bits (Ocarina of Time's agl_ndsr_vr_light compute shader a335c1db6270c355),
// and one that samples an R16G16_UINT, R32_UINT or RGBA8_UINT view gets the integers in its registers. The translator knows an image's format and a texture's class only from
// the shader facts, and without them (no PC pairing) it declares every formatted image a float image of unknown format and every texture a float texture. Vulkan leaves another
// class than the view's undefined, and a float view of the same size in its place (vka_tex.c class_twin) converts: an R16G16 or R8G8B8A8 one as floats or normalized values,
// and even an R32 float view may flush the bits that make a denormal or NaN. So for a pipeline that binds integer textures there, the module's UniformConstant image and
// sampled image variables at set 0 bindings base + n (n in umask / smask) become images of uint / int sampled type, each read, fetch, sample or gather is bit-cast back to
// the float vector the body expects and each texel written is the bit-cast of its float vector: the bits pass unchanged, as on the Switch. Taken: non-arrayed bindings of an
// unknown-format float storage image, a float sampled image or a combined float image and sampler (not a depth image), and fixed descriptor arrays of buffer textures of one numeric class; any other use of them (a depth comparison, a sparse
// read, an atomic through a texel pointer, a copy, a call argument) refuses the module
enum { OpConstantNull = 46, OpTypeImage = 25, OpTypeSampledImage = 27, OpTypeArray = 28, OpSampledImage = 86, OpImageSampleImplicitLod = 87, OpImageSampleExplicitLod = 88,
       OpImageSampleProjImplicitLod = 91, OpImageSampleProjExplicitLod = 92, OpImageFetch = 95, OpImageGather = 96, OpImageRead = 98, OpImage = 100,
       OpImageQuerySizeLod = 103, OpImageQuerySize = 104, OpImageQueryLod = 105, OpImageQueryLevels = 106, OpImageQuerySamples = 107, SCUniformConstant = 0 };
static int texel_read_op(uint32_t op) {   // a read whose result is the texel vector (operand 3 the image or sampled image)
    return op == OpImageSampleImplicitLod || op == OpImageSampleExplicitLod || op == OpImageSampleProjImplicitLod || op == OpImageSampleProjExplicitLod
        || op == OpImageFetch || op == OpImageGather || op == OpImageRead;
}
// site (or NULL): per id, 1 uint / 2 int: an access chain into an image array whose element is used as that class. The array keeps its variable for the other chains; these go
// through a second variable of the same set and binding, whose element is the integer twin (Vulkan lets variables share a binding)
static uint32_t *img_retype(const uint32_t *w, size_t nw, uint32_t base, uint64_t umask, uint64_t smask, uint8_t *site, size_t *out_nw, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    uint32_t *cls = NULL, *bind = NULL, *set = NULL, *ty = NULL, *rt = NULL, *ptee = NULL, *si_of = NULL, *limg = NULL, *arr = NULL, *vty = NULL; vec_t o = {0};
    enum { MAXAL = 16 }; struct { uint32_t var, id, len; int m, c; } al[MAXAL]; int nal = 0;
    // cls[id]: 1 uint / 2 int (bit 4: a retyped variable, else a loaded image; bit 5: a sampled image, bit 6: a descriptor array variable); ty[id]: components of a float scalar / vector type; rt[id]: an id's
    // result type; si_of[id]: the image type of sampled image type id
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    uint32_t bound = w[3];
    if ((!site && (umask | smask) == 0) || (umask & smask)) { snprintf(err, errn, "no image, or an image both uint and int"); return NULL; }
    if (!(cls = calloc(bound, 4)) || !(bind = calloc(bound, 4)) || !(set = calloc(bound, 4)) || !(ty = calloc(bound, 4)) || !(rt = calloc(bound, 4)) || !(ptee = calloc(bound, 4))
        || !(si_of = calloc(bound, 4)) || !(limg = calloc(bound, 4)) || !(arr = calloc(bound, 8)) || !(vty = calloc(bound, 4))) FAIL("out of memory");
    for (uint32_t i = 0; i < bound; i++) bind[i] = set[i] = ~0u;
    enum { MAXIMG = 16 };
    struct { uint32_t f[8]; } img[MAXIMG]; uint32_t img_id[MAXIMG]; int nimg = 0;   // every OpTypeImage: its 8 operand words after the result (sampled type .. format)
    uint32_t t_f32 = 0, t_int[2] = {0}, t_ivec[2][5] = {{0}};
    size_t first_fn = nw;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) FAIL("bad instruction at word %zu", i);
        if (op == OpDecorate && len >= 4 && w[i + 1] < bound) { if (w[i + 2] == DecBinding) bind[w[i + 1]] = w[i + 3]; else if (w[i + 2] == DecDescriptorSet) set[w[i + 1]] = w[i + 3]; }
        else if (op == OpTypeFloat && len >= 3 && w[i + 2] == 32 && w[i + 1] < bound) { t_f32 = w[i + 1]; ty[t_f32] = 1; }
        else if (op == OpTypeInt && len >= 4 && w[i + 2] == 32) t_int[w[i + 3] ? 1 : 0] = w[i + 1];
        else if (op == OpTypeVector && len >= 4 && w[i + 3] >= 2 && w[i + 3] <= 4 && w[i + 1] < bound) {
            if (w[i + 2] == t_f32 && t_f32) ty[w[i + 1]] = w[i + 3];
            for (int c = 0; c < 2; c++) if (w[i + 2] == t_int[c] && t_int[c]) t_ivec[c][w[i + 3]] = w[i + 1];
        }
        else if (op == OpTypeImage && len >= 9 && w[i + 1] < bound) { if (nimg == MAXIMG) FAIL("more than %d image types", MAXIMG); img_id[nimg] = w[i + 1]; memset(img[nimg].f, 0, 32); memcpy(img[nimg].f, w + i + 2, 7 * 4); nimg++; }
        else if (op == OpTypeSampledImage && len >= 3 && w[i + 1] < bound) si_of[w[i + 1]] = w[i + 2];
        else if (op == OpTypePointer && len >= 4 && w[i + 2] == SCUniformConstant && w[i + 1] < bound) ptee[w[i + 1]] = w[i + 3];
        else if (op == OpTypeArray && len == 4 && w[i + 1] < bound) { arr[2 * w[i + 1]] = w[i + 2]; arr[2 * w[i + 1] + 1] = w[i + 3]; }
        else if (op == 29 && len == 3 && w[i + 1] < bound) arr[2 * w[i + 1]] = w[i + 2];   // OpTypeRuntimeArray: no length
        else if (op == OpVariable && len >= 4 && w[i + 2] < bound && w[i + 3] == SCUniformConstant) vty[w[i + 2]] = w[i + 1];
        else if (op == OpFunction && first_fn == nw) first_fn = i;
        if ((i >= first_fn || op == OpConstant || op == OpConstantComposite || op == OpConstantNull || op == OpUndef) && len >= 3 && w[i + 1] < bound && w[i + 2] < bound
            && op != OpStore && op != OpImageWrite && op != OpDecorate && op != OpName && op != OpFunction) rt[w[i + 2]] = w[i + 1];
        i += len;
    }
    for (int c = 0; c < 2; c++) t_ivec[c][1] = t_int[c];
    // The variables to retype: set 0, binding base + n of a mask, a pointer to a float, non-arrayed, unknown-format storage image (Sampled 2), a float sampled image (Sampled 1)
    // or a sampled image type of one (a combined image and sampler)
    enum { MAXV = 64 };
    uint32_t vid[MAXV], vimg[MAXV], length[MAXV]; int nv = 0; uint64_t found = 0;
    for (size_t i = 5; i < first_fn;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpVariable && len >= 4 && w[i + 3] == SCUniformConstant && w[i + 2] < bound && w[i + 1] < bound) {
            uint32_t id = w[i + 2], b = bind[id];
            if (set[id] == 0 && b >= base && b - base < 64 && ((umask | smask) >> (b - base) & 1)) {
                uint32_t pt = ptee[w[i + 1]], count = 0;
                int k, comb;
                for (;;) {
                    comb = pt < bound && si_of[pt];
                    if (comb) pt = si_of[pt];
                    for (k = 0; k < nimg && img_id[k] != pt; k++) {}
                    if (k < nimg) break;
                    if (count) FAIL("binding %u is not an array of images", b);
                    for (size_t j = 5; j < first_fn; j += w[j] >> 16) {
                        if (w[j] == ((4u << 16) | OpTypeArray) && w[j + 1] == pt) {
                            pt = w[j + 2]; count = w[j + 3]; break;
                        }
                    }
                    if (!count) FAIL("binding %u is not an image or a fixed descriptor array", b);
                }
                const uint32_t *f = img[k].f;   // sampled type, dim, depth, arrayed, ms, sampled, format
                int storage = f[5] == 2 && f[6] == 0 && !comb, sampled = f[5] == 1 && f[2] != 1;
                if (f[0] != t_f32 || !(storage || sampled)) FAIL("binding %u is not a float storage image of unknown format or a float texture", b);
                if (count && f[1] != 5) FAIL("binding %u is an array of non-buffer images", b);
                if (nv == MAXV) FAIL("too many images");
                int c = umask >> (b - base) & 1 ? 0 : 1;
                cls[id] = (uint32_t)(c + 1) | 16 | (comb ? 32 : 0) | (count ? 64 : 0);
                limg[id] = (uint32_t)k + 1; length[nv] = count; vid[nv] = id; vimg[nv++] = (uint32_t)k;
                found |= 1ull << (b - base);
            }
        }
        i += len;
    }
    if (found != (umask | smask)) FAIL("bindings %#llx are not image or texture variables", (unsigned long long)((umask | smask) & ~found));
    // New ids: the integer scalar / vector types the module lacks, an integer twin of each image type taken (or the existing one), its sampled image type (for a texture),
    // and pointers to them
    uint32_t nb = bound, mk_t[2][5] = {{0}}, need[2] = {0};
    for (int k = 0; k < nv; k++) need[(cls[vid[k]] & 3) - 1] = 1;
    for (size_t i = first_fn; site && i < nw; i += w[i] >> 16) {   // the second variables: one a pool variable and class
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16, dst = len == 5 && w[i + 2] < bound ? w[i + 2] : 0, v = dst && w[i + 3] < bound ? w[i + 3] : 0;
        if ((op != OpAccessChain && op != OpInBoundsAccessChain) || !v || !site[dst]) continue;
        uint32_t at = vty[v] < bound ? ptee[vty[v]] : 0, el = at < bound ? arr[2 * at] : 0; int m = 0, k = 0, c = site[dst] - 1;
        while (m < nimg && img_id[m] != el) m++;
        const uint32_t *f = m < nimg ? img[m].f : NULL;
        if (!f || f[0] != t_f32 || !((f[5] == 2 && f[6] == 0) || (f[5] == 1 && f[2] != 1))) { site[dst] = 0; continue; }   // (typed already, a depth comparison, or no image: left as it is)
        while (k < nal && (al[k].var != v || al[k].c != c)) k++;
        if (k == nal) { if (nal == MAXAL) FAIL("too many image pools"); al[k].var = v; al[k].id = nb++; al[k].len = arr[2 * at + 1]; al[k].m = m; al[k].c = c; nal++; }
        need[c] = 1;
    }
    if (site && !nv && !nal) { err[0] = 0; goto fail; }   // nothing to do
    for (int c = 0; c < 2; c++) if (need[c]) for (int n = 1; n <= 4; n++) if (!t_ivec[c][n]) t_ivec[c][n] = mk_t[c][n] = nb++;
    uint32_t twin[MAXIMG][2] = {{0}}, mk_twin[MAXIMG][2] = {{0}}, ptwin[MAXIMG][2] = {{0}}, mk_ptwin[MAXIMG][2] = {{0}};
    uint32_t stwin[MAXIMG][2] = {{0}}, mk_stwin[MAXIMG][2] = {{0}}, pstwin[MAXIMG][2] = {{0}}, mk_pstwin[MAXIMG][2] = {{0}};
    for (int k = 0; k < nv + nal; k++) {
        int c = k < nv ? (int)(cls[vid[k]] & 3) - 1 : al[k - nv].c, m = k < nv ? (int)vimg[k] : al[k - nv].m, comb = k < nv && (cls[vid[k]] & 32) != 0;
        if (!twin[m][c]) {
            for (int j = 0; j < nimg; j++) if (img[j].f[0] == t_int[c] && t_int[c] && !memcmp(img[j].f + 1, img[m].f + 1, 6 * 4)) twin[m][c] = img_id[j];
            if (!twin[m][c]) twin[m][c] = mk_twin[m][c] = nb++;
            if (img[m].f[5] == 1) {   // a texture: its sampled image type (OpSampledImage of a separate one makes it too)
                for (uint32_t x = 0; x < bound && !mk_twin[m][c] && !stwin[m][c]; x++) if (si_of[x] == twin[m][c]) stwin[m][c] = x;
                if (!stwin[m][c]) stwin[m][c] = mk_stwin[m][c] = nb++;
            }
        }
        uint32_t (*pt)[2] = comb ? pstwin : ptwin, (*mk)[2] = comb ? mk_pstwin : mk_ptwin, pointee = comb ? stwin[m][c] : twin[m][c];
        if (pt[m][c]) continue;
        for (uint32_t p = 0; p < bound && !pt[m][c]; p++) if (ptee[p] == pointee && pointee < bound) pt[m][c] = p;
        if (!pt[m][c]) pt[m][c] = mk[m][c] = nb++;
    }
    // Pass 2: copy, retyping (the new types and the moved variables go right before the first function)
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *in = w + i;
        if (i == first_fn) {
            for (int c = 0; c < 2; c++) {
                if (mk_t[c][1]) { uint32_t x[4] = {4u << 16 | OpTypeInt, mk_t[c][1], 32, (uint32_t)c}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
                for (int n = 2; n <= 4; n++) if (mk_t[c][n]) { uint32_t x[4] = {4u << 16 | OpTypeVector, mk_t[c][n], t_ivec[c][1], (uint32_t)n}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
            }
            for (int m = 0; m < nimg; m++) for (int c = 0; c < 2; c++) {
                if (mk_twin[m][c]) { uint32_t x[9] = {9u << 16 | OpTypeImage, mk_twin[m][c], t_ivec[c][1]}; memcpy(x + 3, img[m].f + 1, 6 * 4); if (!put_n(&o, x, 9)) FAIL("out of memory"); }
                if (mk_stwin[m][c]) { uint32_t x[3] = {3u << 16 | OpTypeSampledImage, mk_stwin[m][c], twin[m][c]}; if (!put_n(&o, x, 3)) FAIL("out of memory"); }
                if (mk_ptwin[m][c]) { uint32_t x[4] = {4u << 16 | OpTypePointer, mk_ptwin[m][c], SCUniformConstant, twin[m][c]}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
                if (mk_pstwin[m][c]) { uint32_t x[4] = {4u << 16 | OpTypePointer, mk_pstwin[m][c], SCUniformConstant, stwin[m][c]}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
            }
            for (int k = 0; k < nv; k++) {
                uint32_t v = vid[k], m = vimg[k], c = (cls[v] & 3) - 1;
                uint32_t ptr = cls[v] & 32 ? pstwin[m][c] : ptwin[m][c];
                if (length[k]) {
                    uint32_t arr = nb++; ptr = nb++;
                    uint32_t types[] = {4u << 16 | OpTypeArray, arr, cls[v] & 32 ? stwin[m][c] : twin[m][c], length[k],
                                        4u << 16 | OpTypePointer, ptr, SCUniformConstant, arr};
                    if (!put_n(&o, types, 8)) FAIL("out of memory");
                }
                uint32_t x[] = {4u << 16 | OpVariable, ptr, v, SCUniformConstant};
                if (!put_n(&o, x, 4)) FAIL("out of memory");
            }
            for (int k = 0; k < nal; k++) {
                uint32_t ta = nb++, tp = nb++, x[] = {al[k].len ? 4u << 16 | OpTypeArray : 3u << 16 | 29, ta, twin[al[k].m][al[k].c], al[k].len}, y[] = {4u << 16 | OpTypePointer, tp, SCUniformConstant, ta, 4u << 16 | OpVariable, tp, al[k].id, SCUniformConstant};
                if (!put_n(&o, x, al[k].len ? 4 : 3) || !put_n(&o, y, 8)) FAIL("out of memory");
            }
        }
        if (nal && op == OpEntryPoint && w[1] >= 0x00010400) {   // (from SPIR-V 1.4 on the interface lists every module variable)
            if (!put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len] = (len + (uint32_t)nal) << 16 | OpEntryPoint;
            for (int k = 0; k < nal; k++) if (!put(&o, al[k].id)) FAIL("out of memory");
            i += len; continue;
        }
        if (nal && op == OpDecorate && len >= 3) {   // the second variable has the first one's set, binding and access
            if (!put_n(&o, in, len)) FAIL("out of memory");
            for (int k = 0; k < nal; k++) if (al[k].var == w[i + 1]) { if (!put_n(&o, in, len)) FAIL("out of memory"); o.w[o.n - len + 1] = al[k].id; }
            i += len; continue;
        }
        if (nal && (op == OpAccessChain || op == OpInBoundsAccessChain) && len == 5 && w[i + 2] < bound && site[w[i + 2]]) {
            int k = 0, c = site[w[i + 2]] - 1; while (k < nal && (al[k].var != w[i + 3] || al[k].c != c)) k++;
            if (k == nal) FAIL("no second variable for the chain %u", w[i + 2]);
            cls[w[i + 2]] = (uint32_t)(c + 1) | 16; limg[w[i + 2]] = (uint32_t)al[k].m + 1;
            if (!put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len + 1] = ptwin[al[k].m][c]; o.w[o.n - len + 3] = al[k].id;
            i += len; continue;
        }
        if (op == OpVariable && len >= 4 && w[i + 2] < bound && cls[w[i + 2]] && i < first_fn) { i += len; continue; }   // re-emitted above
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len == 5 && w[i + 3] < bound && (cls[w[i + 3]] & 64) && w[i + 2] < bound) {
            uint32_t v = w[i + 3], dst = w[i + 2], c = (cls[v] & 3) - 1, m = limg[v] - 1;
            limg[dst] = limg[v]; cls[dst] = cls[v] & ~64u;
            if (!put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len + 1] = cls[v] & 32 ? pstwin[m][c] : ptwin[m][c];
            i += len; continue;
        }
        if (op == OpLoad && len >= 4 && w[i + 3] < bound && (cls[w[i + 3]] & 16) && w[i + 2] < bound) {
            uint32_t v = w[i + 3], c = (cls[v] & 3) - 1, m = limg[v] - 1;
            if (cls[v] & 64) FAIL("load of a whole descriptor array");
            cls[w[i + 2]] = (c + 1) | (cls[v] & 32); limg[w[i + 2]] = limg[v];
            if (!put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len + 1] = cls[v] & 32 ? stwin[m][c] : twin[m][c];
            i += len; continue;
        }
        if ((op == OpSampledImage || op == OpImage) && len >= 4 && w[i + 3] < bound && cls[w[i + 3]] && w[i + 2] < bound) {   // a texture and a sampler combined, or the image of a combined one
            uint32_t x3 = w[i + 3], c = (cls[x3] & 3) - 1, m = limg[x3] - 1;
            if (!limg[x3] || (op == OpSampledImage) == ((cls[x3] & 32) != 0)) FAIL("opcode %u on a retyped image of the other kind (id %u)", op, x3);
            if (op == OpSampledImage && !stwin[m][c]) FAIL("a storage image combined with a sampler (id %u)", x3);
            cls[w[i + 2]] = (c + 1) | (op == OpSampledImage ? 32 : 0); limg[w[i + 2]] = m + 1;
            if (!put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len + 1] = op == OpSampledImage ? stwin[m][c] : twin[m][c];
            i += len; continue;
        }
        if (texel_read_op(op) && len >= 5 && w[i + 3] < bound && cls[w[i + 3]]) {
            uint32_t c = (cls[w[i + 3]] & 3) - 1, ft = w[i + 1], r = w[i + 2], n = ft < bound ? ty[ft] : 0, tmp = nb++;
            if (!n) FAIL("a read of a retyped image into a non-float type %u", ft);
            if (!put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len + 1] = t_ivec[c][n]; o.w[o.n - len + 2] = tmp;
            uint32_t x[4] = {4u << 16 | OpBitcast, ft, r, tmp}; if (!put_n(&o, x, 4)) FAIL("out of memory");
            i += len; continue;
        }
        if (op == OpImageWrite && len >= 4 && w[i + 1] < bound && cls[w[i + 1]]) {
            uint32_t c = (cls[w[i + 1]] & 3) - 1, tx = w[i + 3], ft = tx < bound ? rt[tx] : 0, n = ft && ft < bound ? ty[ft] : 0, tmp = nb++;
            if (!n) FAIL("a write of a non-float texel (id %u) into a retyped image", tx);
            uint32_t x[4] = {4u << 16 | OpBitcast, t_ivec[c][n], tmp, tx}; if (!put_n(&o, x, 4)) FAIL("out of memory");
            if (!put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len + 3] = tmp;
            i += len; continue;
        }
        int query = op == OpImageQuerySize || op == OpImageQuerySizeLod || op == OpImageQueryLevels || op == OpImageQuerySamples || op == OpImageQueryLod;   // (the image operand only: their results are integers, or the LOD)
        if (!query && op != OpName && op != OpMemberName && op != OpEntryPoint && op != OpDecorate && op != OpMemberDecorate && op != OpDecorateId && op != OpDecorateString
            && op != OpMemberDecorateString && i >= first_fn)
            for (uint32_t k = 1; k < len; k++) if (!(op == OpExtInst && k == 4) && w[i + k] < bound && cls[w[i + k]]) FAIL("opcode %u uses a retyped image (id %u)", op, w[i + k]);
        if (!put_n(&o, in, len)) FAIL("out of memory");
        i += len;
    }
    o.w[3] = nb;
    free(cls); free(bind); free(set); free(ty); free(rt); free(ptee); free(si_of); free(limg); free(arr); free(vty);
    *out_nw = o.n; return o.w;
fail:
    free(cls); free(bind); free(set); free(ty); free(rt); free(ptee); free(si_of); free(limg); free(arr); free(vty); free(o.w);
    return NULL;
#undef FAIL
}
uint32_t *vka_spv_img_retype(const uint32_t *w, size_t nw, uint32_t base, uint64_t umask, uint64_t smask, size_t *out_nw, char *err, size_t errn) { return img_retype(w, nw, base, umask, smask, NULL, out_nw, err, errn); }

// vka_spv_instance: an instanced variant of a vertex or pixel shader (vka_draw.c's instanced runs, DM_VK_INSTANCE). Draws that repeat one mesh with only one uniform
// block's offset changed become one instanced draw: every read of the block at `binding` (the translator's vec4 data[4096] constant buffer) goes to data[i + d],
// d (vec4 units) a uint vertex input at location `loc`, fed per instance by the replay, and passed on as a flat uint output at the same location; in the pixel shader a
// flat uint input at `loc`. Checked against a Python reference built on SPIRV-Tools (for Donkey Kong Bananza's 14 most used
// pairs both give the same module byte for byte once reassembled, and spirv-val accepts it), made at pipeline time. Where a read of the block could not be moved (a chain with one index, a load of the whole
// block, the block handed to a function) this refuses the shader instead
enum { OpTypeVoid = 19, OpTypeForwardPointerX = 39, OpFunctionCall = 57, OpIAdd = 128, DecFlat = 14, BIInstanceIndex = 43 };
static int no_result(uint32_t op) {   // function-body instructions without a result type (the rest carry [type, result] in words 1-2)
    return op == OpStore || op == OpBranch || op == OpBranchConditional || op == OpSwitch || op == OpReturn || op == OpReturnValue || op == OpKill || op == OpUnreachable
        || op == OpSelectionMerge || op == OpLoopMerge || op == OpLabel || op == OpCopyMemory || op == OpCopyMemorySized || op == OpImageWrite || op == OpAtomicStore
        || op == OpTerminateInvocation || op == OpFunctionEnd || op == 224 || op == 225 || op == 8 || op == 317 || op == 5380 || op == 218 || op == 219;
}
uint32_t *vka_spv_instance(const uint32_t *w, size_t nw, uint32_t binding, uint32_t loc, size_t *out_nw, char *err, size_t errn) {
#undef FAIL
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    uint32_t *type_of = NULL; vec_t o = {0};
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    uint32_t bound = w[3];
    if (!(type_of = calloc(bound, 4))) { snprintf(err, errn, "out of memory"); return NULL; }
    // Pass 1: the stage and entry point, the block's variable, the int types, the places the additions go, the result type of every value an index can be
    int model = -1; uint32_t entry = 0, var = 0, t_u = 0, t_s = 0;
    size_t first_type = 0, first_dec = 0, first_fn = 0, last_gvar = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) FAIL("bad instruction at word %zu", i);
        if (op == OpEntryPoint && model < 0 && len >= 3) { model = (int)w[i + 1]; entry = w[i + 2]; }
        else if (op == OpDecorate && len >= 4 && w[i + 2] == DecBinding && w[i + 3] == binding) var = w[i + 1];
        else if (op == OpDecorate && len >= 4 && w[i + 2] == DecLocation && w[i + 3] == loc) FAIL("location %u is taken", loc);
        else if (op == OpDecorate && len >= 4 && w[i + 2] == DecBuiltIn && w[i + 3] == BIInstanceIndex) FAIL("the shader reads its instance index");
        else if (op == OpTypeInt && len >= 4 && w[i + 2] == 32) { if (w[i + 3] && !t_s) t_s = w[i + 1]; else if (!w[i + 3] && !t_u) t_u = w[i + 1]; }
        if (op == OpDecorate && !first_dec) first_dec = i;
        if (op >= OpTypeVoid && op < OpTypeForwardPointerX && !first_type) first_type = i;
        if (op == OpFunction && !first_fn) first_fn = i;
        if (op == OpVariable && !first_fn) last_gvar = i;
        if ((op == OpConstant || op == OpSpecConstant) && len >= 3 && w[i + 2] < bound) type_of[w[i + 2]] = w[i + 1];
        else if (first_fn && op != OpFunction && !no_result(op) && len >= 3 && w[i + 2] < bound) type_of[w[i + 2]] = w[i + 1];
        i += len;
    }
    if (model != 0 && model != 4) FAIL("only vertex and pixel shaders (execution model %d)", model);
    if (!var) FAIL("no variable at binding %u", binding);
    if (!first_type || !first_dec || !first_fn || !last_gvar) FAIL("no types, decorations, functions or global variables");
    // New ids in the tool's order: uint (when missing), the Input pointer, the input; for a vertex shader the Output pointer and the output
    uint32_t nid = bound, u_new = 0;
    if (!t_u) t_u = u_new = nid++;
    uint32_t p_in = nid++, v_in = nid++, p_out = 0, v_out = 0;
    if (model == 0) { p_out = nid++; v_out = nid++; }
    // Pass 2: the module with the additions; per function the input loaded once (after the entry block's variables) and every chain into the block moved by it
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    int in_fn = 0, need_load = 0; uint32_t fn = 0, ld = 0, ldi = 0, moved = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (i == first_dec) {
            uint32_t d[] = {4u << 16 | OpDecorate, v_in, DecLocation, loc, 3u << 16 | OpDecorate, v_in, DecFlat};
            if (model == 0) { uint32_t dv[] = {4u << 16 | OpDecorate, v_in, DecLocation, loc, 4u << 16 | OpDecorate, v_out, DecLocation, loc, 3u << 16 | OpDecorate, v_out, DecFlat};
                              if (!put_n(&o, dv, 11)) FAIL("out of memory"); }
            else if (!put_n(&o, d, 7)) FAIL("out of memory");
        }
        if (op == OpFunction) { in_fn = 1; fn = w[i + 2]; need_load = 0; if (!put_n(&o, w + i, len)) FAIL("out of memory"); i += len; continue; }
        if (op == OpLabel && in_fn && !need_load && !ld) { need_load = 1; if (!put_n(&o, w + i, len)) FAIL("out of memory"); i += len; continue; }
        if (in_fn && need_load == 1 && op != OpVariable) {   // the entry block's loads, after its variables
            ld = nid++; ldi = t_s ? nid++ : 0;
            uint32_t l[] = {4u << 16 | OpLoad, t_u, ld, v_in}; if (!put_n(&o, l, 4)) FAIL("out of memory");
            if (ldi) { uint32_t b[] = {4u << 16 | OpBitcast, t_s, ldi, ld}; if (!put_n(&o, b, 4)) FAIL("out of memory"); }
            if (v_out && fn == entry) { uint32_t s[] = {3u << 16 | OpStore, v_out, ld}; if (!put_n(&o, s, 3)) FAIL("out of memory"); }
            need_load = 2;
        }
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 4 && w[i + 3] == var) {
            if (len < 6) FAIL("a chain into the block with one index");
            uint32_t idx = w[i + 5], it = idx < bound ? type_of[idx] : 0, add = nid++;
            if (it != t_u && !(it == t_s && t_s)) FAIL("an index of a type other than a 32-bit int");
            uint32_t a[] = {5u << 16 | OpIAdd, it, add, idx, it == t_u ? ld : ldi}; if (!put_n(&o, a, 5)) FAIL("out of memory");
            size_t at = o.n; if (!put_n(&o, w + i, len)) FAIL("out of memory");
            o.w[at + 5] = add; moved++; i += len; continue;
        }
        if ((op == OpLoad && len >= 4 && w[i + 3] == var) || (op == OpStore && len >= 3 && w[i + 1] == var) || (op == OpCopyObject && len >= 4 && w[i + 3] == var)
            || ((op == OpPtrAccessChain || op == OpInBoundsPtrAccessChain) && len >= 4 && w[i + 3] == var)) FAIL("the block used other than through chains");
        if (op == OpFunctionCall) for (uint32_t k = 4; k < len; k++) if (w[i + k] == var) FAIL("the block handed to a function");
        if (op == OpFunctionEnd) { in_fn = 0; ld = ldi = 0; }
        if (op == OpEntryPoint) {   // the interface gets the new variables
            size_t at = o.n; if (!put_n(&o, w + i, len) || !put(&o, v_in) || (v_out && !put(&o, v_out))) FAIL("out of memory");
            o.w[at] = (len + 1 + (v_out != 0)) << 16 | OpEntryPoint; i += len; continue;
        }
        if (!put_n(&o, w + i, len)) FAIL("out of memory");
        if (i == first_type) {
            if (u_new) { uint32_t t[] = {4u << 16 | OpTypeInt, u_new, 32, 0}; if (!put_n(&o, t, 4)) FAIL("out of memory"); }
            uint32_t p[] = {4u << 16 | OpTypePointer, p_in, SCInput, t_u}; if (!put_n(&o, p, 4)) FAIL("out of memory");
            if (p_out) { uint32_t q[] = {4u << 16 | OpTypePointer, p_out, SCOutput, t_u}; if (!put_n(&o, q, 4)) FAIL("out of memory"); }
        }
        if (i == last_gvar) {
            uint32_t v[] = {4u << 16 | OpVariable, p_in, v_in, SCInput}; if (!put_n(&o, v, 4)) FAIL("out of memory");
            if (v_out) { uint32_t x[] = {4u << 16 | OpVariable, p_out, v_out, SCOutput}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
        }
        i += len;
    }
    if (!moved) FAIL("no reads of the block");
    o.w[3] = nid;
    free(type_of); *out_nw = o.n; return o.w;
fail:
    free(type_of); free(o.w); return NULL;
#undef FAIL
}

// 350, from BananaNative PR #968. vka_spv_ubo_row_mask: dynamic row indices into a uniform block's power-of-two array, ANDed with the array's length - 1. Qualcomm's proprietary Adreno compiler (driverID 8,
// E031.47.18.49 on the Adreno 830) miscompiles a dynamic index into a Uniform Block struct's fixed-size array (the translator's vec4 data[4096] constant buffers) when the
// index is a shifted byte address, ((base + 16 k) >> 2) >> 2: words at 16-byte-aligned displacements read 0 or other words while the others read right, so Elden Ring's
// skin-scattering weights and its directional light colours lost their red and green (corpses and moonlit walls #0000FF). The same chain with its row index masked reads
// right; for every index inside the array the mask changes nothing (an index past it, undefined in Vulkan, wraps). Taken: OpAccessChain / OpInBoundsAccessChain whose base is
// a Uniform variable of a Block (not BufferBlock) struct, whose first index is a constant member of type OpTypeArray of a constant power-of-two length >= 2, and whose second
// index is a 32-bit integer computed in a function and not already ANDed with that mask. A malloc'd copy (*out_nw words); NULL with err empty when no chain needs it
static uint32_t urm_def(const uint32_t *def, uint32_t bound, uint32_t id) { return id < bound ? def[id] : 0; }
static int urm_int32(const uint32_t *w, const uint32_t *def, uint32_t bound, uint32_t t) {   // t is a 32-bit OpTypeInt
    uint32_t d = urm_def(def, bound, t);
    return d && w[d] == (4u << 16 | OpTypeInt) && w[d + 2] == 32;
}
static int urm_const(const uint32_t *w, const uint32_t *def, uint32_t bound, uint32_t id, uint32_t *v) {   // id is an OpConstant of a 32-bit OpTypeInt: its value
    uint32_t d = urm_def(def, bound, id);
    if (!d || w[d] != (4u << 16 | OpConstant) || !urm_int32(w, def, bound, w[d + 1])) return 0;
    *v = w[d + 3]; return 1;
}
uint32_t *vka_spv_ubo_row_mask(const uint32_t *w, size_t nw, size_t *out_nw, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    enum { OpTypeArray = 28, OpBitwiseAnd = 199, DecBlock = 2, NPAIR = 32 };
    uint32_t *def = NULL; uint8_t *dec = NULL; vec_t hit = {0}, o = {0};   // def[id]: the word its instruction starts at (0: none); dec[id]: bit 0 Block, bit 1 BufferBlock
    struct { uint32_t ty, mask, id; } pair[NPAIR]; int npair = 0;          // the mask constant of each (index type, mask)
    if (errn) err[0] = 0;
    *out_nw = 0;
    if (nw < 5 || w[0] != 0x07230203) FAIL("not SPIR-V");
    if (nw > UINT32_MAX) FAIL("module too large");
    uint32_t bound = w[3];
    if (!bound || bound > 0x400000) FAIL("invalid ID bound %u", bound);
    if (!(def = calloc(bound, sizeof *def)) || !(dec = calloc(bound, 1))) FAIL("out of memory");
    // Pass 1: where each id is defined (the first definition: a body instruction without a result does not replace its operand's), and the Block decorations
    size_t first_fn = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff, r = 0;
        if (!len || len > nw - i) FAIL("bad instruction at word %zu", i);
        if (op == OpFunction && !first_fn) first_fn = i;
        if (op == OpDecorate && len >= 3 && w[i + 1] < bound) dec[w[i + 1]] |= w[i + 2] == DecBlock ? 1 : w[i + 2] == DecBufferBlock ? 2 : 0;
        else if (op >= OpTypeVoid && op < OpTypeForwardPointer) r = len >= 2 ? w[i + 1] : 0;
        else if (first_fn ? !no_result(op) : op == OpVariable || op == OpUndef || (op >= OpConstantTrue && op <= OpSpecConstantOp)) r = len >= 3 ? w[i + 2] : 0;
        if (r && r < bound && !def[r]) def[r] = (uint32_t)i;
        i += len;
    }
    // Pass 2: the chains to mask (hit: word, pair)
    for (size_t i = first_fn; first_fn && i < nw; i += w[i] >> 16) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff, m, n, c;
        if ((op != OpAccessChain && op != OpInBoundsAccessChain) || len < 6) continue;
        uint32_t dv = urm_def(def, bound, w[i + 3]);   // the base: a global Uniform variable of a Block struct
        if (!dv || dv >= first_fn || (w[dv] & 0xffff) != OpVariable || (w[dv] >> 16) < 4 || w[dv + 3] != SCUniform) continue;
        uint32_t dp = urm_def(def, bound, w[dv + 1]);
        if (!dp || w[dp] != (4u << 16 | OpTypePointer)) continue;
        uint32_t st = w[dp + 3], ds = urm_def(def, bound, st);
        if (!ds || (w[ds] & 0xffff) != OpTypeStruct || (dec[st] & 3) != 1) continue;
        if (!urm_const(w, def, bound, w[i + 4], &m) || m >= (w[ds] >> 16) - 2) continue;   // a constant member
        uint32_t da = urm_def(def, bound, w[ds + 2 + m]);
        if (!da || w[da] != (4u << 16 | OpTypeArray) || !urm_const(w, def, bound, w[da + 3], &n) || n < 2 || (n & (n - 1))) continue;
        uint32_t mask = n - 1, di = urm_def(def, bound, w[i + 5]);
        if (!di || di < first_fn) continue;   // a constant, specialization constant or undefined value: left alone
        uint32_t ty = w[di + 1];
        if (!urm_int32(w, def, bound, ty)) continue;
        if (w[di] == (5u << 16 | OpBitwiseAnd) && ((urm_const(w, def, bound, w[di + 3], &c) && c == mask) || (urm_const(w, def, bound, w[di + 4], &c) && c == mask))) continue;
        int p = 0;
        while (p < npair && !(pair[p].ty == ty && pair[p].mask == mask)) p++;
        if (p == NPAIR) continue;
        if (p == npair) { pair[p].ty = ty; pair[p].mask = mask; pair[p].id = 0; npair++; }
        if (!put(&hit, (uint32_t)i) || !put(&hit, (uint32_t)p)) FAIL("out of memory");
    }
    if (!hit.n) { free(def); free(dec); return NULL; }
    // The masks' constants: the module's own where it has one, else new ones before the first function (after every type and constant)
    for (size_t i = 5; i < first_fn; i += w[i] >> 16)
        if (w[i] == (4u << 16 | OpConstant)) for (int p = 0; p < npair; p++) if (!pair[p].id && w[i + 1] == pair[p].ty && w[i + 3] == pair[p].mask) pair[p].id = w[i + 2];
    if ((uint64_t)bound + npair + hit.n / 2 > UINT32_MAX) FAIL("ID bound overflows");
    uint32_t nb = bound;
    for (int p = 0; p < npair; p++) if (!pair[p].id) pair[p].id = nb++;
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    size_t h = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t len = w[i] >> 16;
        if (i == first_fn) for (int p = 0; p < npair; p++) if (pair[p].id >= bound) {
            uint32_t x[] = {4u << 16 | OpConstant, pair[p].ty, pair[p].id, pair[p].mask}; if (!put_n(&o, x, 4)) FAIL("out of memory");
        }
        if (h < hit.n && hit.w[h] == i) {
            uint32_t p = hit.w[h + 1], a = nb++, x[] = {5u << 16 | OpBitwiseAnd, pair[p].ty, a, w[i + 5], pair[p].id};
            if (!put_n(&o, x, 5)) FAIL("out of memory");
            size_t at = o.n;
            if (!put_n(&o, w + i, len)) FAIL("out of memory");
            o.w[at + 5] = a; h += 2;
        } else if (!put_n(&o, w + i, len)) FAIL("out of memory");
        i += len;
    }
    o.w[3] = nb; *out_nw = o.n;
    free(def); free(dec); free(hit.w); return o.w;
fail:
    free(def); free(dec); free(hit.w); free(o.w); return NULL;
#undef FAIL
}


// 350, from BananaNative PR #965.
// vka_spv_kill_demote: a pixel shader's early discard ahead of implicit derivatives, made a demotion to a helper invocation. The translator emits an early discard
// (`@P0 KILL`, `@P0 BRA` to one) as a selection whose kill block ends in OpKill and whose other branch is the rest of the shader: the lanes killed skip the body, so the
// coordinates their quad's survivors take derivatives of are never computed in them. On Vulkan an OpKill lane is terminated, and Turnip and Qualcomm's driver both read its
// stale registers: mips 5-11 for FromSoftware's SpeedTree G-buffer shaders in Elden Ring, their BC1 alpha cut-outs lost, and on Turnip a different picture from run to run.
// Demoting to a helper invocation and continuing through the body keeps the discarded lane in its quad so the survivors' implicit LOD is right (as Metal's discard_fragment
// does). Taken: a header H (OpSelectionMerge M, OpBranchConditional) to two blocks K and B, K reached only from H and holding nothing but stores to Function variables and
// OpKill (or OpTerminateInvocation), B reached only from H with no OpPhi, M being K or B, neither the merge or continue target of another header (B of none when M is K),
// and some implicit-derivative instruction reachable from B with no group operation, atomic, invocation interlock or function call on the way (a helper's part in those is
// not a live lane's; a callee is not followed), in a fragment entry point's own function (not one that is called: its caller would run on). K's OpKill becomes
// OpDemoteToHelperInvocation and OpBranch B, so the demoted lane runs the body as a helper (its stores and outputs have no effect); when M is K, H's merge moves to B; and
// whenever K appears after B in the function, K is moved to just before B (its only dominator is H). The module gets the DemoteToHelperInvocation capability, and below
// SPIR-V 1.6 the SPV_EXT_demote_to_helper_invocation extension. Left alone: a module with a non-fragment entry point, OpIsHelperInvocationEXT or the HelperInvocation
// built-in (each would see the demotion). Elden Ring: 6,617 of its 15,996 pixel shaders, 6,811 sites, every one valid for spirv-val
enum { KD_Extension = 10, KD_Capability = 17, KD_CapDemote = 5379, KD_Demote = 5380, KD_IsHelper = 5381, KD_ModelFragment = 4, KD_SCFunction = 7, KD_DecBuiltIn = 11,
       KD_BIHelper = 23 };
static int kd_deriv(uint32_t op) {   // takes implicit derivatives across the quad: OpImageSample*ImplicitLod, OpImageQueryLod, OpDPdx … OpFwidthCoarse, the sparse samples
    return op == 87 || op == 89 || op == 91 || op == 93 || op == 105 || (op >= 207 && op <= 215) || op == 305 || op == 307 || op == 309 || op == 311;
}
static int kd_unsafe(uint32_t op) {   // group and subgroup operations, atomics that write, fragment invocation interlocks
    return (op >= 259 && op <= 271) || (op >= 333 && op <= 366) || op == 4421 || op == 4422 || (op >= 4428 && op <= 4432) || (op >= 5000 && op <= 5007) || op == 5110 || op == 5111
        || op == 5296 || op == 5364 || op == 5365 || (op >= 6401 && op <= 6408) || (op >= 228 && op <= 242) || op == 318 || op == 319 || op == 5614 || op == 5615 || op == 6035;
}
// A block: its words [start, end), its terminator's and OpSelectionMerge / OpLoopMerge's words (0: none), its function's id, how many times it is a merge or continue
// target (tgt_hdr: the header, when once), an OpSwitch case literal's words; kill: only stores to Function variables, then OpKill; entry: in an entry point's function
// that is not called
typedef struct {
    uint32_t start, end, term, merge, label, fn, npred, ntgt, tgt_hdr, lit;
    uint8_t deriv, unsafe, phi, kill, entry;
} kd_blk;
static int kd_succ(const uint32_t *w, const kd_blk *b, uint32_t k, uint32_t *out) {   // 1 with b's successor k (its label) in *out, 0 past the last
    uint32_t t = b->term, op = w[t] & 0xffff, len = w[t] >> 16;
    if (op == OpBranch) { if (k || len < 2) return 0; *out = w[t + 1]; return 1; }
    if (op == OpBranchConditional) { if (k >= 2 || len < 4) return 0; *out = w[t + 2 + k]; return 1; }
    if (op != OpSwitch || len < 3) return 0;
    if (!k) { *out = w[t + 2]; return 1; }
    size_t at = 3 + (size_t)(k - 1) * (b->lit + 1) + b->lit;
    if (at >= len) return 0;
    *out = w[t + at]; return 1;
}
uint32_t *vka_spv_kill_demote(const uint32_t *w, size_t nw, size_t *out_nw, int *changed, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    static const char ext_name[36] = "SPV_EXT_demote_to_helper_invocation";
    uint8_t *idf = NULL; uint32_t *vt = NULL, *iw = NULL, *bof = NULL, *seen = NULL, *stack = NULL, *role = NULL, *before = NULL, *hmerge = NULL; kd_blk *b = NULL; vec_t o = {0};
    size_t nb = 0, cap = 0; int sites = 0; uint32_t stamp = 0;
    *changed = 0; *out_nw = 0; if (errn) err[0] = 0;
    if (nw < 5 || w[0] != 0x07230203) FAIL("not SPIR-V");
    if (nw > UINT32_MAX) FAIL("module too large");
    uint32_t bound = w[3];
    if (!bound || bound > 0x400000) FAIL("invalid ID bound %u", bound);
    if (!(idf = calloc(bound, 1)) || !(vt = calloc(bound, 4)) || !(iw = calloc(bound, 4)) || !(bof = calloc(bound, 4))) FAIL("out of memory");
    // Pass 1: the module's facts, and its blocks (idf per id: 1 a Function variable, 2 an entry point, 4 a function called)
    size_t after_caps = 0, after_exts = 0; int frag = 0, other = 0, has_cap = 0, has_ext = 0, refuse = 0, in_fn = 0; uint32_t fn = 0, cur = UINT32_MAX, tail = UINT32_MAX;
    for (size_t i = 5; i < nw;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        if (!len || len > nw - i) FAIL("bad instruction at word %zu", i);
        if (op == KD_Capability && len >= 2) { after_caps = i + len; has_cap |= w[i + 1] == KD_CapDemote; }
        else if (op == KD_Extension) { after_exts = i + len; has_ext |= len == 10 && !memcmp(w + i + 1, ext_name, sizeof ext_name); }
        else if (op == OpEntryPoint && len >= 3) { if (w[i + 1] == KD_ModelFragment) frag = 1; else other = 1; if (w[i + 2] < bound) idf[w[i + 2]] |= 2; }
        else if (op == OpDecorate && len >= 4 && w[i + 2] == KD_DecBuiltIn && w[i + 3] == KD_BIHelper) refuse = 1;
        else if (op == KD_IsHelper) refuse = 1;
        else if (op == OpFunctionCall && len >= 4 && w[i + 3] < bound) idf[w[i + 3]] |= 4;
        else if (op == OpTypeInt && len >= 3 && w[i + 1] < bound) iw[w[i + 1]] = w[i + 2];
        else if (op == OpVariable && len >= 4 && w[i + 2] < bound && w[i + 3] == KD_SCFunction) idf[w[i + 2]] |= 1;
        if ((op == OpUndef || (op >= OpConstantTrue && op <= OpSpecConstantOp) || (in_fn && !no_result(op))) && len >= 3 && w[i + 2] < bound) vt[w[i + 2]] = w[i + 1];
        if (op == OpFunction) { if (in_fn || len < 3 || !w[i + 2] || w[i + 2] >= bound) FAIL("bad OpFunction at word %zu", i); in_fn = 1; fn = w[i + 2]; }
        else if (op == OpLabel) {
            if (!in_fn || len < 2 || !w[i + 1] || w[i + 1] >= bound || bof[w[i + 1]]) FAIL("bad OpLabel at word %zu", i);
            if (cur != UINT32_MAX) FAIL("block %u without a terminator", b[cur].label);
            if (tail != UINT32_MAX) b[tail].end = (uint32_t)i;
            if (nb == cap) { size_t c = cap ? 2 * cap : 256; kd_blk *p = realloc(b, c * sizeof *b); if (!p) FAIL("out of memory"); b = p; cap = c; }
            memset(&b[nb], 0, sizeof *b);
            b[nb].start = (uint32_t)i; b[nb].label = w[i + 1]; b[nb].fn = fn; b[nb].kill = 1; b[nb].lit = 1;
            bof[w[i + 1]] = (uint32_t)nb + 1; cur = tail = (uint32_t)nb++;
        } else if (op == OpFunctionEnd) {
            if (!in_fn || cur != UINT32_MAX) FAIL("bad OpFunctionEnd at word %zu", i);
            if (tail != UINT32_MAX) b[tail].end = (uint32_t)i;
            in_fn = 0; tail = UINT32_MAX;
        } else if (cur != UINT32_MAX) {   // inside a block, before its terminator
            kd_blk *k = &b[cur];
            k->phi |= op == OpPhi; k->deriv |= kd_deriv(op); k->unsafe |= kd_unsafe(op) || op == OpFunctionCall;
            if (op == OpSelectionMerge || op == OpLoopMerge) k->merge = (uint32_t)i;
            if (!(op == OpStore && len >= 3 && w[i + 1] < bound && (idf[w[i + 1]] & 1)) && !((op == OpKill || op == OpTerminateInvocation) && len == 1)) k->kill = 0;
            if (is_term(op)) {
                if ((op == OpBranch && len < 2) || (op == OpBranchConditional && len < 4) || (op == OpSwitch && len < 3)) FAIL("bad terminator at word %zu", i);
                k->term = (uint32_t)i; cur = UINT32_MAX;
                if (op == OpSwitch && len >= 3) {   // a case's literal: one word for a selector of up to 32 bits, two for 64
                    uint32_t t = w[i + 1] < bound ? vt[w[i + 1]] : 0, bits = t < bound ? iw[t] : 0;
                    if (!bits || bits > 64) FAIL("OpSwitch at word %zu: selector of unknown width", i);
                    k->lit = bits > 32 ? 2 : 1;
                    if ((len - 3) % (k->lit + 1)) FAIL("bad OpSwitch at word %zu", i);
                }
            }
        }
        i += len;
    }
    if (in_fn) FAIL("function without OpFunctionEnd");
    for (uint32_t j = 0; j < nb; j++) b[j].entry = (idf[b[j].fn] & 6) == 2;
    if (!frag || other || refuse || !nb) goto none;
    if (!after_caps) FAIL("no OpCapability");
    // Pass 2: predecessors, and the merge and continue targets
    for (uint32_t j = 0; j < nb; j++) {
        uint32_t s;
        for (uint32_t k = 0; kd_succ(w, &b[j], k, &s); k++) {
            if (!s || s >= bound || !bof[s] || b[bof[s] - 1].fn != b[j].fn) FAIL("block %u branches to %u, not a block of its function", b[j].label, s);
            b[bof[s] - 1].npred++;
        }
        if (!b[j].merge) continue;
        uint32_t m = b[j].merge, n = (w[m] & 0xffff) == OpLoopMerge ? 2 : 1;
        for (uint32_t x = 0; x < n; x++) {
            uint32_t t = (w[m] >> 16) > 1 + x ? w[m + 1 + x] : 0;
            if (!t || t >= bound || !bof[t] || b[bof[t] - 1].fn != b[j].fn) FAIL("block %u merges to %u, not a block of its function", b[j].label, t);
            kd_blk *k = &b[bof[t] - 1]; k->ntgt++; k->tgt_hdr = j;
        }
    }
    // Pass 3: the sites (role[K] = B's index + 1; role[H] = the merge's new label when it moves; before[B] = K's index + 1 when K moves before B)
    if (!(seen = calloc(nb, 4)) || !(stack = malloc(nb * 4)) || !(role = calloc(nb, 4)) || !(before = calloc(nb, 4)) || !(hmerge = calloc(nb, 4))) FAIL("out of memory");
    for (uint32_t h = 0; h < nb; h++) {
        uint32_t t = b[h].term, m = b[h].merge;
        if (!b[h].entry || (w[t] & 0xffff) != OpBranchConditional || (w[t] >> 16) < 4 || !m || (w[m] & 0xffff) != OpSelectionMerge || (w[m] >> 16) < 3 || m + (w[m] >> 16) != t) continue;
        uint32_t M = w[m + 1];
        for (int side = 0; side < 2; side++) {
            uint32_t kl = w[t + 2 + side], bl = w[t + 3 - side], ki = bof[kl] - 1, bi = bof[bl] - 1;
            if (kl == bl || ki == h || bi == h || (M != kl && M != bl)) continue;
            const kd_blk *K = &b[ki], *B = &b[bi];
            if (!K->kill || K->npred != 1 || (K->ntgt && !(M == kl && K->ntgt == 1 && K->tgt_hdr == h))) continue;
            if (B->npred != 1 || B->phi || (M == bl ? !(B->ntgt == 1 && B->tgt_hdr == h) : B->ntgt != 0)) continue;
            int deriv = 0, unsafe = 0; size_t sp = 0;   // everything the demoted lane runs from B on
            stack[sp++] = bi; seen[bi] = ++stamp;
            while (sp && !unsafe) {
                const kd_blk *x = &b[stack[--sp]]; uint32_t s;
                deriv |= x->deriv; unsafe |= x->unsafe;
                for (uint32_t k = 0; kd_succ(w, x, k, &s); k++) if (seen[bof[s] - 1] != stamp) { seen[bof[s] - 1] = stamp; stack[sp++] = bof[s] - 1; }
            }
            if (!deriv || unsafe) continue;
            role[ki] = bi + 1;
            if (M == kl) hmerge[h] = bl;
            if (K->start > B->start) before[bi] = ki + 1;
            sites++;
            break;
        }
    }
    if (!sites) goto none;
    // Pass 4: the module with each site rewritten, and the capability (and extension) declared
    int need_ext = w[1] < 0x00010600u && !has_ext;
    uint32_t xcap[2] = {2u << 16 | KD_Capability, KD_CapDemote}, xext[10] = {10u << 16 | KD_Extension};
    memcpy(xext + 1, ext_name, sizeof ext_name);
    int ok = put_n(&o, w, 5);
    for (size_t i = 5, j = 0; ok && i < nw;) {
        if (i == after_caps) {
            if (!has_cap) ok = put_n(&o, xcap, 2);
            if (ok && need_ext && !after_exts) ok = put_n(&o, xext, 10);
        }
        if (ok && i == after_exts && need_ext) ok = put_n(&o, xext, 10);
        if (j < nb && i == b[j].start) {
            for (int pass = 0; pass < 2 && ok; pass++) {   // a moved K before its B, then the block itself (unless it is a moved K)
                uint32_t x = pass ? (uint32_t)j : before[j] ? before[j] - 1 : UINT32_MAX;
                if (x == UINT32_MAX || (pass && role[x] && before[role[x] - 1] == x + 1)) continue;
                const kd_blk *k = &b[x]; size_t at = o.n;
                if (role[x]) {
                    uint32_t y[3] = {1u << 16 | KD_Demote, 2u << 16 | OpBranch, b[role[x] - 1].label};
                    ok = put_n(&o, w + k->start, k->term - k->start) && put_n(&o, y, 3) && put_n(&o, w + k->term + 1, k->end - k->term - 1);
                } else {
                    ok = put_n(&o, w + k->start, k->end - k->start);
                    if (ok && hmerge[x]) o.w[at + (k->merge - k->start) + 1] = hmerge[x];
                }
            }
            i = b[j].end; j++; continue;
        }
        uint32_t len = w[i] >> 16;
        ok = ok && put_n(&o, w + i, len); i += len;
    }
    if (!ok) FAIL("out of memory");
    free(idf); free(vt); free(iw); free(bof); free(seen); free(stack); free(role); free(before); free(hmerge); free(b);
    *changed = sites; *out_nw = o.n; return o.w;
none:
    free(idf); free(vt); free(iw); free(bof); free(seen); free(stack); free(role); free(before); free(hmerge); free(b);
    return NULL;
fail:
    free(idf); free(vt); free(iw); free(bof); free(seen); free(stack); free(role); free(before); free(hmerge); free(b); free(o.w);
    return NULL;
#undef FAIL
}


// 350, from BananaNative PR #967.
// Qualcomm's driver can lose workgroup rows when subgroup compute work runs fewer invocations than a wave. Extra Z planes fill the wave but return before the body:
// x/y/z and LocalInvocationIndex of every original invocation are unchanged. Barriers and built-ins whose meaning would change make the module ineligible.
uint32_t *vka_spv_cs_pad_wave(const uint32_t *w, size_t nw, uint32_t min_invocations, size_t *out_nw, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    enum { OpLine = 8, OpNoLine = 317, OpControlBarrier = 224, OpExecutionModeId = 331, OpUGreaterThanEqual = 174,
           DecBuiltIn = 11, BILocalInvocationId = 27, LocalSize = 17, LocalSizeId = 38, SCFunction = 7 };
    vec_t o = {0}, decl = {0};
    if (errn) err[0] = 0;
    *out_nw = 0;
    if (nw < 5 || w[0] != 0x07230203) FAIL("not SPIR-V");
    uint32_t entry = 0, entries = 0, lid = 0, t_uint = 0, t_bool = 0, t_v3 = 0, p_v3 = 0, p_uint = 0;
    size_t mode = 0, first_types = nw, first_fn = nw, ep = 0;
    int unsafe = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        if (!len || len > nw - i) FAIL("bad instruction at word %zu", i);
        if (op == OpEntryPoint && len >= 4 && w[i + 1] == 5) { entry = w[i + 2]; ep = i; entries++; }
        if (op == OpControlBarrier) unsafe = 1;
        if ((op == OpDecorate && len >= 4 && w[i + 2] == DecBuiltIn) ||
            (op == OpMemberDecorate && len >= 5 && w[i + 3] == DecBuiltIn)) {
            uint32_t bi = w[i + (op == OpDecorate ? 3 : 4)];
            if (bi == 25 || bi == 28 || bi == 38 || bi == 40) unsafe = 1;   // WorkgroupSize, GlobalInvocationId, NumSubgroups, SubgroupId
            if (bi == BILocalInvocationId) {
                if (op != OpDecorate || lid) unsafe = 1;
                else lid = w[i + 1];
            }
        }
        if (first_types == nw && ((op >= 19 && op <= 39) || op == OpLine || op == OpNoLine)) first_types = i;
        if (op == OpFunction && first_fn == nw) first_fn = i;
        i += len;
    }
    if (unsafe || entries != 1) return NULL;
    for (size_t i = 5; i < first_fn;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        if ((op == OpExecutionMode || op == OpExecutionModeId) && len >= 3 && w[i + 1] == entry) {
            if (w[i + 2] == LocalSizeId) return NULL;
            if (op == OpExecutionMode && w[i + 2] == LocalSize && len == 6) { if (mode) return NULL; mode = i; }
        }
        if (op == OpTypeInt && len == 4 && w[i + 2] == 32 && !w[i + 3]) t_uint = w[i + 1];
        if (op == OpTypeBool && len == 2) t_bool = w[i + 1];
        if (op == OpTypeVector && len == 4 && t_uint && w[i + 2] == t_uint && w[i + 3] == 3) t_v3 = w[i + 1];
        if (op == OpTypePointer && len == 4 && w[i + 2] == SCInput) {
            if (t_uint && w[i + 3] == t_uint) p_uint = w[i + 1];
            if (t_v3 && w[i + 3] == t_v3) p_v3 = w[i + 1];
        }
        i += len;
    }
    if (!mode) return NULL;
    uint32_t lx = w[mode + 3], ly = w[mode + 4], lz = w[mode + 5];
    uint64_t n = (uint64_t)lx * ly;
    if (!n || !lz) return NULL;
    if (n > UINT64_MAX / lz) FAIL("workgroup size overflows");
    n *= lz;
    if (n >= min_invocations) return NULL;
    uint64_t mult = ((uint64_t)min_invocations + n - 1) / n, new_lz = (uint64_t)lz * mult;
    if (new_lz > 64 || n * mult > 1024) FAIL("padded workgroup exceeds Z=64 or 1024 invocations");
    int have_lid = 0, in_interface = 0;
    size_t insert = nw;
    uint32_t entry_label = 0;
    int in_entry = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        if (op == OpVariable && len >= 4 && w[i + 2] == lid && lid && p_v3 && w[i + 1] == p_v3 && w[i + 3] == SCInput) have_lid = 1;
        if (op == OpFunction && len == 5) in_entry = w[i + 2] == entry;
        if (in_entry && op == OpLabel && len == 2) {
            entry_label = w[i + 1]; insert = i + len;
            // Debug locations may precede or separate Function variables. No executable instruction may precede these declarations.
            while (insert < nw) {
                uint32_t l = w[insert] >> 16, p = w[insert] & 0xffff;
                if ((p == OpVariable && l >= 4 && w[insert + 3] == SCFunction) || p == OpLine || p == OpNoLine) insert += l;
                else break;
            }
            in_entry = 0;
        }
        i += len;
    }
    if (lid && !have_lid) FAIL("LocalInvocationId is not an Input variable of type v3uint");
    // The guard uses this input, so it must join the interface in every SPIR-V version.
    size_t end = ep + (w[ep] >> 16), j = ep + 3;
    while (j < end) { uint32_t s = w[j++]; if (!(s & 0xff) || !(s & 0xff00) || !(s & 0xff0000) || !(s & 0xff000000)) break; }
    for (; j < end; j++) if (w[j] == lid) in_interface = 1;
    if (!in_interface && (w[ep] >> 16) == 0xffff) FAIL("entry interface is full");
    if (!entry_label || insert >= nw) FAIL("no compute entry block");
    // At most five types, the input, two constants and five guard IDs.
    if (!w[3] || w[3] > UINT32_MAX - 13) FAIL("invalid ID bound");
    uint32_t nb = w[3];
    if (!t_uint) { t_uint = nb++; uint32_t x[] = {4u << 16 | OpTypeInt, t_uint, 32, 0}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
    if (!t_v3) { t_v3 = nb++; uint32_t x[] = {4u << 16 | OpTypeVector, t_v3, t_uint, 3}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
    if (!p_v3) { p_v3 = nb++; uint32_t x[] = {4u << 16 | OpTypePointer, p_v3, SCInput, t_v3}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
    if (!t_bool) { t_bool = nb++; uint32_t x[] = {2u << 16 | OpTypeBool, t_bool}; if (!put_n(&decl, x, 2)) FAIL("out of memory"); }
    if (!p_uint) { p_uint = nb++; uint32_t x[] = {4u << 16 | OpTypePointer, p_uint, SCInput, t_uint}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
    if (!have_lid) { lid = nb++; uint32_t x[] = {4u << 16 | OpVariable, p_v3, lid, SCInput}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
    uint32_t c_two = 0, c_lz = 0;
    for (size_t i = 5; i < first_fn; i += w[i] >> 16) if ((w[i] & 0xffff) == OpConstant && (w[i] >> 16) == 4 && w[i + 1] == t_uint) {
        if (w[i + 3] == 2) c_two = w[i + 2];
        if (w[i + 3] == lz) c_lz = w[i + 2];
    }
    if (!c_two) { c_two = nb++; uint32_t x[] = {4u << 16 | OpConstant, t_uint, c_two, 2}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
    if (!c_lz && lz == 2) c_lz = c_two;
    if (!c_lz) { c_lz = nb++; uint32_t x[] = {4u << 16 | OpConstant, t_uint, c_lz, lz}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
    uint32_t p_z = nb++, z = nb++, oob = nb++, exit = nb++, cont = nb++;
    uint32_t guard[] = {5u << 16 | OpAccessChain, p_uint, p_z, lid, c_two,
                        4u << 16 | OpLoad, t_uint, z, p_z,
                        5u << 16 | OpUGreaterThanEqual, t_bool, oob, z, c_lz,
                        3u << 16 | OpSelectionMerge, cont, 0,
                        4u << 16 | OpBranchConditional, oob, exit, cont,
                        2u << 16 | OpLabel, exit, 1u << 16 | OpReturn, 2u << 16 | OpLabel, cont};
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    for (size_t i = 5; i < nw;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        if (i == first_types && !have_lid) {
            uint32_t x[] = {4u << 16 | OpDecorate, lid, DecBuiltIn, BILocalInvocationId};
            if (!put_n(&o, x, 4)) FAIL("out of memory");
        }
        if (i == first_fn && !put_n(&o, decl.w, decl.n)) FAIL("out of memory");
        if (i == insert && !put_n(&o, guard, sizeof guard / sizeof *guard)) FAIL("out of memory");
        size_t at = o.n;
        if (!put_n(&o, w + i, len)) FAIL("out of memory");
        if (i == ep && !in_interface) {
            if (!put(&o, lid)) FAIL("out of memory");
            o.w[at] = (len + 1) << 16 | OpEntryPoint;
        }
        if (i == mode) o.w[at + 5] = (uint32_t)new_lz;
        // The original entry block's successors now have cont as their predecessor.
        if (op == OpPhi) for (uint32_t k = 4; k < len; k += 2) if (o.w[at + k] == entry_label) o.w[at + k] = cont;
        i += len;
    }
    o.w[3] = nb; *out_nw = o.n; free(decl.w); return o.w;
fail:
    free(o.w); free(decl.w); return NULL;
#undef FAIL
}


// vka_spv_gs_link: the pixel shader's inputs a geometry shader does not write. A passthrough geometry shader (SPH word 0 bit 24) hands the rasterizer its input primitive
// with every vertex attribute as the vertex shader wrote it; the device has no SPV_NV_geometry_shader_passthrough, so the translator emits the vertices itself
// (EmitterContext gs_passthrough false) and copies the attributes the next stage reads, which it learns only from a linked pixel shader (AttributeUsage.PassthroughAttributes,
// set by TranslatorContext.SetNextStage). The library translates each shader alone, so those copies are missing: DKB's terrain culling geometry shader 5d537f7630ec3671
// writes only gl_Position while the ground's pixel shader 7f7781d3621f0ce6 reads location 19. Turnip links that (the input reads undefined values); Qualcomm's Adreno
// driver (build 718a07726a) refuses the whole pipeline with VK_ERROR_UNKNOWN (-13), so the breakable ground was never drawn. Here, at pipeline time, where the three modules
// are known: each scalar or vector pixel input (32-bit float, int or uint) at a location the geometry shader has no output for gets an output, written before every
// OpEmitVertex from the vertex shader's output at that location for the vertex being emitted (the gl_in index of that vertex's position read, as the translator writes it
// right before; else vertex 0), or a null value when the vertex shader does not write that location either (undefined on the hardware too). *copied / *nulled: the locations.
// NULL with err empty: nothing to add
enum { OpTypeArrayL = 28, OpConstantNullL = 46, OpEmitVertexL = 218, OpEmitStreamVertexL = 220, OpMemberDecorateL = 72, BIPositionL = 0, DecComponentL = 2 };
typedef struct { const uint32_t *w; size_t n; uint32_t bound, *op, *a1, *a2, *a3; } spvmod_t;   // per id declared before the first function: its opcode and operands (smod_open)
static int smod_open(spvmod_t *m, const uint32_t *w, size_t n) {
    memset(m, 0, sizeof *m); m->w = w; m->n = n;
    if (n < 5 || w[0] != 0x07230203) return 0;
    m->bound = w[3];
    if (!(m->op = calloc(m->bound, 4)) || !(m->a1 = calloc(m->bound, 4)) || !(m->a2 = calloc(m->bound, 4)) || !(m->a3 = calloc(m->bound, 4))) return 0;
    for (size_t i = 5; i < n;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > n) return 0;
        if (op == OpFunction) break;
        // a type: its operands after the result; a variable or constant: its type, then the operands after the result (storage class; value)
        uint32_t r = 0, a[3] = {0};
        if (len >= 2 && (op == OpTypeFloat || op == OpTypeInt || op == OpTypeVector || op == OpTypePointer || op == OpTypeArrayL || op == OpTypeStruct)) {
            r = w[i + 1]; for (int k = 0; k < 3; k++) a[k] = 2u + k < len ? w[i + 2 + k] : 0; }
        else if ((op == OpVariable || op == OpConstant) && len >= 4) { r = w[i + 2]; a[0] = w[i + 1]; a[1] = w[i + 3]; a[2] = len > 4 ? w[i + 4] : 0; }
        if (r && r < m->bound) { m->op[r] = op; m->a1[r] = a[0]; m->a2[r] = a[1]; m->a3[r] = a[2]; }
        i += len;
    }
    return 1;
}
static void smod_close(spvmod_t *m) { free(m->op); free(m->a1); free(m->a2); free(m->a3); }
// Whether operand word k (1..len-1) of a function-body instruction is a pure literal rather than an SSA id
static int spv_op_literal(uint32_t op, uint32_t k, const uint32_t *in, uint32_t sw) {
    switch (op) {
    case 8u: return k >= 2;                                              // OpLine
    case OpExtInst: return k == 4;                                       // OpExtInst instruction number
    case OpFunction: return k == 3;                                      // OpFunction FunctionControl
    case OpLoad: return k == 4 || (k == 5 && (in[4] & 2u));              // OpLoad MemoryOperands [, Aligned]
    case 62u: case 63u: return k == 3 || (k == 4 && (in[3] & 2u));       // OpStore, OpCopyMemory MemoryOperands [, Aligned]
    case 79u: return k >= 5;                                             // OpVectorShuffle component indices
    case 81u: return k >= 4;                                             // OpCompositeExtract indices
    case 82u: return k >= 5;                                             // OpCompositeInsert indices
    case 87u: case 88u: case 91u: case 92u: case 95u: case 98u:          // OpImage{Sample{,Proj}{Implicit,Explicit}Lod,Fetch,Read} ImageOperands
        return k == 5;
    case 89u: case 90u: case 93u: case 94u: case 96u: case 97u:          // OpImage{Sample{,Proj}Dref{Implicit,Explicit}Lod,{,Dref}Gather} ImageOperands
        return k == 6;
    case 99u: return k == 4;                                             // OpImageWrite ImageOperands
    case 246u: return k >= 3;                                            // OpLoopMerge LoopControl + parameters
    case 247u: return k == 2;                                            // OpSelectionMerge SelectionControl
    case 250u: return k >= 4;                                            // OpBranchConditional branch weights
    case 251u: return k >= 3 && ((k - 3) % (sw + 1)) < sw;               // OpSwitch case literals (sw words each)
    default: return 0;
    }
}
// PEANUTS begin: vka_spv_ids, the ids an instruction names, by the grammar's operand layouts (vka_spv_operands.h, made by dm/tools/spv_operands.py); and
// vka_spv_lower_addr64, 64-bit integers that only carry a buffer address taken out (peanuts-docs/reference/shaders.md "Shaders with 64-bit integers on a driver without
// shaderInt64"). The translator reads and writes global memory through a physical storage buffer pointer made from the address's two 32-bit words: a uvec2 (low word
// first), OpBitcast to a 64-bit integer, OpConvertUToPtr. That 64-bit type is all that asks for the Int64 capability, which a device without shaderInt64 need not
// take. OpBitcast takes the uvec2 to the pointer itself (an integer vector of the pointer's width: SPIR-V 1.5, or SPV_KHR_physical_storage_buffer, which the
// translator declares), component 0 in the low bits as in the 64-bit bit-cast: the same address without a 64-bit value
#include "vka_spv_operands.h"
static const char *spv_layout(uint32_t op) {
    size_t lo = 0, hi = sizeof VKA_SPV_LAYOUT / sizeof *VKA_SPV_LAYOUT;
    while (lo < hi) { size_t m = (lo + hi) / 2; if (VKA_SPV_LAYOUT[m].op == op) return VKA_SPV_LAYOUT[m].k; if (VKA_SPV_LAYOUT[m].op < op) lo = m + 1; else hi = m; }
    return NULL;
}
static const char *spv_param(char kind, uint32_t v) {
    for (size_t i = 0; i < sizeof VKA_SPV_PARAMS / sizeof *VKA_SPV_PARAMS; i++) if (VKA_SPV_PARAMS[i].kind == kind && VKA_SPV_PARAMS[i].v == v) return VKA_SPV_PARAMS[i].k;
    return NULL;
}
// Reads the operands of layout k from in[*j] on; 0 when the words do not fit it
static int spv_walk(const char *k, const uint32_t *in, size_t len, size_t *j, uint32_t *pos, size_t *np, size_t *res, size_t *rtype) {
    for (; *k; k++) {
        char c = *k, q = (k[1] == '?' || k[1] == '*') ? k[1] : 0;
        if (q) k++;
        for (int reps = 0; ; reps++) {
            if (reps && q != '*') break;
            if (q && *j >= len) break;   // an optional operand left out, or the end of a list
            if (*j >= len && c != 'n') return 0;
            switch (c) {
            case 't': *rtype = *j; pos[(*np)++] = (uint32_t)(*j)++; break;
            case 'r': *res = (*j)++; break;
            case 'i': pos[(*np)++] = (uint32_t)(*j)++; break;
            case 'l': ++*j; break;
            case 's': { int end = 0;
                        while (*j < len && !end) { uint32_t x = in[(*j)++]; end = !(x & 0xff) || !(x & 0xff00) || !(x & 0xff0000) || !(x & 0xff000000); }
                        if (!end) return 0; break; }
            case 'n': *j = len; break;
            case 'w': if (*j + 2 > len) return 0; pos[(*np)++] = (uint32_t)*j + 1; *j += 2; break;   // a one-word case literal (a 64-bit selector is refused by its type), its label
            case 'g': if (*j + 2 > len) return 0; pos[(*np)++] = (uint32_t)*j; *j += 2; break;
            case 'p': if (*j + 2 > len) return 0; pos[(*np)++] = (uint32_t)*j; pos[(*np)++] = (uint32_t)*j + 1; *j += 2; break;
            case 'D': case 'E': { const char *p = spv_param(c, in[(*j)++]); if (p && !spv_walk(p, in, len, j, pos, np, res, rtype)) return 0; break; }
            case 'X': case 'M': case 'C': { uint32_t m = in[(*j)++];
                for (int b = 0; b < 32; b++) if (m >> b & 1) { const char *p = spv_param(c, 1u << b); if (p && !spv_walk(p, in, len, j, pos, np, res, rtype)) return 0; }
                break; }
            default: return 0;
            }
        }
    }
    return 1;
}
static int vka_spv_ids(const uint32_t *in, size_t len, uint32_t *pos, size_t *npos, size_t *res, size_t *rtype) {
    *npos = 0; *res = *rtype = 0;
    if (!len) return 0;
    const char *k = spv_layout(in[0] & 0xffff);
    size_t j = 1;
    if (k && spv_walk(k, in, len, &j, pos, npos, res, rtype) && j == len) return 1;
    *npos = 0; *res = *rtype = 0;
    for (size_t i = 1; i < len; i++) pos[(*npos)++] = (uint32_t)i;   // not read: any word may be an id
    return 0;
}

// The translator gives gl_PerVertex eight clip distances and a spare cull distance, even without the CullDistance capability. Vulkan counts both declarations
// against maxCombinedClipAndCullDistances (00710). Keep every clip distance. Only shorten a block whose variable is used exclusively through the first three
// members, possibly indexed by vertex first. A whole-block copy, an unfamiliar layout or any use of the last member leaves the module alone.
size_t vka_spv_trim_cull(uint32_t *w, size_t nw) {
    enum { OpCapability = 17, CapCullDistance = 33, BIClipDistance = 3, BICullDistance = 4 };
    struct { uint32_t type, var, array_type; int cull; } b[2] = {0};   // input, output
    int n = 0;
    spvmod_t m;
    if (!smod_open(&m, w, nw)) goto done;
    size_t body = nw;
    for (size_t i = 5; i < nw;) {
        const uint32_t *p = w + i; uint32_t op = *p & 0xffff, len = *p >> 16;
        if (op == OpFunction) { body = i; break; }
        if (op == OpCapability && len == 2 && p[1] == CapCullDistance) goto done;
        if (op == OpGroupMemberDecorate) goto done;
        if (op == OpMemberDecorate && len == 5 && p[2] == 2 && p[3] == DecBuiltIn && p[4] == BIClipDistance) {
            if (n == 2 || !p[1] || p[1] >= m.bound) goto done;
            b[n++].type = p[1];
        }
        for (int j = 0; j < n; j++) {
            if (op == OpMemberDecorate && len >= 4 && p[1] == b[j].type && p[2] == 3) {
                if (len != 5 || p[3] != DecBuiltIn || p[4] != BICullDistance) goto done;
                b[j].cull = 1;
            }
            if (op == OpTypeStruct && p[1] == b[j].type) {
                if (len != 6 || !b[j].cull) goto done;
                for (int k = 4; k <= 5; k++) {
                    if (p[k] >= m.bound || m.op[p[k]] != OpTypeArrayL || m.a1[p[k]] != p[3]) goto done;
                    uint32_t id = m.a2[p[k]];
                    if (id >= m.bound || m.op[id] != OpConstant || m.a2[id] != (k == 4 ? 8u : 1u)) goto done;
                }
            }
            if (op == OpVariable && len >= 4 && p[1] < m.bound && m.op[p[1]] == OpTypePointer) {
                uint32_t t = m.a2[p[1]]; int array = t < m.bound && m.op[t] == OpTypeArrayL;
                if ((array ? m.a1[t] : t) == b[j].type) {
                    if (b[j].var || len != 4 || (p[3] != SCInput && p[3] != SCOutput)) goto done;
                    b[j].var = p[2]; b[j].array_type = array ? t : 0;
                }
            }
        }
        i += len;
    }
    if (!n || body == nw) goto done;
    for (int j = 0; j < n; j++) {
        if (!b[j].var || m.op[b[j].type] != OpTypeStruct) goto done;
        for (size_t i = 5; i < nw;) {
            const uint32_t *p = w + i; uint32_t op = *p & 0xffff, len = *p >> 16;
            for (uint32_t k = 1; k < len; k++) {
                if (i >= body && p[k] == b[j].var && !spv_op_literal(op, k, p, 1)) {
                    unsigned at = 4 + (b[j].array_type != 0);
                    if (k != 3 || (op != OpAccessChain && op != OpInBoundsAccessChain) || len <= at) goto done;
                    uint32_t id = p[at];
                    if (id >= m.bound || m.op[id] != OpConstant || m.a2[id] >= 3) goto done;
                }
                // Refuse aggregates shared with other types or values, for example an OpConstantComposite.
                if (p[k] != b[j].type && (!b[j].array_type || p[k] != b[j].array_type)) continue;
                if ((op == OpTypePointer && k == 3) || (op == OpTypeArrayL && p[1] == b[j].array_type && k == 2)) continue;
                uint32_t ids[64]; size_t count, result, result_type;
                if (len > sizeof ids / sizeof ids[0]) goto done;
                vka_spv_ids(p, len, ids, &count, &result, &result_type);
                for (size_t h = 0; h < count; h++) {
                    if (ids[h] != k) continue;
                    if ((op != OpName && op != OpMemberName && !is_annot(op)) || k != 1) goto done;
                }
            }
            i += len;
        }
    }
    size_t out = 5;
    for (size_t i = 5; i < body;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16, keep = len;
        if (len >= 2 && (w[i + 1] == b[0].type || (n == 2 && w[i + 1] == b[1].type))) {
            if (op == OpTypeStruct) { keep--; w[i] -= 1u << 16; }
            if ((op == OpMemberName || op == OpMemberDecorate || op == OpMemberDecorateString) && len >= 3 && w[i + 2] == 3) keep = 0;
        }
        if (out != i && keep) memmove(w + out, w + i, 4 * keep);
        out += keep; i += len;
    }
    memmove(w + out, w + body, 4 * (nw - body)); nw -= body - out;
done:
    smod_close(&m);
    return nw;
}
// A type's signature: kind (1 float, 2 int, 3 uint, all 32-bit) << 4 | components; 0 = not a 32-bit scalar or vector
static uint32_t smod_sig(const spvmod_t *m, uint32_t t) {
    if (t >= m->bound) return 0;
    uint32_t n = 1;
    if (m->op[t] == OpTypeVector) { n = m->a2[t]; t = m->a1[t]; if (t >= m->bound || n < 2 || n > 4) return 0; }
    if (m->op[t] == OpTypeFloat && m->a1[t] == 32) return 1u << 4 | n;
    if (m->op[t] == OpTypeInt && m->a1[t] == 32) return (m->a2[t] ? 2u : 3u) << 4 | n;
    return 0;
}
void vka_spv_vin_arrays(const uint32_t *w, size_t nw, uint32_t *mask, uint64_t *types) {
    spvmod_t m;
    if (nw < 5 || w[3] > 0x3fffff) return;   // SPIR-V ID bound limit
    if (!smod_open(&m, w, nw)) { smod_close(&m); return; }
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpFunction) break;
        if (op != OpDecorate || len != 4 || w[i + 2] != DecLocation) continue;
        uint32_t var = w[i + 1], loc = w[i + 3];
        if (var >= m.bound || loc >= 32 || m.op[var] != OpVariable || m.a2[var] != SCInput) continue;
        uint32_t ptr = m.a1[var];
        if (ptr >= m.bound || m.op[ptr] != OpTypePointer) continue;
        uint32_t type = m.a2[ptr];
        if (type >= m.bound || m.op[type] != OpTypeArrayL) continue;

        uint32_t count = 1;
        for (unsigned depth = 0; type < m.bound && m.op[type] == OpTypeArrayL; depth++) {
            uint32_t length = m.a2[type];
            if (depth == 32 || length >= m.bound || m.op[length] != OpConstant) break;
            uint32_t n = m.a2[length];
            if (!n || n > (32 - loc) / count) break;
            count *= n;
            type = m.a1[type];
        }
        uint32_t sig = smod_sig(&m, type);
        if (!sig) continue;
        uint64_t kind = (sig >> 4) - 1;   // packed classes are float = 0, sint = 1, uint = 2
        for (uint32_t l = loc; l < loc + count; l++) {
            *mask |= 1u << l;
            *types = (*types & ~(3ull << (2 * l))) | (kind << (2 * l));
        }
    }
    smod_close(&m);
}
// The user Input or Output variables (sc) by Location: sig[loc] their type's signature (0 none, 0xff a location whose variable has another type or a Component)
static void smod_io(const spvmod_t *m, uint32_t sc, uint8_t sig[32]) {
    memset(sig, 0, 32);
    uint8_t *comp = calloc(m->bound, 1); uint32_t *loc = malloc(m->bound * 4); if (!comp || !loc) { free(comp); free(loc); return; }
    for (uint32_t i = 0; i < m->bound; i++) loc[i] = ~0u;
    for (size_t i = 5; i < m->n;) {
        uint32_t op = m->w[i] & 0xffff, len = m->w[i] >> 16;
        if (op == OpFunction) break;
        if (op == OpDecorate && len >= 4 && m->w[i + 1] < m->bound) { if (m->w[i + 2] == DecLocation) loc[m->w[i + 1]] = m->w[i + 3]; else if (m->w[i + 2] == DecComponentL) comp[m->w[i + 1]] = 1; }
        i += len;
    }
    for (uint32_t v = 0; v < m->bound; v++) {
        if (m->op[v] != OpVariable || m->a2[v] != sc || loc[v] >= 32) continue;
        uint32_t pt = m->a1[v], s = pt < m->bound && m->op[pt] == OpTypePointer ? smod_sig(m, m->a2[pt]) : 0;
        sig[loc[v]] = comp[v] || !s ? 0xff : (uint8_t)s;
    }
    free(comp); free(loc);
}
uint32_t *vka_spv_gs_link(const uint32_t *gw, size_t gn, const uint32_t *vw, size_t vn, const uint32_t *fw, size_t fn, uint32_t *copied, uint32_t *nulled, size_t *out_nw, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    spvmod_t G, Vm, F; vec_t o = {0}, decl = {0}, annot = {0}; uint8_t *isconst = NULL;   // isconst: 2 a Position block, then 1 an integer constant
    *copied = *nulled = 0; err[0] = 0;
    int okg = smod_open(&G, gw, gn), okv = smod_open(&Vm, vw, vn), okf = smod_open(&F, fw, fn);
    if (!okg || !okv || !okf) FAIL("not SPIR-V (%s)", !okg ? "geometry" : !okv ? "vertex" : "pixel");
    uint8_t fin[32], vout[32], gout[32]; smod_io(&F, SCInput, fin); smod_io(&Vm, SCOutput, vout); smod_io(&G, SCOutput, gout);
    uint32_t need = 0;
    for (int l = 0; l < 32; l++) if (fin[l] && fin[l] != 0xff && !gout[l]) need |= 1u << l;
    if (!need) goto none;
    // gl_in: the Input array of a block whose member 0 is BuiltIn Position; its length; constant ids (indexes taken from its access chains)
    uint32_t glin = 0, nvert = 0, ep_at = 0, first_fn = 0, first_annot = 0;
    if (!(isconst = calloc(G.bound, 1))) FAIL("out of memory");   // first: the blocks with a Position member 0 (gl_PerVertex in and out), then the integer constants
    for (size_t i = 5; i < gn;) {
        uint32_t op = gw[i] & 0xffff, len = gw[i] >> 16;
        if (op == OpFunction) { first_fn = (uint32_t)i; break; }
        if (op == OpEntryPoint) ep_at = (uint32_t)i;
        if (is_annot(op) && !first_annot) first_annot = (uint32_t)i;
        if (op == OpMemberDecorateL && len >= 5 && gw[i + 2] == 0 && gw[i + 3] == DecBuiltIn && gw[i + 4] == BIPositionL && gw[i + 1] < G.bound) isconst[gw[i + 1]] = 2;
        i += len;
    }
    if (!first_fn || !ep_at || !first_annot) FAIL("no function, entry point or decoration");
    for (uint32_t v = 0; v < G.bound; v++) {
        if (G.op[v] != OpVariable || G.a2[v] != SCInput) continue;
        uint32_t pt = G.a1[v], at = pt < G.bound ? G.a2[pt] : 0;
        if (at < G.bound && G.op[at] == OpTypeArrayL && G.a1[at] < G.bound && isconst[G.a1[at]] == 2 && G.a2[at] < G.bound && G.op[G.a2[at]] == OpConstant) { glin = v; nvert = G.a2[G.a2[at]]; }
    }
    if (!glin || !nvert || nvert > 6) FAIL("no gl_in array");
    for (uint32_t v = 0; v < G.bound; v++) isconst[v] = G.op[v] == OpConstant && G.a1[v] < G.bound && G.op[G.a1[v]] == OpTypeInt;
    // Types: reused when the module has them (a second declaration of a scalar, vector or pointer type is invalid), else declared before the first function
    uint32_t nb = G.bound;
    #define FIND(cond) ({ uint32_t _r = 0; for (uint32_t _t = 1; _t < G.bound && !_r; _t++) if (cond) _r = _t; _r; })
    uint32_t sc_t[4] = {0}, vec_t_[4][5] = {{0}};
    uint32_t mkp_sc[64], mkp_pt[64], mkp_id[64]; int nmkp = 0;   // pointer types made here
    uint32_t outv[32] = {0}, inv[32] = {0}, pin[32] = {0}, nul[32] = {0}, ty[32] = {0};
    for (int l = 0; l < 32; l++) if (need >> l & 1) {
        uint32_t s = fin[l], k = s >> 4, n = s & 15;
        if (!sc_t[k]) {
            sc_t[k] = k == 1 ? FIND(G.op[_t] == OpTypeFloat && G.a1[_t] == 32) : FIND(G.op[_t] == OpTypeInt && G.a1[_t] == 32 && G.a2[_t] == (k == 2));
            if (!sc_t[k]) { sc_t[k] = nb++; uint32_t x[4] = {(k == 1 ? 3u : 4u) << 16 | (k == 1 ? OpTypeFloat : OpTypeInt), sc_t[k], 32, k == 2}; if (!put_n(&decl, x, k == 1 ? 3 : 4)) FAIL("out of memory"); }
        }
        uint32_t t = sc_t[k];
        if (n > 1) {
            if (!vec_t_[k][n]) { vec_t_[k][n] = FIND(G.op[_t] == OpTypeVector && G.a1[_t] == sc_t[k] && G.a2[_t] == n);
                                 if (!vec_t_[k][n]) { vec_t_[k][n] = nb++; uint32_t x[4] = {4u << 16 | OpTypeVector, vec_t_[k][n], sc_t[k], n}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); } }
            t = vec_t_[k][n];
        }
        ty[l] = t;
        for (int pass = 0; pass < 2; pass++) {   // the Output pointer, then (a copy) the Input pointer to the same type
            uint32_t sc = pass ? SCInput : SCOutput;
            if (pass && vout[l] != s) break;
            uint32_t p = FIND(G.op[_t] == OpTypePointer && G.a1[_t] == sc && G.a2[_t] == t);
            for (int q = 0; q < nmkp && !p; q++) if (mkp_sc[q] == sc && mkp_pt[q] == t) p = mkp_id[q];
            if (!p) { if (nmkp == 64) FAIL("too many types"); p = nb++; mkp_sc[nmkp] = sc; mkp_pt[nmkp] = t; mkp_id[nmkp++] = p; uint32_t x[4] = {4u << 16 | OpTypePointer, p, sc, t}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
            if (!pass) { outv[l] = nb++; uint32_t x[4] = {4u << 16 | OpVariable, p, outv[l], SCOutput}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
            else pin[l] = p;
        }
        uint32_t d[4] = {4u << 16 | OpDecorate, outv[l], DecLocation, (uint32_t)l}; if (!put_n(&annot, d, 4)) FAIL("out of memory");
        if (pin[l]) {   // uint length, the array type, its Input pointer, the variable
            uint32_t u = FIND(G.op[_t] == OpTypeInt && G.a1[_t] == 32 && G.a2[_t] == 0);
            if (!u) { if (!sc_t[3]) { sc_t[3] = nb++; uint32_t x[4] = {4u << 16 | OpTypeInt, sc_t[3], 32, 0}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); } u = sc_t[3]; }
            uint32_t len_c = nb++, arr = nb++, parr = nb++; inv[l] = nb++;
            uint32_t x[] = {4u << 16 | OpConstant, u, len_c, nvert, 4u << 16 | OpTypeArrayL, arr, t, len_c, 4u << 16 | OpTypePointer, parr, SCInput, arr, 4u << 16 | OpVariable, parr, inv[l], SCInput};
            if (!put_n(&decl, x, sizeof x / 4)) FAIL("out of memory");
            uint32_t y[4] = {4u << 16 | OpDecorate, inv[l], DecLocation, (uint32_t)l}; if (!put_n(&annot, y, 4)) FAIL("out of memory");
            *copied |= 1u << l;
        } else { nul[l] = nb++; uint32_t x[3] = {3u << 16 | OpConstantNullL, t, nul[l]}; if (!put_n(&decl, x, 3)) FAIL("out of memory"); *nulled |= 1u << l; }
    }
    #undef FIND
    uint32_t zero = 0;   // vertex 0 when no gl_in read names the vertex: a uint constant
    { uint32_t u = sc_t[3]; if (!u) for (uint32_t t = 1; t < G.bound && !u; t++) if (G.op[t] == OpTypeInt && G.a1[t] == 32 && G.a2[t] == 0) u = t;
      if (!u) { u = sc_t[3] = nb++; uint32_t x[4] = {4u << 16 | OpTypeInt, u, 32, 0}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
      zero = nb++; uint32_t x[4] = {4u << 16 | OpConstant, u, zero, 0}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
    // Copy: annotations before the first one, declarations before the first function, the entry point's interface grown, the copies before each vertex emitted
    if (!put_n(&o, gw, 5)) FAIL("out of memory");
    uint32_t vtx = zero;
    for (size_t i = 5; i < gn;) {
        uint32_t op = gw[i] & 0xffff, len = gw[i] >> 16; const uint32_t *in = gw + i;
        if (i == first_annot && !put_n(&o, annot.w, annot.n)) FAIL("out of memory");
        if (i == first_fn && !put_n(&o, decl.w, decl.n)) FAIL("out of memory");
        if (i == ep_at) {
            size_t at = o.n; if (!put_n(&o, in, len)) FAIL("out of memory");
            for (int l = 0; l < 32; l++) { if (outv[l] && !put(&o, outv[l])) FAIL("out of memory"); if (inv[l] && !put(&o, inv[l])) FAIL("out of memory"); }
            o.w[at] = (uint32_t)(o.n - at) << 16 | OpEntryPoint; i += len; continue;
        }
        if (op == OpFunction) vtx = zero;
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 5 && gw[i + 3] == glin && gw[i + 4] < G.bound && isconst[gw[i + 4]]) vtx = gw[i + 4];
        if (op == OpEmitVertexL || op == OpEmitStreamVertexL)
            for (int l = 0; l < 32; l++) {
                if (!outv[l]) continue;
                uint32_t val = nul[l];
                if (inv[l]) { uint32_t p = nb++; val = nb++; uint32_t x[] = {5u << 16 | OpAccessChain, pin[l], p, inv[l], vtx, 4u << 16 | OpLoad, ty[l], val, p}; if (!put_n(&o, x, 9)) FAIL("out of memory"); }
                uint32_t s[3] = {3u << 16 | OpStore, outv[l], val}; if (!put_n(&o, s, 3)) FAIL("out of memory");
            }
        if (!put_n(&o, in, len)) FAIL("out of memory");
        i += len;
    }
    o.w[3] = nb;
    smod_close(&G); smod_close(&Vm); smod_close(&F); free(decl.w); free(annot.w); free(isconst);
    *out_nw = o.n; return o.w;
none:
fail:
    smod_close(&G); smod_close(&Vm); smod_close(&F); free(decl.w); free(annot.w); free(isconst); free(o.w);
    *copied = *nulled = 0;
    return NULL;
#undef FAIL
}

// vka_spv_gs_fill: a geometry shader that may end without emitting anything is made to emit one degenerate primitive instead (its vertices all at (0, 0, 0, -1), outside
// the clip volume), so every input primitive has the same output count. Adreno renders in tiles: a binning pass runs the vertex and geometry stages to sort the primitives
// into screen tiles, and the rendering pass runs them again. A geometry shader that decides by a float test whether to emit (Donkey Kong Bananza's terrain culling
// shader 5d537f7630ec3671 emits only front-facing, on-screen triangles that cover a pixel) can decide differently in the two passes for a triangle on the edge; with the
// camera inside the ground there are many, and Qualcomm's driver then draws stray triangles and stops the GPU for good (kgsl "possible gpu syncpoint deadlock", a fence never
// reached). The same shader emitting every triangle, or deciding by an exact test, does not; with a degenerate primitive in place of none it does not either (2026-11-08,
// Odin 2 Portal, Adreno 740). Taken: one Geometry entry point, a strip or point output whose OutputVertices holds one primitive, every OpEmitVertex / OpEndPrimitive in the
// entry function (no streams), gl_Position as member 0 of an Output block or a BuiltIn Position Output variable, a vec4 of 32-bit floats. A Private flag cleared at the
// start of the entry function and set after each OpEmitVertex; before each OpReturn of the entry function, when it is still clear, the degenerate primitive is emitted
// (the other outputs as they are: the primitive covers nothing). NULL with err empty: nothing to do (not such a shader); with err: not rewritten
uint32_t *vka_spv_gs_fill(const uint32_t *w, size_t nw, size_t *out_nw, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    enum { ModeOutputVertices = 26, ModeOutputPoints = 27, ModeOutputLineStrip = 28, ModeOutputTriangleStrip = 29, ExecGeometry = 3,
           OpEndPrimitiveF = 219, OpEndStreamPrimitiveF = 221, OpLineF = 8, OpNoLineF = 317 };
    spvmod_t G; vec_t o = {0}, decl = {0}; uint8_t *posblk = NULL;
    err[0] = 0;
    if (!smod_open(&G, w, nw)) FAIL("not SPIR-V");
    uint32_t ep = 0, ep_at = 0, neps = 0, nv = 0, maxv = 0, first_fn = 0, t_bool = 0, posvar_direct = 0;
    if (!(posblk = calloc(G.bound, 1))) FAIL("out of memory");   // 1: a struct whose member 0 is BuiltIn Position; 2: a variable decorated BuiltIn Position
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpFunction) { first_fn = (uint32_t)i; break; }
        if (op == OpEntryPoint && len >= 3) { neps++; if (w[i + 1] == ExecGeometry) { ep = w[i + 2]; ep_at = (uint32_t)i; } }
        if (op == OpExecutionMode && len >= 3 && w[i + 1] == ep) {
            uint32_t m = w[i + 2];
            if (m == ModeOutputVertices && len >= 4) maxv = w[i + 3];
            else if (m == ModeOutputPoints) nv = 1; else if (m == ModeOutputLineStrip) nv = 2; else if (m == ModeOutputTriangleStrip) nv = 3;
        }
        if (op == OpMemberDecorateL && len >= 5 && w[i + 2] == 0 && w[i + 3] == DecBuiltIn && w[i + 4] == BIPositionL && w[i + 1] < G.bound) posblk[w[i + 1]] = 1;
        if (op == OpDecorate && len >= 4 && w[i + 2] == DecBuiltIn && w[i + 3] == BIPositionL && w[i + 1] < G.bound) posblk[w[i + 1]] = 2;
        if (op == OpTypeBool && len >= 2) t_bool = w[i + 1];
        i += len;
    }
    if (!ep || neps != 1 || !nv || maxv < nv || !first_fn) goto none;
    // The emits: all in the entry function, none to a stream
    uint32_t fn = 0, nemit = 0;
    for (size_t i = first_fn; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) FAIL("bad instruction length");
        if (op == OpFunction && len >= 3) fn = w[i + 2];
        if (op == OpEmitStreamVertexL || op == OpEndStreamPrimitiveF) goto none;
        if (op == OpEmitVertexL || op == OpEndPrimitiveF) { if (fn != ep) goto none; nemit += op == OpEmitVertexL; }
        i += len;
    }
    if (!nemit) goto none;
    // gl_Position: an Output variable of a block with member 0 Position (a chain to member 0), or one decorated Position itself
    uint32_t posvar = 0, v4 = 0;
    for (uint32_t v = 1; v < G.bound && !posvar; v++) {
        if (G.op[v] != OpVariable || G.a2[v] != SCOutput || G.a1[v] >= G.bound) continue;
        uint32_t t = G.a2[G.a1[v]];
        if (t < G.bound && G.op[t] == OpTypeStruct && posblk[t] == 1) { posvar = v; v4 = G.a1[t]; }
        else if (posblk[v] == 2) { posvar = v; posvar_direct = 1; v4 = t; }
    }
    if (!posvar || v4 >= G.bound || G.op[v4] != OpTypeVector || G.a2[v4] != 4) goto none;
    uint32_t t_f = G.a1[v4];
    if (t_f >= G.bound || G.op[t_f] != OpTypeFloat || G.a1[t_f] != 32) goto none;
    // Declarations (types reused when the module has them: a second scalar, vector or pointer type of the same kind is invalid), before the first function
    uint32_t nb = G.bound;
    #define FIND(cond) ({ uint32_t _r = 0; for (uint32_t _t = 1; _t < G.bound && !_r; _t++) if (cond) _r = _t; _r; })
    uint32_t t_u = FIND(G.op[_t] == OpTypeInt && G.a1[_t] == 32 && G.a2[_t] == 0);
    if (!t_u) { t_u = nb++; uint32_t x[4] = {4u << 16 | OpTypeInt, t_u, 32, 0}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
    if (!t_bool) { t_bool = nb++; uint32_t x[2] = {2u << 16 | OpTypeBool, t_bool}; if (!put_n(&decl, x, 2)) FAIL("out of memory"); }
    uint32_t p_priv = FIND(G.op[_t] == OpTypePointer && G.a1[_t] == SCPrivate && G.a2[_t] == t_u);
    if (!p_priv) { p_priv = nb++; uint32_t x[4] = {4u << 16 | OpTypePointer, p_priv, SCPrivate, t_u}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); }
    uint32_t p_out = 0;
    if (!posvar_direct) { p_out = FIND(G.op[_t] == OpTypePointer && G.a1[_t] == SCOutput && G.a2[_t] == v4);
                          if (!p_out) { p_out = nb++; uint32_t x[4] = {4u << 16 | OpTypePointer, p_out, SCOutput, v4}; if (!put_n(&decl, x, 4)) FAIL("out of memory"); } }
    #undef FIND
    uint32_t u0 = nb++, u1 = nb++, f0 = nb++, fm1 = nb++, dead = nb++, flag = nb++;
    { uint32_t x[] = {4u << 16 | OpConstant, t_u, u0, 0, 4u << 16 | OpConstant, t_u, u1, 1, 4u << 16 | OpConstant, t_f, f0, 0, 4u << 16 | OpConstant, t_f, fm1, 0xbf800000u,
                      7u << 16 | OpConstantComposite, v4, dead, f0, f0, f0, fm1, 4u << 16 | OpVariable, p_priv, flag, SCPrivate};
      if (!put_n(&decl, x, sizeof x / 4)) FAIL("out of memory"); }
    // Copy: the flag in the entry point's interface from SPIR-V 1.4 (every global there), the declarations before the first function, the entry function rewritten
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    int in_ep = 0, cleared = 0, nret = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *in = w + i;
        if (i == first_fn && !put_n(&o, decl.w, decl.n)) FAIL("out of memory");
        if (i == ep_at && w[1] >= 0x10400) {
            size_t at = o.n; if (!put_n(&o, in, len) || !put(&o, flag)) FAIL("out of memory");
            o.w[at] = (uint32_t)(o.n - at) << 16 | OpEntryPoint; i += len; continue;
        }
        if (op == OpFunction && len >= 3) { in_ep = w[i + 2] == ep; cleared = 0; }
        if (in_ep && !cleared && op != OpFunction && op != OpFunctionParameter && op != OpLabel && op != OpVariable && op != OpLineF && op != OpNoLineF) {
            uint32_t x[3] = {3u << 16 | OpStore, flag, u0}; if (!put_n(&o, x, 3)) FAIL("out of memory"); cleared = 1;
        }
        if (in_ep && op == OpReturn) {
            uint32_t ld = nb++, z = nb++, fill = nb++, merge = nb++;
            uint32_t x[] = {4u << 16 | OpLoad, t_u, ld, flag, 5u << 16 | OpIEqual, t_bool, z, ld, u0, 3u << 16 | OpSelectionMerge, merge, 0,
                            4u << 16 | OpBranchConditional, z, fill, merge, 2u << 16 | OpLabel, fill};
            if (!put_n(&o, x, sizeof x / 4)) FAIL("out of memory");
            for (uint32_t k = 0; k < nv; k++) {
                uint32_t dst = posvar;
                if (!posvar_direct) { dst = nb++; uint32_t c[5] = {5u << 16 | OpAccessChain, p_out, dst, posvar, u0}; if (!put_n(&o, c, 5)) FAIL("out of memory"); }
                uint32_t st[4] = {3u << 16 | OpStore, dst, dead, 1u << 16 | OpEmitVertexL}; if (!put_n(&o, st, 4)) FAIL("out of memory");
            }
            uint32_t y[] = {1u << 16 | OpEndPrimitiveF, 2u << 16 | OpBranch, merge, 2u << 16 | OpLabel, merge};
            if (!put_n(&o, y, sizeof y / 4)) FAIL("out of memory");
            nret++;
        }
        if (!put_n(&o, in, len)) FAIL("out of memory");
        if (in_ep && op == OpEmitVertexL) { uint32_t x[3] = {3u << 16 | OpStore, flag, u1}; if (!put_n(&o, x, 3)) FAIL("out of memory"); }
        i += len;
    }
    if (!nret) FAIL("no OpReturn in the entry function");
    o.w[3] = nb;
    smod_close(&G); free(decl.w); free(posblk);
    *out_nw = o.n; return o.w;
none:
fail:
    smod_close(&G); free(decl.w); free(posblk); free(o.w);
    return NULL;
#undef FAIL
}
// Where the image table handles a compute shader writes through come from (an access chain whose loaded image an OpImageWrite takes): at gets one entry (binding << 8 | byte offset / 4) for each storage buffer word (set draw_set) that
// reaches the index of an access chain on the image table (pool_set / pool_binding). The index is followed back through value operations and local variables, not through the
// pointer of a load. The translator reads a word at guest address a as element (a + offset - (a & -64)) >> 2 of the buffer bound at a & -64: offset is the sum of the constants
// added there, the module's or the shader's own (c1, c1_len bytes, uniform binding c1_bind).
// The number of entries, at most cap; -1: not read. *left: handles whose word is not found that way
// written: only chains whose loaded image an OpImageWrite takes; 0: every chain on that table (the sampled one: DM_VK_POOL_HANDLES)
// per (or NULL; a zeroed word per id): bit k of an access chain's result id: its index comes from at[k]
static int pool_src(const uint32_t *w, size_t nw, uint32_t pool_set, uint32_t pool_binding, int written, uint32_t draw_set, const uint8_t *c1, size_t c1_len, uint32_t c1_bind, uint32_t *at, int cap, int *left, uint64_t *per) {
    enum { SCUniform = 2, SCFunction = 7, SCStorageBuffer = 12, DecBinding = 33, DecDescriptorSet = 34, OpStore_ = 62, OpImageWrite_ = 99, OpIAdd_ = 128, OpISub_ = 130, OpSelect_ = 169, OpShiftRightLogical_ = 194, OpBitwiseAnd_ = 199 };   // (the translator declares a storage buffer as a BufferBlock in Uniform)
    *left = 0;
    if (nw < 5 || w[0] != 0x07230203 || w[3] > (1u << 22)) return -1;
    uint32_t bound = w[3]; int rc = -1, na = 0; size_t nst = 0, cst = 0;
    uint32_t *set = malloc(bound * 4), *bind = malloc(bound * 4), *base = calloc(bound, 4), *idx = calloc(bound, 4), *stack = malloc(bound * 4), *seen = calloc(bound, 4), *cval = calloc(bound, 4), *st = NULL;
    size_t *def = calloc(bound, sizeof *def), *adef = calloc(bound, sizeof *adef); uint8_t *sc = calloc(bound, 1), *isc = calloc(bound, 1), *wr = calloc(bound, 1);
    if (!wr || !adef || !set || !bind || !base || !idx || !stack || !seen || !cval || !def || !sc || !isc) goto out;
    memset(set, 0xff, bound * 4); memset(bind, 0xff, bound * 4);
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) goto out;
        if (op == OpDecorate && len >= 4 && w[i + 1] < bound) { if (w[i + 2] == DecBinding) bind[w[i + 1]] = w[i + 3]; else if (w[i + 2] == DecDescriptorSet) set[w[i + 1]] = w[i + 3]; }
        else if (op == OpVariable && len >= 4 && w[i + 2] < bound) sc[w[i + 2]] = (uint8_t)w[i + 3];
        else if (op == OpConstant && len == 4 && w[i + 2] < bound) { isc[w[i + 2]] = 1; cval[w[i + 2]] = w[i + 3]; }
        else if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 5 && w[i + 2] < bound && w[i + 3] < bound) { base[w[i + 2]] = w[i + 3]; idx[w[i + 2]] = w[i + len - 1]; adef[w[i + 2]] = i; }
        else if (op == OpStore_ && len >= 3 && w[i + 1] < bound && sc[w[i + 1]] == SCFunction) {
            if (nst == cst) { cst = cst ? cst * 2 : 256; uint32_t *t = realloc(st, cst * 8); if (!t) goto out; st = t; }
            st[2 * nst] = w[i + 1]; st[2 * nst++ + 1] = w[i + 2]; }
        else if (op == OpImageWrite_ && len >= 4 && w[i + 1] < bound) wr[w[i + 1]] = 1;
        // the value operations an index is made of: a load, copies, bit casts and conversions, logic, integer arithmetic, a select, a phi, min / max / clamp
        if (len >= 4 && w[i + 2] < bound && (op == OpLoad || op == 83 || op == OpBitcast || op == OpExtInst || op == 169 || op == 245 || (op >= 109 && op <= 115) || (op >= 126 && op <= 153) || (op >= 194 && op <= 205))) def[w[i + 2]] = i;
        i += len;
    }
    for (size_t i = 5; c1 && i < nw; i += w[i] >> 16) {   // the words read from c1 at a constant place, as constants: a load of it, or that load's bits
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16, r = len >= 4 && w[i + 2] < bound ? w[i + 2] : 0, x = r ? w[i + 3] : 0;
        if (!r || x >= bound) continue;
        if (op == OpBitcast && isc[x] == 2) { isc[r] = 2; cval[r] = cval[x]; }
        if (op != OpLoad || !adef[x]) continue;
        const uint32_t *a = w + adef[x]; uint32_t b = a[3];
        if (a[0] >> 16 != 7 || sc[b] != SCUniform || set[b] != draw_set || bind[b] != c1_bind || a[4] >= bound || a[5] >= bound || a[6] >= bound || isc[a[4]] != 1 || cval[a[4]] || isc[a[5]] != 1 || isc[a[6]] != 1) continue;
        size_t o = (size_t)cval[a[5]] * 16 + (size_t)cval[a[6]] * 4;
        if (cval[a[5]] < 4096 && cval[a[6]] < 4 && o + 4 <= c1_len) { memcpy(&cval[r], c1 + o, 4); isc[r] = 2; }
    }
#define OP_(x) ((x) < bound && def[x] ? w[def[x]] & 0xffff : 0)
#define ARG_(x, k) w[def[x] + 3 + (k)]
    uint32_t turn = 0;
    for (size_t i = 5; i < nw; i += w[i] >> 16) if ((w[i] & 0xffff) == OpLoad && w[i] >> 16 >= 4 && w[i + 2] < bound && w[i + 3] < bound && wr[w[i + 2]]) wr[w[i + 3]] |= 2;   // (the pointer a written image is loaded through)
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op != OpAccessChain && op != OpInBoundsAccessChain) || len < 5 || w[i + 3] >= bound || set[w[i + 3]] != pool_set || bind[w[i + 3]] != pool_binding || w[i + 4] >= bound || w[i + 2] >= bound || (written && !(wr[w[i + 2]] & 2))) continue;
        size_t ns = 0; int found = 0; turn++;
        seen[w[i + 4]] = turn; stack[ns++] = w[i + 4];
        while (ns) {
            uint32_t v = stack[--ns]; size_t d = def[v]; if (!d) continue;
            uint32_t o = w[d] & 0xffff, l = w[d] >> 16;
#define PUSH_(x) do { uint32_t x_ = (x); if (x_ < bound && seen[x_] != turn) { seen[x_] = turn; stack[ns++] = x_; } } while (0)
            if (o == OpLoad) {
                uint32_t ptr = w[d + 3], b = ptr; while (b < bound && base[b]) b = base[b];
                if (b >= bound) continue;
                if (sc[b] == SCFunction && b == ptr) { for (size_t k = 0; k < nst; k++) if (st[2 * k] == b) PUSH_(st[2 * k + 1]); continue; }
                if ((sc[b] != SCStorageBuffer && sc[b] != SCUniform) || set[b] != draw_set || bind[b] > 0xffff || !idx[ptr]) continue;
                uint32_t x = idx[ptr], off = 0; int ok = 0;
                while (OP_(x) == OpBitcast) x = ARG_(x, 0);
                if (OP_(x) == OpShiftRightLogical_ && ARG_(x, 1) < bound && isc[ARG_(x, 1)] && cval[ARG_(x, 1)] == 2) { x = ARG_(x, 0); while (OP_(x) == OpBitcast) x = ARG_(x, 0);
                    uint32_t rb = OP_(x) == OpISub_ ? ARG_(x, 1) : 0; while (OP_(rb) == OpBitcast) rb = ARG_(rb, 0);
                    int masked = 0; if (OP_(rb) == OpBitwiseAnd_) for (uint32_t k = 0; k < 2; k++) masked |= ARG_(rb, k) < bound && isc[ARG_(rb, k)] && cval[ARG_(rb, k)] == (uint32_t)-64;
                    if (masked) for (uint32_t a = ARG_(x, 0), step = 0; step < 32; step++) {   // the constants added on the way back to the loaded address
                        uint32_t oa = OP_(a), c = 0;
                        if (oa == OpBitcast || oa == 83) { a = ARG_(a, 0); continue; }
                        if (oa == OpIAdd_) { c = ARG_(a, 1); uint32_t y = ARG_(a, 0); if (c >= bound || !isc[c]) { uint32_t t = c; c = y; y = t; } if (c >= bound || !isc[c]) break; off += cval[c]; a = y; continue; }
                        if (oa != OpLoad) break;
                        uint32_t v1 = ARG_(a, 0); if (v1 >= bound) break;
                        if (sc[v1] != SCFunction) { ok = 1; break; }
                        size_t one = nst; int many = 0; for (size_t k = 0; k < nst; k++) if (st[2 * k] == v1) { many |= one != nst && st[2 * one + 1] != st[2 * k + 1]; one = k; }
                        if (one == nst || many) break;
                        a = st[2 * one + 1]; } }
                if (!ok || off > 1020 || off & 3) continue;
                uint32_t e = bind[b] << 8 | off / 4; int k = 0; while (k < na && at[k] != e) k++;
                if (k == na) { if (na == cap) continue; at[na++] = e; }
                if (per && k < 64) per[w[i + 2]] |= 1ull << k;
                found = 1; continue;
            }
            for (uint32_t k = o == OpExtInst ? 5 : o == OpSelect_ ? 4 : 3; k < l; k += o == 245 ? 2 : 1) PUSH_(w[d + k]);
#undef PUSH_
        }
        *left += !found;
    }
#undef OP_
#undef ARG_
    rc = na;
out:
    free(set); free(bind); free(base); free(idx); free(stack); free(seen); free(cval); free(st); free(def); free(adef); free(sc); free(isc); free(wr);
    return rc;
}
int vka_spv_img_pool_src(const uint32_t *w, size_t nw, uint32_t pool_set, uint32_t pool_binding, int written, uint32_t draw_set, const uint8_t *c1, size_t c1_len, uint32_t c1_bind, uint32_t *at, int cap, int *left) {
    return pool_src(w, nw, pool_set, pool_binding, written, draw_set, c1, c1_len, c1_bind, at, cap, left, NULL);
}
// Textures and images a module picks at run time, retyped where the handle's word names an integer texture (The Witcher 3's ambient occlusion: XeGTAO keeps its term in an R8_UINT
// image, so a store of the value's bits as a float wrote 0 and every shadow lost its sky light). words[k] is a handle's storage buffer word as vka_spv_img_pool_src names it,
// cls[k] its texture's class now (0 float, 1 uint, 2 int); the first n_tex are the sampled pool's (binding tex_binding), the rest the image pool's (img_binding)
uint32_t *vka_spv_pool_retype(const uint32_t *w, size_t nw, uint32_t pool_set, uint32_t tex_binding, uint32_t img_binding, uint32_t draw_set, const uint8_t *c1, size_t c1_len, uint32_t c1_bind,
                              const uint32_t *words, const uint8_t *cls, int n_tex, int n, size_t *out_nw, char *err, size_t errn) {
    err[0] = 0;
    if (nw < 5 || w[0] != 0x07230203 || w[3] > (1u << 22)) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    uint32_t bound = w[3], *o = NULL; uint64_t *per = calloc(bound, 8); uint8_t *site = calloc(bound, 1); int any = 0;
    if (!per || !site) { snprintf(err, errn, "out of memory"); goto out; }
    for (int p = 0; p < 2; p++) {
        uint32_t at[64]; int left = 0, a = p ? n_tex : 0, b = p ? n : n_tex;
        if (a == b) continue;
        memset(per, 0, bound * 8ull);
        int na = pool_src(w, nw, pool_set, p ? img_binding : tex_binding, 0, draw_set, c1, c1_len, c1_bind, at, 64, &left, per);
        for (uint32_t id = 0; na > 0 && id < bound; id++) if (per[id]) {
            int c = -1;
            for (int k = 0; k < na; k++) if (per[id] >> k & 1) { int x = 0; for (int j = a; j < b; j++) if (words[j] == at[k]) x = cls[j]; c = c < 0 || c == x ? x : 0; }
            if (c > 0) { site[id] = (uint8_t)c; any = 1; }
        }
    }
    if (any) o = img_retype(w, nw, 0, 0, 0, site, out_nw, err, errn);
out:
    free(per); free(site); return o;
}

// A pixel shader's colour outputs by location: the components it can write (bit c of comp[loc], loc < 8), for the colour write mask (vka_draw.c). A whole-variable store
// writes all of the variable's components, a chain with a constant index its component, any other use of the variable (a chain with a variable index, a copy, a call) all
// of them; a component the variable does not have (a vec3 output at an RGBA target) is never written. 0 = done; -1 when the module is not read (outputs split by Component
// decorations, not SPIR-V): the caller then masks nothing more than before
int vka_spv_fout_comps(const uint32_t *w, size_t nw, uint8_t comp[8]) {
    enum { DecComponent = 2 };
    memset(comp, 0, 8);
    if (nw < 5 || w[0] != 0x07230203) return -1;
    uint32_t bound = w[3];
    uint32_t *loc = calloc(bound, 4), *ty = calloc(bound, 4), *ptee = calloc(bound, 4), *cval = calloc(bound, 4); uint8_t *isc = calloc(bound, 1), *var = calloc(bound, 1);
    int rc = -1;
    if (!loc || !ty || !ptee || !cval || !isc || !var) goto out;
    for (uint32_t i = 0; i < bound; i++) loc[i] = ~0u;
    uint32_t t_f32 = 0, ncomp_of[8] = {0}, var_of[8] = {0};
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) goto out;
        if (op == OpDecorate && len >= 4 && w[i + 1] < bound) { if (w[i + 2] == DecLocation) loc[w[i + 1]] = w[i + 3]; else if (w[i + 2] == DecComponent) goto out; }
        else if (op == OpTypeFloat && len >= 3 && w[i + 2] == 32 && w[i + 1] < bound) { t_f32 = w[i + 1]; ty[t_f32] = 1; }
        else if (op == OpTypeInt && len >= 4 && w[i + 2] == 32 && w[i + 1] < bound) ty[w[i + 1]] = 1;   // (an integer output: its components count the same)
        else if (op == OpTypeVector && len >= 4 && w[i + 2] < bound && ty[w[i + 2]] && w[i + 1] < bound) ty[w[i + 1]] = w[i + 3];
        else if (op == OpTypePointer && len >= 4 && w[i + 2] == SCOutput && w[i + 1] < bound) ptee[w[i + 1]] = w[i + 3];
        else if (op == OpConstant && len >= 4 && w[i + 2] < bound) { isc[w[i + 2]] = 1; cval[w[i + 2]] = w[i + 3]; }
        else if (op == OpVariable && len >= 4 && w[i + 3] == SCOutput && w[i + 1] < bound && w[i + 2] < bound) {
            uint32_t id = w[i + 2], l = loc[id], pt = ptee[w[i + 1]], n = pt < bound ? ty[pt] : 0;
            if (l < 8 && n >= 1 && n <= 4) { var[id] = 1; var_of[l] = id; ncomp_of[l] = n; if (len > 4) comp[l] = (uint8_t)((1u << n) - 1); }   // (an initializer writes them all)
        }
        i += len;
    }
    (void)t_f32;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op != OpVariable && op != OpDecorate && op != OpName && op != OpEntryPoint && op != OpLoad && op != OpConstant && op > 17) {   // (not the literals of debug, mode and constant instructions)
            int chain = (op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 5;
            for (uint32_t k = 1; k < len; k++) {
                uint32_t id = w[i + k]; if (id >= bound || !var[id]) continue;
                uint32_t l = loc[id], all = (1u << ncomp_of[l]) - 1;
                if (chain && k == 3) { uint32_t x = w[i + 4]; comp[l] |= (uint8_t)(x < bound && isc[x] && cval[x] < ncomp_of[l] ? 1u << cval[x] : all); }
                else comp[l] |= (uint8_t)all;
            }
        }
        i += len;
    }
    (void)var_of;
    rc = 0;
out:
    free(loc); free(ty); free(ptee); free(cval); free(isc); free(var);
    return rc;
}

// vka_spv_pool_fb: texture-use feedback for the texture pool. A shader whose texture handle the translator could not trace to a slot reads the NVN texture pool, the
// update-after-bind sampled-image array at set 1 binding 0 (dmsh_abi_vk.h DMSH_VK_POOL_TEX_BINDING), at the handle's texture ID: agl / gsys lit materials read their
// lightmaps that way, from a handle in a material record in a storage buffer. The host cannot see those IDs (no draw binds them), so it could only make an image for every
// registered texture (DM_VK_EAGER_TEX=1: Ocarina of Time's 6,000 images, issue #97) or for none (the lightmaps read 0: black walls). With this rewrite the GPU says which:
// before each access chain into the pool it loads word id >> 5 of a storage buffer (set `fb_set` binding `fb_binding`, a Block of uint words) and, when bit id & 31 is
// clear, sets it with an atomic OR; vka_tex.c reads the bits back after each submission and makes the images of the IDs read. The same index read again in the same block
// gets no second test. In a loop header block (whose first instructions must stay the header's) the atomic OR is done without the test. The idea and the bitmap's layout
// follow Anka Native's texture-use feedback (MIT, copyright 2026 seedds and 2026 EddizEge: vk_android_spv.py tex_feedback), which rewrites the library's modules at build time; here
// the replay rewrites them at pipeline time, so no library changes. A pixel shader with a store loses its early depth test (its stores must not happen for fragments the
// test would kill): VKA_PFB_EARLY adds EarlyFragmentTests where that gives the same result, which the module decides here (no discard, demote or terminate, no depth, sample
// mask or stencil export, no other memory write; or one discard, the alpha test's under the alpha_spec constant, which the pipeline turns off) except for alpha to coverage
// and the alpha test, which the pipeline decides (vka_tex.c vka_tex_pfb_module gives a pipeline that needs late tests the module without the mode)
enum { PF_BitwiseAnd = 199, PF_ShiftRightLogical = 194, PF_ShiftLeftLogical = 196, PF_AtomicOr = 241, PF_Demote = 5380, PF_EarlyFragmentTests = 9, PF_DepthReplacing = 12,
       PF_BISampleMask = 20, PF_BIFragDepth = 22, PF_BIStencilRef = 5014, PF_Fragment = 4, PF_GLCompute = 5 };
// Word k of an instruction of opcode op (length len) is a literal, not an id, in the instructions a function body has that carry literals among ids (others: none)
static int pf_lit(uint32_t op, uint32_t k) {
    switch (op) {
    case OpExtInst: return k == 4;
    case OpLoad: return k >= 4;
    case OpStore: return k >= 3;
    case 79: return k >= 5;                         // OpVectorShuffle: its components
    case 81: return k >= 4;                         // OpCompositeExtract: its indices
    case 82: return k >= 5;                         // OpCompositeInsert
    case OpSelectionMerge: return k == 2;
    case OpLoopMerge: return k >= 3;
    case OpBranchConditional: return k >= 4;        // branch weights
    case OpSwitch: return k >= 3 && !((k - 3) & 1);
    case 87: case 88: case 91: case 92: case 95: case 98: return k == 5;   // image operands' mask (the operands after it are ids)
    case 89: case 90: case 93: case 94: case 96: case 97: return k == 6;
    default: return 0;
    }
}
static int pf_mem_write(uint32_t op) { return op == OpStore || op == OpCopyMemory || op == OpCopyMemorySized || (op >= 228 && op <= 242) || op == 5614 || op == 5615 || op == 6035; }
static int pf_pass(const uint32_t *w, size_t nw, uint32_t set, uint32_t tex_binding, uint32_t fb_set, uint32_t fb_binding, unsigned flags, uint32_t alpha_spec, const uint32_t *last, uint32_t *rec, vec_t *o,
                   int *sites, int *early, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    uint32_t bound = w[3], nb = bound;
    uint32_t *psc = calloc(bound, 4), *rt = calloc(bound, 4), *dset = malloc(bound * 4), *dbind = malloc(bound * 4), *ity = calloc(bound, 4), *bi = calloc(bound, 4), *vsc = calloc(bound, 4);
    uint8_t *pool = calloc(bound, 1);
    if (!psc || !rt || !dset || !dbind || !ity || !bi || !vsc || !pool) FAIL("out of memory");
    memset(dset, 0xff, bound * 4); memset(dbind, 0xff, bound * 4);
    uint32_t t_u32 = 0, t_bool = 0, p_uni_u32 = 0, model = UINT32_MAX;
    const uint32_t scb = w[1] >= 0x10300 ? SCStorageBuffer : SCUniform, blk = w[1] >= 0x10300 ? 2u : DecBufferBlock;   // (1.3 on: StorageBuffer and Block; before: Uniform and BufferBlock)
    int vtx = 0, kill = 0, mem_writes = 0, has_early = 0, depth_mode = 0, nsites = 0, aspec = 0;
    size_t first_fn = nw, first_annot = nw, last_ep = nw;
    for (size_t i = 5; i < nw;) {   // what the rewrite needs: types, the pool's variables, the sites, and whether a pixel shader's tests can run early
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) FAIL("bad instruction at word %zu", i);
        if (op == OpEntryPoint && len >= 3) { last_ep = i; if (model == UINT32_MAX) model = w[i + 1]; else if (model != w[i + 1]) FAIL("entry points of two execution models"); if (w[i + 1] >= 1 && w[i + 1] <= 3) vtx = 1; if (w[i + 1] == 0) vtx = 1; }
        else if (op == OpExecutionMode && len >= 3) { if (w[i + 2] == PF_EarlyFragmentTests) has_early = 1; if (w[i + 2] == PF_DepthReplacing || (w[i + 2] >= 14 && w[i + 2] <= 16)) depth_mode = 1; }
        else if (op == OpDecorate && len >= 4 && w[i + 1] < bound) {
            if (w[i + 2] == DecDescriptorSet) dset[w[i + 1]] = w[i + 3];
            else if (w[i + 2] == DecBinding) dbind[w[i + 1]] = w[i + 3];
            else if (w[i + 2] == DecBuiltIn) bi[w[i + 1]] = w[i + 3] + 1;
            else if (w[i + 2] == DecSpecId && w[i + 3] == alpha_spec) aspec = 1;
        }
        else if (op == OpTypeInt && len >= 4 && w[i + 1] < bound) { ity[w[i + 1]] = w[i + 2] | (w[i + 3] ? 0x100u : 0); if (w[i + 2] == 32 && !w[i + 3] && !t_u32) t_u32 = w[i + 1]; }
        else if (op == OpTypeBool && len >= 2 && !t_bool) t_bool = w[i + 1];
        else if ((op == OpTypePointer || op == OpTypeForwardPointer) && len >= 3 && w[i + 1] < bound) {
            psc[w[i + 1]] = w[i + 2] + 1;
            if (op == OpTypePointer && len >= 4 && w[i + 2] == scb && w[i + 3] && w[i + 3] == t_u32 && !p_uni_u32) p_uni_u32 = w[i + 1];
        }
        else if (op == OpVariable && len >= 4 && w[i + 2] < bound) { rt[w[i + 2]] = w[i + 1]; vsc[w[i + 2]] = w[i + 3] + 1; if (dset[w[i + 2]] == set && dbind[w[i + 2]] == tex_binding) pool[w[i + 2]] = 1; }
        else if ((op == OpConstant || op == OpSpecConstant || op == OpConstantNull || op == OpUndef) && len >= 3 && w[i + 2] < bound) rt[w[i + 2]] = w[i + 1];
        if (is_annot(op) && first_annot == nw) first_annot = i;
        if (op == OpFunction && first_fn == nw) first_fn = i;
        if (first_fn < nw) {   // a function's body
            if (op == OpKill || op == OpTerminateInvocation || op == PF_Demote) kill++;
            if (op == OpImageWrite) mem_writes = 1;
            else if (pf_mem_write(op) && len >= 2) { uint32_t p = op == OpStore || op == OpCopyMemory || op == OpCopyMemorySized || op == 228 ? w[i + 1] : len >= 4 ? w[i + 3] : 0;
                uint32_t sc = p < bound && rt[p] < bound && psc[rt[p]] ? psc[rt[p]] - 1 : SCUniform;   // (a pointer of unknown class: counted as memory)
                if (sc_mem(sc)) mem_writes = 1; }
            if (!no_result(op) && op != OpLabel && op != OpFunction && len >= 3 && w[i + 2] < bound) rt[w[i + 2]] = w[i + 1];
            else if (op == OpFunction && len >= 3 && w[i + 2] < bound) rt[w[i + 2]] = w[i + 1];
            int site = (op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 4 && w[i + 3] < bound && pool[w[i + 3]];
            if (site) {
                if (len != 5) FAIL("a texture pool access chain with %u indices", len - 4);
                uint32_t x = w[i + 4], t = x < bound ? rt[x] : 0;
                if (!t || t >= bound || (ity[t] & 0xff) != 32) FAIL("a texture pool index that is not a 32-bit integer");
                nsites++;
            }
            for (uint32_t k = 1; k < len; k++) if (w[i + k] < bound && pool[w[i + k]] && !(site && k == 3) && !pf_lit(op, k)) FAIL("the texture pool used by opcode %u, not a one-index access chain", op);
        }
        i += len;
    }
    const int stores_ok = (flags & (VKA_PFB_EARLY | VKA_PFB_EARLY_STORE)) == (VKA_PFB_EARLY | VKA_PFB_EARLY_STORE);
    if (!nsites && (!stores_ok || !mem_writes || model != PF_Fragment || first_fn == nw)) goto none;
    if (model == UINT32_MAX || first_fn == nw) FAIL("no entry point or function");
    if (nsites && vtx && !(flags & VKA_PFB_VTX_STORES)) FAIL("a vertex-pipeline stage on a device without vertexPipelineStoresAndAtomics");
    int exports = depth_mode;
    for (uint32_t id = 1; id < bound; id++) if (bi[id] && vsc[id] == SCOutput + 1 && (bi[id] - 1 == PF_BIFragDepth || bi[id] - 1 == PF_BISampleMask || bi[id] - 1 == PF_BIStencilRef)) exports = 1;
    // Early tests give the result late ones do: kind 1 always, kind 2 when the alpha test is off (its one discard, under the alpha_spec constant, the only one), 0 never
    int kind = model != PF_Fragment || has_early || exports || (mem_writes && !stores_ok) ? 0 : !kill ? 1 : kill == 1 && aspec ? 2 : 0;
    int add_early = (flags & VKA_PFB_EARLY) && kind;
    if (!nsites && !add_early) goto none;
    const int decl = nsites > 0;   // (no read to report: the mode alone, no buffer)
    if (first_annot > first_fn) first_annot = first_fn;
    // New ids, in the same order in both passes: missing types, the buffer's types and variable, the constants; then each site's
    uint32_t mk_u32 = t_u32 || !decl ? 0 : nb++, mk_bool = t_bool || !decl ? 0 : nb++; if (!t_u32) t_u32 = mk_u32; if (!t_bool) t_bool = mk_bool;
    uint32_t mk_pu = (p_uni_u32 && !mk_u32) || !decl ? 0 : nb++; if (mk_pu) p_uni_u32 = mk_pu;
    uint32_t rta = nb++, st = nb++, pst = nb++, fbv = nb++, c0 = nb++, c1 = nb++, c5 = nb++, c31 = nb++, cmask = nb++;
    if (!put_n(o, w, 5)) FAIL("out of memory");
    uint32_t cur = 0, cur_orig = 0, done[16]; int ndone = 0, in_fn = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *in = w + i;
        if (op == OpEntryPoint && decl && w[1] >= 0x10400) {   // SPIR-V 1.4 on: every global variable the entry point uses is in its interface
            if (!put(o, (len + 1) << 16 | OpEntryPoint) || !put_n(o, in + 1, len - 1) || !put(o, fbv)) FAIL("out of memory");
            if (i == last_ep && add_early) { uint32_t x[] = {3u << 16 | OpExecutionMode, in[2], PF_EarlyFragmentTests}; if (!put_n(o, x, 3)) FAIL("out of memory"); }
            i += len; continue;
        }
        if (decl && i == first_annot) {
            uint32_t x[] = {4u << 16 | OpDecorate, rta, DecArrayStride, 4, 3u << 16 | OpDecorate, st, blk, 5u << 16 | OpMemberDecorate, st, 0, DecOffset, 0,
                            4u << 16 | OpDecorate, fbv, DecDescriptorSet, fb_set, 4u << 16 | OpDecorate, fbv, DecBinding, fb_binding};
            if (!put_n(o, x, sizeof x / 4)) FAIL("out of memory");
        }
        if (decl && i == first_fn) {
            if (mk_u32) { uint32_t x[] = {4u << 16 | OpTypeInt, mk_u32, 32, 0}; if (!put_n(o, x, 4)) FAIL("out of memory"); }
            if (mk_bool) { uint32_t x[] = {2u << 16 | OpTypeBool, mk_bool}; if (!put_n(o, x, 2)) FAIL("out of memory"); }
            if (mk_pu) { uint32_t x[] = {4u << 16 | OpTypePointer, mk_pu, scb, t_u32}; if (!put_n(o, x, 4)) FAIL("out of memory"); }
            uint32_t x[] = {3u << 16 | OpTypeRuntimeArray, rta, t_u32, 3u << 16 | OpTypeStruct, st, rta, 4u << 16 | OpTypePointer, pst, scb, st,
                            4u << 16 | OpVariable, pst, fbv, scb, 4u << 16 | OpConstant, t_u32, c0, 0, 4u << 16 | OpConstant, t_u32, c1, 1,
                            4u << 16 | OpConstant, t_u32, c5, 5, 4u << 16 | OpConstant, t_u32, c31, 31, 4u << 16 | OpConstant, t_u32, cmask, 0xFFFFFu};
            if (!put_n(o, x, sizeof x / 4)) FAIL("out of memory");
        }
        if (op == OpFunction) in_fn = 1;
        else if (op == OpFunctionEnd) in_fn = 0;
        if (op == OpEntryPoint && i == last_ep && add_early) {   // (before 1.4: the mode after the last entry point)
            if (!put_n(o, in, len)) FAIL("out of memory");
            uint32_t x[] = {3u << 16 | OpExecutionMode, in[2], PF_EarlyFragmentTests}; if (!put_n(o, x, 3)) FAIL("out of memory");
            i += len; continue;
        }
        if (op == OpLabel) { cur = cur_orig = in[1]; ndone = 0; if (!put_n(o, in, len)) FAIL("out of memory"); i += len; continue; }
        if (op == OpPhi && last) {   // a parent block that was split ends in its last piece
            if (!put_n(o, in, 3)) FAIL("out of memory");
            for (uint32_t k = 3; k + 1 < len; k += 2) { uint32_t par = in[k + 1]; if (!put(o, in[k]) || !put(o, par < bound && last[par] ? last[par] : par)) FAIL("out of memory"); }
            i += len; continue;
        }
        if (in_fn && (op == OpAccessChain || op == OpInBoundsAccessChain) && len == 5 && in[3] < bound && pool[in[3]]) {
            uint32_t x = in[4]; int seen = 0;
            for (int k = 0; k < ndone; k++) if (done[k] == x) seen = 1;
            if (!seen) {
                if (ndone < 16) done[ndone++] = x;
                (*sites)++;
                int header = 0;
                for (size_t j = i; j < nw;) { uint32_t oj = w[j] & 0xffff; if (oj == OpLoopMerge) header = 1; if (is_term(oj)) break; j += w[j] >> 16; }
                uint32_t iu = x;
                if (rt[x] != t_u32) { iu = nb++; uint32_t y[] = {4u << 16 | OpBitcast, t_u32, iu, x}; if (!put_n(o, y, 4)) FAIL("out of memory"); }
                uint32_t m = nb++, wi = nb++, bt = nb++, bit = nb++, p = nb++;
                uint32_t y[] = {5u << 16 | PF_BitwiseAnd, t_u32, m, iu, cmask, 5u << 16 | PF_ShiftRightLogical, t_u32, wi, m, c5, 5u << 16 | PF_BitwiseAnd, t_u32, bt, m, c31,
                                5u << 16 | PF_ShiftLeftLogical, t_u32, bit, c1, bt, 6u << 16 | OpAccessChain, p_uni_u32, p, fbv, c0, wi};
                if (!put_n(o, y, sizeof y / 4)) FAIL("out of memory");
                if (header) { uint32_t r = nb++, z[] = {7u << 16 | PF_AtomicOr, t_u32, r, p, c1, c0, bit}; if (!put_n(o, z, 7)) FAIL("out of memory"); }   // (scope Device, semantics None)
                else {
                    uint32_t old = nb++, has = nb++, clr = nb++, a = nb++, l = nb++, r = nb++;
                    uint32_t z[] = {4u << 16 | OpLoad, t_u32, old, p, 5u << 16 | PF_BitwiseAnd, t_u32, has, old, bit, 5u << 16 | OpIEqual, t_bool, clr, has, c0,
                                    3u << 16 | OpSelectionMerge, l, 0, 4u << 16 | OpBranchConditional, clr, a, l, 2u << 16 | OpLabel, a,
                                    7u << 16 | PF_AtomicOr, t_u32, r, p, c1, c0, bit, 2u << 16 | OpBranch, l, 2u << 16 | OpLabel, l};
                    if (!put_n(o, z, sizeof z / 4)) FAIL("out of memory");
                    cur = l; if (rec && cur_orig < bound) rec[cur_orig] = l;
                }
            }
        }
        if (!put_n(o, in, len)) FAIL("out of memory");
        i += len;
    }
    (void)cur;
    o->w[3] = nb;
    if (early) *early = add_early ? kind : 0;
    free(psc); free(rt); free(dset); free(dbind); free(ity); free(bi); free(vsc); free(pool);
    return 1;
none:   // nothing to rewrite
    free(psc); free(rt); free(dset); free(dbind); free(ity); free(bi); free(vsc); free(pool);
    return 0;
fail:
    free(psc); free(rt); free(dset); free(dbind); free(ity); free(bi); free(vsc); free(pool);
    return -1;
#undef FAIL
}
uint32_t *vka_spv_pool_fb(const uint32_t *w, size_t nw, uint32_t set, uint32_t tex_binding, uint32_t fb_set, uint32_t fb_binding, unsigned flags, uint32_t alpha_spec, size_t *out_nw, int *sites, int *early, char *err, size_t errn) {
    int s0 = 0, e0 = 0; if (!sites) sites = &s0; if (!early) early = &e0;
    *sites = 0; *early = 0; if (errn) err[0] = 0;
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    uint32_t *rec = calloc(w[3], 4); vec_t o = {0};
    if (!rec) { snprintf(err, errn, "out of memory"); return NULL; }
    int r = pf_pass(w, nw, set, tex_binding, fb_set, fb_binding, flags, alpha_spec, NULL, rec, &o, sites, early, err, errn);
    if (r <= 0) { free(rec); free(o.w); *sites = 0; return NULL; }   // (0: no pool read, err empty)
    free(o.w); o = (vec_t){0}; *sites = 0;
    r = pf_pass(w, nw, set, tex_binding, fb_set, fb_binding, flags, alpha_spec, rec, NULL, &o, sites, early, err, errn);
    free(rec);
    if (r <= 0) { free(o.w); *sites = 0; return NULL; }
    *out_nw = o.n;
    return o.w;
}

// vka_spv_input_remap: a pixel shader drawn behind another stage than the one it was made for. A depth-only prepass whose own mesh modules Qualcomm's driver draws wrong
// is drawn with its colour pass's mesh module instead (vka_draw.c mesh_cut, profile mesh_prepass_cut): that module writes the values the prepass's pixel shader reads at
// other locations, and some not at all. So each user Input variable at location L (L < 16) moves to location (map >> 4L) & 0xf, or, where that nibble is 0xf, becomes a
// Private vec4 holding (0, 0, 0, 1): what Maxwell reads for a generic attribute no earlier stage writes, and what a vertex shader's padded outputs give (vk_android_spv.py
// init_outputs). Its decorations go, and before SPIR-V 1.4 it leaves the entry point's interface; access chains into it are retyped as Private pointers
uint32_t *vka_spv_input_remap(const uint32_t *w, size_t nw, uint64_t map, size_t *out_nw, uint32_t *moved, uint32_t *consts, char *err, size_t errn) {
    *moved = *consts = 0; if (errn) err[0] = 0;
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    uint32_t bound = w[3], ver = w[1];
    uint32_t *loc = calloc(bound, 4), *ptr_sc = calloc(bound, 4), *ptr_to = calloc(bound, 4), *var_ty = calloc(bound, 4);
    uint8_t *kind = calloc(bound, 1);   // 1 an Input variable with a location, 2 a built-in, 4 a constant input (or a pointer into one), 8 a moved input
    vec_t o = {0}; char *e = err;
    if (!loc || !ptr_sc || !ptr_to || !var_ty || !kind) { snprintf(e, errn, "out of memory"); goto fail; }
    for (uint32_t i = 0; i < bound; i++) loc[i] = ~0u;
    uint32_t t_f32 = 0, t_v4f = 0;
    for (size_t i = 5; i < nw;) {   // pass 1: types, Input variables, their locations
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) { snprintf(e, errn, "bad instruction at word %zu", i); goto fail; }
        if (op == OpDecorate && len >= 4 && w[i + 1] < bound) { if (w[i + 2] == DecLocation) loc[w[i + 1]] = w[i + 3]; else if (w[i + 2] == 11) kind[w[i + 1]] |= 2; }
        else if (op == OpTypeFloat && len >= 3 && w[i + 2] == 32 && !t_f32) t_f32 = w[i + 1];
        else if (op == OpTypeVector && len >= 4 && w[i + 2] == t_f32 && t_f32 && w[i + 3] == 4 && !t_v4f) t_v4f = w[i + 1];
        else if (op == OpTypePointer && len >= 4 && w[i + 1] < bound) { ptr_sc[w[i + 1]] = w[i + 2]; ptr_to[w[i + 1]] = w[i + 3]; }
        else if (op == OpVariable && len >= 4 && w[i + 2] < bound && w[i + 3] == SCInput) var_ty[w[i + 2]] = w[i + 1];
        i += len;
    }
    uint16_t taken = 0;
    for (uint32_t v = 0; v < bound; v++) {
        if (!var_ty[v] || (kind[v] & 2)) continue;
        if (loc[v] >= 16) { snprintf(e, errn, "input %u at location %u (%s)", v, loc[v], loc[v] == ~0u ? "none" : "past 15"); goto fail; }
        uint32_t to = (uint32_t)(map >> (4 * loc[v])) & 0xf;
        if (to == 0xf) {
            if (ptr_to[var_ty[v]] != t_v4f || !t_v4f) { snprintf(e, errn, "input at location %u is not a float vec4", loc[v]); goto fail; }
            kind[v] |= 4; (*consts) |= 1u << loc[v];
        } else {
            if (taken >> to & 1) { snprintf(e, errn, "two inputs moved to location %u", to); goto fail; }
            taken |= (uint16_t)(1u << to);
            if (to != loc[v]) { kind[v] |= 8; (*moved) |= 1u << loc[v]; loc[v] = to; }
        }
    }
    if (!*consts && !*moved) { e[0] = 0; goto fail; }
    // Pass 2: pointers derived from a constant input (access chains into it), and refusals: a pointer to it stored, copied, passed or selected
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 4 && w[i + 3] < bound && (kind[w[i + 3]] & 4)) {
            if (ptr_sc[w[i + 1]] != SCInput) { snprintf(e, errn, "access chain %u into a constant input with a pointer of another storage class", w[i + 2]); goto fail; }
            kind[w[i + 2]] |= 4;
            continue;
        }
        uint32_t from = op == 62 /*OpStore*/ || op == 63 /*OpCopyMemory*/ ? 1 : op == 57 /*OpFunctionCall*/ ? 4 : op == 83 /*OpCopyObject*/ || op == 67 /*OpPtrAccessChain*/ ? 3
                      : op == 245 /*OpPhi*/ || op == 169 /*OpSelect*/ ? 3 : 0;
        for (uint32_t k = from; from && k < len; k++) if (w[i + k] < bound && (kind[w[i + k]] & 4)) { snprintf(e, errn, "a constant input's pointer used by opcode %u", op); goto fail; }
    }
    // New ids: a Private pointer per pointee a constant input or a chain into one has, the constants 0.0, 1.0 and (0, 0, 0, 1)
    uint32_t nb = bound, priv_of[8][2], npriv = 0;   // [pointee, Private pointer]
    for (uint32_t v = 0; v < bound; v++) {
        if (!(kind[v] & 4)) continue;
        if (!var_ty[v] || (kind[v] & 2)) continue;
        uint32_t pt = ptr_to[var_ty[v]]; int f = 0; for (uint32_t k = 0; k < npriv; k++) f |= priv_of[k][0] == pt;
        if (!f) { if (npriv == 8) { snprintf(e, errn, "too many pointee types"); goto fail; } priv_of[npriv][0] = pt; priv_of[npriv++][1] = nb++; }
    }
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff;
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && w[i + 2] < bound && (kind[w[i + 2]] & 4)) {
            uint32_t pt = ptr_to[w[i + 1]]; int f = 0;
            for (uint32_t k = 0; k < npriv; k++) f |= priv_of[k][0] == pt;
            if (!f) { if (npriv == 8) { snprintf(e, errn, "too many pointee types"); goto fail; } priv_of[npriv][0] = pt; priv_of[npriv++][1] = nb++; }
        }
    }
    uint32_t c0 = 0, c1 = 0, cc = 0;
    if (*consts) { c0 = nb++; c1 = nb++; cc = nb++; }
    // Pass 3: the module
    put_n(&o, w, 5); o.w[3] = nb;
    int decl_done = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpEntryPoint && ver < 0x00010400) {
            size_t at = o.n; if (!put(&o, 0)) goto oom;
            uint32_t k = 3; while (k < len && (w[i + k] & 0xff000000u) && (w[i + k] & 0xff) && (w[i + k] >> 8 & 0xff) && (w[i + k] >> 16 & 0xff)) k++;   // the name's words (a word with a zero byte ends it)
            k++; if (k > len) k = len;
            for (uint32_t j = 1; j < k; j++) if (!put(&o, w[i + j])) goto oom;
            for (uint32_t j = k; j < len; j++) if (!(w[i + j] < bound && (kind[w[i + j]] & 4) && var_ty[w[i + j]])) { if (!put(&o, w[i + j])) goto oom; }
            o.w[at] = (uint32_t)(o.n - at) << 16 | OpEntryPoint;
        } else if ((op == OpDecorate || op == OpDecorateId || op == OpDecorateString) && len >= 3 && w[i + 1] < bound && (kind[w[i + 1]] & 4) && var_ty[w[i + 1]]) {
            /* dropped: a Private variable takes no interface decoration */
        } else if (op == OpDecorate && len >= 4 && w[i + 2] == DecLocation && w[i + 1] < bound && (kind[w[i + 1]] & 8)) {
            if (!put_n(&o, w + i, 3) || !put(&o, loc[w[i + 1]])) goto oom;
        } else if (op == OpVariable && len >= 4 && w[i + 2] < bound && (kind[w[i + 2]] & 4) && var_ty[w[i + 2]]) {
            if (!decl_done) {   // the new types and constants, before the first constant input (its pointee types are declared before it)
                for (uint32_t k = 0; k < npriv; k++) { uint32_t x[] = {4u << 16 | OpTypePointer, priv_of[k][1], SCPrivate, priv_of[k][0]}; if (!put_n(&o, x, 4)) goto oom; }
                uint32_t x[] = {4u << 16 | OpConstant, t_f32, c0, 0, 4u << 16 | OpConstant, t_f32, c1, 0x3f800000u, 7u << 16 | OpConstantComposite, t_v4f, cc, c0, c0, c0, c1};
                if (!put_n(&o, x, sizeof x / 4)) goto oom;
                decl_done = 1;
            }
            uint32_t pp = 0; for (uint32_t k = 0; k < npriv; k++) if (priv_of[k][0] == ptr_to[w[i + 1]]) pp = priv_of[k][1];
            uint32_t x[] = {5u << 16 | OpVariable, pp, w[i + 2], SCPrivate, cc};
            if (!put_n(&o, x, 5)) goto oom;
        } else if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 4 && w[i + 2] < bound && (kind[w[i + 2]] & 4)) {
            uint32_t pp = 0; for (uint32_t k = 0; k < npriv; k++) if (priv_of[k][0] == ptr_to[w[i + 1]]) pp = priv_of[k][1];
            if (!put(&o, w[i]) || !put(&o, pp) || !put_n(&o, w + i + 2, len - 2)) goto oom;
        } else if (!put_n(&o, w + i, len)) goto oom;
        i += len;
    }
    free(loc); free(ptr_sc); free(ptr_to); free(var_ty); free(kind);
    *out_nw = o.n;
    return o.w;
oom:
    snprintf(e, errn, "out of memory");
fail:
    free(loc); free(ptr_sc); free(ptr_to); free(var_ty); free(kind); free(o.w);
    return NULL;
}

// vka_spv_rawload: the 16-byte raw global memory loads of a shader read through the pool table entry kept last (docs/reference/shaders.md, Raw global memory loads one
// block each on Turnip). The translator reads guest memory at an address the shader loaded from memory through a helper H(lo, hi): it finds the pool that holds the 64-bit
// address in the pool table (a uniform or storage buffer of 8-word entries: start, end and delta as lo / hi pairs, a 2 MiB chunk hint, a spare word; entry 0's words 6
// and 7 the sink's address), adds that entry's delta and loads through a physical pointer. vk_android_spv.py cache_raw_loads rewrites the helpers of one word at build
// time; those of 16 bytes (a uvec4 load: words 1..3 stored to a Private array, word 0 returned) were left, and Mesa Turnip inlines each of their calls (61 in Ocarina of
// Time's vertex shader b1f06157308e3b22) with its branches and its 13-step search loop, and its register allocator spills around every block.
// Mode 1 adds G(lo, hi), which every call of H now calls: six Private words K0..K5 hold the start, end and delta of the entry H chose last (at first an empty entry:
// start ~0, end 0); when the address lies in it G loads through its delta at once (no table read, one likely-taken branch), else it calls H and copies the entry H chose
// (H's index variable L: table words 8L .. 8L+5) into K. Why this gives H's words exactly: H's own first decision is "the entry chosen last holds the address" (start <= a <
// end on entry L), and then it stores L unchanged, loads through that entry's delta and writes the same Private words. K0..K5 are exactly that entry's six words, refreshed
// after every call of H, which is the only place L changes (a module where anything else touches L, or writes the table, is refused), and H is now called only from G's
// cold path; any other address goes through H itself. Mode 9 is a diagnostic with a wrong picture: every raw load (the wide helper's, and the one-word functions
// cache_raw_loads made) reads the table's sink with no lookup, the bound of what a cheaper lookup can give. NULL with err empty: no wide helper, no call of it, or another
// mode; NULL with err: a function that looks like a wide helper is refused (the module is then used as it is)
enum { RL_SCFunction = 7, RL_CompositeExtract = 81, RL_IMul = 132, RL_LogicalOr = 166, RL_LogicalAnd = 167, RL_UGreaterThan = 172, RL_UGreaterThanEqual = 174,
       RL_ULessThan = 176, RL_BitwiseAnd = 199, RL_EmitVertex = 218, RL_EndStreamPrimitive = 221, RL_ControlBarrier = 224, RL_MemoryBarrier = 225, RL_AtomicLoad = 227,
       RL_AtomicXor = 242, RL_MAXST = 4, RL_MAXMEM = 4, RL_MAXPRIV = 32, RL_MAXEXT = 16, RL_MAXCAST = 8 };
enum { RLC_FF0 = 9, RLC_ONES = 10, RLC_N = 11 };   // the uint constants G uses: 0..8 at their value, 0xff0, 0xffffffff
#define RLI(n, op) ((uint32_t)(n) << 16 | (uint32_t)(op))
#define RE(...) do { uint32_t x_[] = {__VA_ARGS__}; if (!put_n(o, x_, sizeof x_ / 4)) return 0; } while (0)
typedef struct { const uint32_t *w; size_t nw, first_fn; uint32_t bound, *at; } rl_mod;   // at[id]: the word where id is defined (0: nowhere)
typedef struct {   // the wide helper's facts: its function, types, physical pointer type and load, table, index variable, Private words and returned component
    uint32_t fn, ftype, ret, pt[2], pptr, vty, mem[RL_MAXMEM], nmem, tb, tp, c0, l, lptr, a, nst, st_t[RL_MAXST], st_j[RL_MAXST], st_k[RL_MAXST], r;
} rl_helper;
typedef struct { uint32_t t_bool, u32, v2, u64, c[RLC_N], k[6]; } rl_ids;
static uint32_t rl_w(const rl_mod *m, uint32_t id, uint32_t k) {   // word k of the instruction that defines id; 0 when there is none, or it is shorter
    if (id >= m->bound || !m->at[id]) return 0;
    const uint32_t *in = m->w + m->at[id]; return k < (in[0] >> 16) ? in[k] : 0;
}
static uint32_t rl_op(const rl_mod *m, uint32_t id) { return rl_w(m, id, 0) & 0xffff; }
static int rl_i32(const rl_mod *m, uint32_t t) { return rl_op(m, t) == OpTypeInt && rl_w(m, t, 2) == 32; }
static int rl_u32(const rl_mod *m, uint32_t t) { return rl_i32(m, t) && rl_w(m, t, 3) == 0; }
static int rl_v4u(const rl_mod *m, uint32_t t) { return rl_op(m, t) == OpTypeVector && rl_w(m, t, 3) == 4 && rl_u32(m, rl_w(m, t, 2)); }
static uint32_t rl_gvar(const rl_mod *m, uint32_t v) { return rl_op(m, v) == OpVariable && m->at[v] < m->first_fn ? rl_w(m, v, 3) : ~0u; }   // a module-level variable's storage class
static uint32_t rl_pointee(const rl_mod *m, uint32_t pt, uint32_t sc) { return rl_op(m, pt) == OpTypePointer && rl_w(m, pt, 2) == sc ? rl_w(m, pt, 3) : 0; }
static int rl_uses(const uint32_t *in, uint32_t id) {   // how many of a function body instruction's id operands are id
    uint32_t op = in[0] & 0xffff, len = in[0] >> 16, n = 0;
    for (uint32_t k = op == OpVariable ? 4 : no_result(op) ? 1 : 3; k < len; k++) n += in[k] == id && !pf_lit(op, k);
    return (int)n;
}
static uint32_t rl_params(const rl_mod *m, size_t a, size_t e, uint32_t pt[2], size_t *body) {   // a function's parameter count, the first two's types, where its body starts
    const uint32_t *w = m->w; size_t b = a + (w[a] >> 16); uint32_t np = 0;
    for (; b < e && (w[b] & 0xffff) == OpFunctionParameter; b += w[b] >> 16) { if (np < 2) pt[np] = (w[b] >> 16) >= 3 ? w[b + 1] : 0; np++; }
    *body = b; return np;
}
#define RFAIL(...) do { int k_ = snprintf(err, errn, "wide raw load helper %u: ", h->fn); if (k_ > 0 && (size_t)k_ < errn) snprintf(err + k_, errn - (size_t)k_, __VA_ARGS__); return -1; } while (0)
// The function [a, e) as the wide helper: 0 not one (no physical uvec4 pointer, or not int (int, int)), 1 it is (h filled), -1 it looks like one and is refused (err)
static int rl_analyse(const rl_mod *m, size_t a, size_t e, rl_helper *h, char *err, size_t errn) {
    const uint32_t *w = m->w; int cand = 0, ncu = 0, nuse = 0, nch = 0, nret = 0; size_t body, cu = 0, ld = 0;
    for (size_t i = a; i < e; i += w[i] >> 16)
        if ((w[i] & 0xffff) == OpConvertUToPtr && (w[i] >> 16) >= 4 && rl_v4u(m, rl_pointee(m, w[i + 1], SCPhysicalStorageBuffer))) cand = 1;
    if (!cand || (w[a] >> 16) < 5) return 0;
    memset(h, 0, sizeof *h); h->fn = w[a + 2]; h->ret = w[a + 1]; h->ftype = w[a + 4];
    // 1: int H(int lo, int hi), 32-bit, either signedness
    if (rl_params(m, a, e, h->pt, &body) != 2 || !rl_i32(m, h->ret) || !rl_i32(m, h->pt[0]) || !rl_i32(m, h->pt[1])) return 0;
    // 2: one physical pointer, to a uvec4, read by one load (its memory operands kept for G's loads)
    for (size_t i = a; i < e; i += w[i] >> 16) if ((w[i] & 0xffff) == OpConvertUToPtr) { ncu++; cu = i; }
    if (ncu != 1 || (w[cu] >> 16) < 4) RFAIL("%d physical pointers", ncu);
    h->pptr = w[cu + 1]; uint32_t ptr = w[cu + 2];
    for (size_t i = body; i < e; i += w[i] >> 16) { int u = rl_uses(w + i, ptr); if (u) { nuse += u; ld = i; } }
    if (nuse != 1 || (w[ld] & 0xffff) != OpLoad || (w[ld] >> 16) < 4 || w[ld + 3] != ptr) RFAIL("its physical pointer is not read by one load");
    h->vty = w[ld + 1]; uint32_t v = w[ld + 2]; h->nmem = (w[ld] >> 16) - 4;
    if (h->nmem > RL_MAXMEM) RFAIL("%u words of memory operands", h->nmem);
    memcpy(h->mem, w + ld + 4, h->nmem * 4);
    // 3: nothing called, nothing written but Private / Function variables (directly or through one access chain), no barrier, emit or end of the invocation
    for (size_t i = body; i < e; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == OpFunctionCall || op == OpCopyMemory || op == OpCopyMemorySized || op == OpImageWrite || (op >= RL_AtomicLoad && op <= RL_AtomicXor) || op == RL_ControlBarrier
            || op == RL_MemoryBarrier || op == OpKill || (op >= RL_EmitVertex && op <= RL_EndStreamPrimitive)) RFAIL("opcode %u", op);
        if (op != OpStore) continue;
        uint32_t p = len >= 3 ? w[i + 1] : 0;
        if (rl_op(m, p) == OpAccessChain || rl_op(m, p) == OpInBoundsAccessChain) p = rl_w(m, p, 3);
        uint32_t sc = rl_op(m, p) == OpVariable ? rl_w(m, p, 3) : ~0u;
        if (sc != SCPrivate && sc != RL_SCFunction) RFAIL("a store to storage class %d", (int)sc);
    }
    // 4: the pool table read as [Tb, 0, word] with one uint pointer type, Tb the only Uniform / StorageBuffer variable it reads
    for (size_t i = body; i < e; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op != OpAccessChain && op != OpInBoundsAccessChain) || len < 4) continue;
        uint32_t sc = rl_gvar(m, w[i + 3]);
        if (sc != SCUniform && sc != SCStorageBuffer) continue;
        if (!h->tb) { h->tb = w[i + 3]; h->tp = w[i + 1]; h->c0 = len >= 5 ? w[i + 4] : 0; }
        if (op != OpAccessChain || len != 6 || w[i + 3] != h->tb || w[i + 1] != h->tp || rl_op(m, w[i + 4]) != OpConstant || rl_w(m, w[i + 4], 3) != 0)
            RFAIL("a buffer read that is not [table, 0, word] of one table");
        nch++;
    }
    if (nch < 6 || !rl_u32(m, rl_pointee(m, h->tp, rl_gvar(m, h->tb)))) RFAIL("%d table reads, or not of a uint", nch);
    // 5: the index of the entry chosen last: the one module-level Private uint H both loads and stores, stored once
    uint32_t pv[RL_MAXPRIV], pl[RL_MAXPRIV], ps[RL_MAXPRIV], npv = 0;
    for (size_t i = body; i < e; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16, x = op == OpLoad && len >= 4 ? w[i + 3] : op == OpStore && len >= 3 ? w[i + 1] : 0, k = 0;
        if (!x || rl_gvar(m, x) != SCPrivate || !rl_u32(m, rl_pointee(m, rl_w(m, x, 1), SCPrivate))) continue;
        while (k < npv && pv[k] != x) k++;
        if (k == npv) { if (npv == RL_MAXPRIV) RFAIL("too many Private words"); pv[k] = x; pl[k] = ps[k] = 0; npv++; }
        if (op == OpLoad) pl[k]++; else ps[k]++;
    }
    for (uint32_t k = 0; k < npv; k++) if (pl[k] && ps[k]) {
        if (h->l) RFAIL("two Private words both loaded and stored");
        if (ps[k] != 1) RFAIL("its index stored %u times", ps[k]);
        h->l = pv[k]; h->lptr = rl_w(m, pv[k], 1);
    }
    if (!h->l) RFAIL("no index of the entry chosen last");
    // 6: the load's block: words of the load stored to a Private array A at constant indexes, one returned (through bit-casts)
    size_t bs = body, be = 0; uint32_t ex[RL_MAXEXT], ek[RL_MAXEXT], nex = 0;
    for (size_t i = body; i < e && i <= ld; i += w[i] >> 16) if ((w[i] & 0xffff) == OpLabel) bs = i;
    for (size_t i = bs; i < e && !be; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op == RL_CompositeExtract && len == 5 && w[i + 3] == v) {
            if (nex == RL_MAXEXT || w[i + 4] > 3) RFAIL("a word of its load not understood");
            ex[nex] = w[i + 2]; ek[nex++] = w[i + 4];
        } else if (op == OpStore) {
            uint32_t p = w[i + 1], val = len >= 3 ? w[i + 2] : 0, k = 0, base = rl_w(m, p, 3);
            while (k < nex && ex[k] != val) k++;
            if (k == nex || rl_op(m, p) != OpAccessChain || rl_w(m, p, 0) >> 16 != 5 || rl_gvar(m, base) != SCPrivate || rl_op(m, rl_w(m, p, 4)) != OpConstant
                || (h->a && base != h->a) || h->nst == RL_MAXST) RFAIL("a store in its load's block that is not a word of the load into one Private array");
            h->a = base; h->st_t[h->nst] = rl_w(m, p, 1); h->st_j[h->nst] = rl_w(m, p, 4); h->st_k[h->nst++] = ek[k];
        } else if (op == OpReturnValue && len >= 2) {
            uint32_t x = w[i + 1], k = 0;
            for (int c = 0; c < RL_MAXCAST && (rl_op(m, x) == OpBitcast || rl_op(m, x) == OpCopyObject); c++) x = rl_w(m, x, 3);
            while (k < nex && ex[k] != x) k++;
            if (k == nex) RFAIL("its load's block returns another value than a word of the load");
            h->r = ek[k]; nret++;
        }
        if (is_term(op)) be = i;
    }
    if (nret != 1) RFAIL("%d returns in its load's block", nret);
    return 1;
}
#undef RFAIL
// mode 9: a function of the one-word loads cache_raw_loads made: uvec4 F(int lo, int hi) with a physical pointer and no call (pt: its parameters' types)
static int rl_rawv4(const rl_mod *m, size_t a, size_t e, uint32_t vty, uint32_t pt[2]) {
    const uint32_t *w = m->w; size_t body; int cu = 0;
    if ((w[a] >> 16) < 5 || w[a + 1] != vty || rl_params(m, a, e, pt, &body) != 2 || !rl_i32(m, pt[0]) || !rl_i32(m, pt[1])) return 0;
    for (size_t i = body; i < e; i += w[i] >> 16) { uint32_t op = w[i] & 0xffff; if (op == OpFunctionCall) return 0; cu |= op == OpConvertUToPtr; }
    return cu;
}
// Emitters for G: each returns 0 when out of memory (ids from *nb)
static uint32_t rl_as_u32(vec_t *o, uint32_t *nb, const rl_ids *t, uint32_t ty, uint32_t p) {   // p, a 32-bit int of type ty, as the uint type
    if (ty == t->u32) return p;
    uint32_t r = (*nb)++; RE(RLI(4, OpBitcast), t->u32, r, p); return r;
}
static int rl_add(vec_t *o, uint32_t *nb, const rl_ids *t, uint32_t lo, uint32_t hi, uint32_t dlo, uint32_t dhi, uint32_t *al, uint32_t *ah) {   // (ah:al) = (hi:lo) + (dhi:dlo), dhi 0: none
    uint32_t c = (*nb)++, cy = (*nb)++, s = dhi ? (*nb)++ : hi; *al = (*nb)++; *ah = (*nb)++;
    RE(RLI(5, OpIAdd), t->u32, *al, lo, dlo, RLI(5, RL_ULessThan), t->t_bool, c, *al, lo, RLI(6, OpSelect), t->u32, cy, c, t->c[1], t->c[0]);
    if (dhi) RE(RLI(5, OpIAdd), t->u32, s, hi, dhi);
    RE(RLI(5, OpIAdd), t->u32, *ah, s, cy);
    return 1;
}
static uint32_t rl_load(vec_t *o, uint32_t *nb, const rl_helper *h, const rl_ids *t, uint32_t al, uint32_t ah) {   // the uvec4 at (ah:al), loaded as H loads it
    uint32_t cc = (*nb)++, a64 = (*nb)++, p = (*nb)++, v = (*nb)++;
    RE(RLI(5, OpCompositeConstruct), t->v2, cc, al, ah, RLI(4, OpBitcast), t->u64, a64, cc, RLI(4, OpConvertUToPtr), h->pptr, p, a64, RLI(4 + h->nmem, OpLoad), h->vty, v, p);
    return put_n(o, h->mem, h->nmem) ? v : 0;
}
static uint32_t rl_words(vec_t *o, uint32_t *nb, const rl_helper *h, const rl_ids *t, uint32_t v) {   // H's Private words from v; the value H returns
    for (uint32_t s = 0; s < h->nst; s++) {
        uint32_t x = (*nb)++, p = (*nb)++;
        RE(RLI(5, RL_CompositeExtract), t->u32, x, v, h->st_k[s], RLI(5, OpAccessChain), h->st_t[s], p, h->a, h->st_j[s], RLI(3, OpStore), p, x);
    }
    uint32_t x = (*nb)++; RE(RLI(5, RL_CompositeExtract), t->u32, x, v, h->r);
    if (h->ret == t->u32) return x;
    uint32_t r = (*nb)++; RE(RLI(4, OpBitcast), h->ret, r, x); return r;
}
static int rl_begin(vec_t *o, uint32_t ret, uint32_t id, uint32_t ft, const uint32_t pt[2], uint32_t plo, uint32_t phi, uint32_t lbl) {
    RE(RLI(5, OpFunction), ret, id, 0, ft, RLI(3, OpFunctionParameter), pt[0], plo, RLI(3, OpFunctionParameter), pt[1], phi, RLI(2, OpLabel), lbl); return 1;
}
static int rl_emit_g1(vec_t *o, uint32_t *nb, const rl_helper *h, const rl_ids *t, uint32_t g) {   // mode 1: the kept entry, else H and the entry it chose
    uint32_t plo = (*nb)++, phi = (*nb)++, l0 = (*nb)++, lf = (*nb)++, lc = (*nb)++, lm = (*nb)++, k[6], b[11], al, ah;
    if (!rl_begin(o, h->ret, g, h->ftype, h->pt, plo, phi, l0)) return 0;
    uint32_t lo = rl_as_u32(o, nb, t, h->pt[0], plo), hi = lo ? rl_as_u32(o, nb, t, h->pt[1], phi) : 0;
    if (!hi) return 0;
    for (int n = 0; n < 6; n++) { k[n] = (*nb)++; RE(RLI(4, OpLoad), t->u32, k[n], t->k[n]); }
    for (int n = 0; n < 11; n++) b[n] = (*nb)++;
    // start <= a: hi > k1 || (hi == k1 && lo >= k0); a < end: hi < k3 || (hi == k3 && lo < k2)
    RE(RLI(5, RL_UGreaterThan), t->t_bool, b[0], hi, k[1], RLI(5, OpIEqual), t->t_bool, b[1], hi, k[1], RLI(5, RL_UGreaterThanEqual), t->t_bool, b[2], lo, k[0],
       RLI(5, RL_LogicalAnd), t->t_bool, b[3], b[1], b[2], RLI(5, RL_LogicalOr), t->t_bool, b[4], b[0], b[3],
       RLI(5, RL_ULessThan), t->t_bool, b[5], hi, k[3], RLI(5, OpIEqual), t->t_bool, b[6], hi, k[3], RLI(5, RL_ULessThan), t->t_bool, b[7], lo, k[2],
       RLI(5, RL_LogicalAnd), t->t_bool, b[8], b[6], b[7], RLI(5, RL_LogicalOr), t->t_bool, b[9], b[5], b[8], RLI(5, RL_LogicalAnd), t->t_bool, b[10], b[4], b[9],
       RLI(3, OpSelectionMerge), lm, 0, RLI(4, OpBranchConditional), b[10], lf, lc, RLI(2, OpLabel), lf);
    if (!rl_add(o, nb, t, lo, hi, k[4], k[5], &al, &ah)) return 0;
    uint32_t v = rl_load(o, nb, h, t, al, ah), r0 = v ? rl_words(o, nb, h, t, v) : 0;
    if (!r0) return 0;
    uint32_t r1 = (*nb)++, i = (*nb)++, i8 = (*nb)++, r = (*nb)++;
    RE(RLI(2, OpBranch), lm, RLI(2, OpLabel), lc, RLI(6, OpFunctionCall), h->ret, r1, h->fn, plo, phi, RLI(4, OpLoad), t->u32, i, h->l, RLI(5, RL_IMul), t->u32, i8, i, t->c[8]);
    for (uint32_t n = 0; n < 6; n++) {   // the entry H chose: table words 8L + n
        uint32_t x = (*nb)++, p = (*nb)++, y = (*nb)++;
        RE(RLI(5, OpIAdd), t->u32, x, i8, t->c[n], RLI(6, OpAccessChain), h->tp, p, h->tb, h->c0, x, RLI(4, OpLoad), t->u32, y, p, RLI(3, OpStore), t->k[n], y);
    }
    RE(RLI(2, OpBranch), lm, RLI(2, OpLabel), lm, RLI(7, OpPhi), h->ret, r, r0, lf, r1, lc, RLI(2, OpReturnValue), r, RLI(1, OpFunctionEnd));
    return 1;
}
// mode 9: straight line, the sink's address (table words 6, 7) + (lo & 0xff0); wide: H's Private words and return value, else the uvec4 itself
static int rl_emit_g9(vec_t *o, uint32_t *nb, const rl_helper *h, const rl_ids *t, uint32_t g, uint32_t ret, uint32_t ft, const uint32_t pt[2], int wide) {
    uint32_t plo = (*nb)++, phi = (*nb)++, l0 = (*nb)++, p6 = (*nb)++, p7 = (*nb)++, sl = (*nb)++, sh = (*nb)++, off = (*nb)++, al, ah;
    if (!rl_begin(o, ret, g, ft, pt, plo, phi, l0)) return 0;
    uint32_t lo = rl_as_u32(o, nb, t, pt[0], plo);
    if (!lo) return 0;
    RE(RLI(6, OpAccessChain), h->tp, p6, h->tb, h->c0, t->c[6], RLI(4, OpLoad), t->u32, sl, p6, RLI(6, OpAccessChain), h->tp, p7, h->tb, h->c0, t->c[7], RLI(4, OpLoad), t->u32, sh, p7,
       RLI(5, RL_BitwiseAnd), t->u32, off, lo, t->c[RLC_FF0]);
    if (!rl_add(o, nb, t, sl, sh, off, 0, &al, &ah)) return 0;
    uint32_t v = rl_load(o, nb, h, t, al, ah), r = v && wide ? rl_words(o, nb, h, t, v) : v;
    if (!r) return 0;
    RE(RLI(2, OpReturnValue), r, RLI(1, OpFunctionEnd));
    return 1;
}
uint32_t *vka_spv_rawload(const uint32_t *w, size_t nw, int mode, size_t *out_nw, int *calls, char *err, size_t errn) {
#undef FAIL
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
#define E(...) do { uint32_t x_[] = {__VA_ARGS__}; if (!put_n(&o, x_, sizeof x_ / 4)) FAIL("out of memory"); } while (0)
    rl_mod m = {w, nw, nw, 0, NULL}; vec_t o = {0}; size_t *fa = NULL, *fe = NULL; uint32_t *redir = NULL, *gv = NULL; rl_helper h = {0}; rl_ids t = {0}; int nh = 0, any = 0;
    *calls = 0; if (errn) err[0] = 0;
    if (mode != 1 && mode != 9) return NULL;
    if (nw < 5 || w[0] != 0x07230203 || nw > UINT32_MAX) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    for (size_t i = 5; i < nw;) {   // the common case first: no physical pointer, so no raw load
        uint32_t len = w[i] >> 16;
        if (!len || i + len > nw) { snprintf(err, errn, "bad instruction at word %zu", i); return NULL; }
        any |= (w[i] & 0xffff) == OpConvertUToPtr; i += len;
    }
    if (!any) return NULL;
    m.bound = w[3];
    if (!(m.at = calloc(m.bound ? m.bound : 1, 4))) FAIL("out of memory");
    // Pass 1: definitions, the types G needs, the entry point, the functions
    uint32_t entry = 0; size_t ep_at = 0, nfn = 0, nf = 0;
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16, r = 0;
        if (op == OpFunction) { if (m.first_fn == nw) m.first_fn = i; nfn++; }
        if (i < m.first_fn) {
            if (op >= OpTypeVoid && op <= OpTypeForwardPointer && len >= 2) r = w[i + 1];
            else if ((op == OpConstant || op == OpConstantNull || op == OpVariable || op == OpConstantTrue || op == OpConstantFalse || op == OpConstantComposite) && len >= 3) r = w[i + 2];
            if (op == OpTypeBool && len >= 2) t.t_bool = w[i + 1];
            else if (op == OpTypeInt && len >= 4 && !w[i + 3] && w[i + 2] == 32) t.u32 = w[i + 1];
            else if (op == OpTypeInt && len >= 4 && !w[i + 3] && w[i + 2] == 64) t.u64 = w[i + 1];
            else if (op == OpTypeVector && len >= 4 && t.u32 && w[i + 2] == t.u32 && w[i + 3] == 2) t.v2 = w[i + 1];
            else if (op == OpEntryPoint && len >= 3 && !ep_at) { ep_at = i; entry = w[i + 2]; }
        } else if (op == OpLabel && len >= 2) r = w[i + 1];
        else if (!no_result(op) && len >= 3) r = w[i + 2];
        if (r && r < m.bound) m.at[r] = (uint32_t)i;
    }
    if (!nfn || !ep_at) goto none;
    if (!(fa = malloc(nfn * sizeof *fa)) || !(fe = malloc(nfn * sizeof *fe))) FAIL("out of memory");
    for (size_t i = m.first_fn, open = 0; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff;
        if (op == OpFunction) { if (open || (w[i] >> 16) < 5 || nf == nfn) FAIL("bad function at word %zu", i); fa[nf] = i; open = 1; }
        else if (op == OpFunctionEnd) { if (!open) FAIL("bad function end at word %zu", i); fe[nf++] = i; open = 0; }
        else if (!open) FAIL("an instruction outside a function at word %zu", i);
    }
    if (nf != nfn) FAIL("a function without its end");
    for (size_t f = 0; f < nf; f++) {
        if (w[fa[f] + 2] == entry) continue;
        rl_helper x; int r = rl_analyse(&m, fa[f], fe[f], &x, err, errn);
        if (r < 0) goto fail;
        if (r && nh++) FAIL("more than one wide raw load helper (%u and %u)", h.fn, x.fn);
        if (r) h = x;
    }
    if (!nh) goto none;
    // Nothing else may change the kept entry's truth: L touched or the table written outside H would make K stale
    int nc = 0;
    for (size_t f = 0; f < nf; f++) {
        if (w[fa[f] + 2] == h.fn) continue;
        for (size_t i = fa[f] + (w[fa[f]] >> 16); i < fe[f]; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff, len = w[i] >> 16, p = 0;
            if (rl_uses(w + i, h.l)) FAIL("wide raw load helper %u: its index of the entry chosen last is used outside it", h.fn);
            if (op == OpFunctionCall && len >= 4 && w[i + 3] == h.fn) nc++;
            if ((op == OpStore || op == OpCopyMemory || op == OpCopyMemorySized || op == OpAtomicStore) && len >= 2) p = w[i + 1];
            else if (op > RL_AtomicLoad && op <= RL_AtomicXor && len >= 4) p = w[i + 3];
            for (int c = 0; c < RL_MAXCAST && (rl_op(&m, p) == OpAccessChain || rl_op(&m, p) == OpInBoundsAccessChain || rl_op(&m, p) == OpPtrAccessChain || rl_op(&m, p) == OpCopyObject); c++)
                p = rl_w(&m, p, 3);
            if (p && p == h.tb) FAIL("wide raw load helper %u: the shader writes its pool table", h.fn);
        }
    }
    if (!nc) goto none;
    if (!t.u32) FAIL("no 32-bit unsigned type");
    // New ids: the missing types, the constants, K0..K5 (mode 1), G, and in mode 9 one G9v per function type of the one-word functions
    uint32_t nb = m.bound, mk_bool = t.t_bool ? 0 : nb++, mk_v2 = t.v2 ? 0 : nb++, mk_u64 = t.u64 ? 0 : nb++, g;
    if (mk_bool) t.t_bool = mk_bool; if (mk_v2) t.v2 = mk_v2; if (mk_u64) t.u64 = mk_u64;
    for (int k = 0; k < RLC_N; k++) t.c[k] = nb++;
    if (mode == 1) for (int k = 0; k < 6; k++) t.k[k] = nb++;
    g = nb++;
    if (!(redir = calloc(m.bound, 4)) || !(gv = calloc(nf * 5, 4))) FAIL("out of memory");   // gv: per G9v its id, function type, return type, parameter types
    redir[h.fn] = g; size_t ngv = 0;
    for (size_t f = 0; f < nf && mode == 9; f++) {
        uint32_t fid = w[fa[f] + 2], pt[2], k = 0;
        if (fid == entry || fid == h.fn || fid >= m.bound || !rl_rawv4(&m, fa[f], fe[f], h.vty, pt)) continue;
        while (k < ngv && gv[5 * k + 1] != w[fa[f] + 4]) k++;
        if (k == ngv) { gv[5 * k] = nb++; gv[5 * k + 1] = w[fa[f] + 4]; gv[5 * k + 2] = h.vty; gv[5 * k + 3] = pt[0]; gv[5 * k + 4] = pt[1]; ngv++; }
        redir[fid] = gv[5 * k];
    }
    // Pass 2: copy; the declarations before the first function; K0..K5 in the 1.4 interface; the calls retargeted; then G (and the G9v)
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (i == m.first_fn) {
            static const uint32_t cv[RLC_N] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 0xff0, 0xffffffff};
            if (mk_bool) E(RLI(2, OpTypeBool), mk_bool);
            if (mk_v2) E(RLI(4, OpTypeVector), mk_v2, t.u32, 2);
            if (mk_u64) E(RLI(4, OpTypeInt), mk_u64, 64, 0);
            for (int k = 0; k < RLC_N; k++) E(RLI(4, OpConstant), t.u32, t.c[k], cv[k]);
            for (int k = 0; k < 6 && mode == 1; k++) E(RLI(5, OpVariable), h.lptr, t.k[k], SCPrivate, t.c[k < 2 ? RLC_ONES : 0]);   // an empty entry: start ~0, end 0
        }
        if (i == ep_at && mode == 1 && w[1] >= 0x10400) {   // SPIR-V 1.4: the entry point lists every global variable it uses
            if (!put(&o, RLI(len + 6, OpEntryPoint)) || !put_n(&o, w + i + 1, len - 1) || !put_n(&o, t.k, 6)) FAIL("out of memory");
        } else if (op == OpFunctionCall && len >= 4 && w[i + 3] < m.bound && redir[w[i + 3]]) {
            if (!put_n(&o, w + i, len)) FAIL("out of memory");
            o.w[o.n - len + 3] = redir[w[i + 3]]; (*calls)++;
        } else if (!put_n(&o, w + i, len)) FAIL("out of memory");
        i += len;
    }
    if (mode == 1 ? !rl_emit_g1(&o, &nb, &h, &t, g) : !rl_emit_g9(&o, &nb, &h, &t, g, h.ret, h.ftype, h.pt, 1)) FAIL("out of memory");
    for (size_t k = 0; k < ngv; k++) if (!rl_emit_g9(&o, &nb, &h, &t, gv[5 * k], gv[5 * k + 2], gv[5 * k + 1], gv + 5 * k + 3, 0)) FAIL("out of memory");
    o.w[3] = nb;
    free(m.at); free(fa); free(fe); free(redir); free(gv);
    *out_nw = o.n; return o.w;
none:
    free(m.at); free(fa); free(fe);
    return NULL;
fail:
    free(m.at); free(fa); free(fe); free(redir); free(gv); free(o.w); *calls = 0;
    return NULL;
#undef E
#undef FAIL
}
#undef RE
#undef RLI

// vka_spv_fout_finite: a pixel shader's float colour outputs written as 0 where the value is NaN or infinite. Each store into an Output variable with a Location that is a
// float or a float vector (the whole variable, or one component through a one-index access chain) stores OpSelect(OpIsNan | OpIsInf, 0, value) instead, component-wise for
// a vector. For a shader named by the profile's fs_nan_zero: Ocarina of Time's ground mist (5ad65c0eefd09c7f) divides by a sum that is 0 where the mist's density is 0 and
// writes a NaN colour with alpha 0, which Adreno keeps in the scene colour and the later passes spread into a white cloud (docs/reference/shaders.md "A pixel shader that
// writes NaN with alpha 0 left a white cloud"). A malloc'd copy (*out_nw words, *sites the stores rewritten); NULL with err empty when the module has no such store,
// NULL with the reason in err when an output is used in a way this does not rewrite (an access chain of more than one index, a pointer handed on)
enum { OpIsNan = 156, OpIsInf = 157, OpLogicalOr = 166 };
uint32_t *vka_spv_fout_finite(const uint32_t *w, size_t nw, size_t *out_nw, int *sites, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    uint32_t *cls = NULL, *loc = NULL, *ty = NULL, *ptee = NULL; vec_t o = {0};   // cls[id]: the components (1..4) a store through this pointer writes; ty[type id]: a float type's components
    if (err && errn) err[0] = 0;
    if (sites) *sites = 0;
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    uint32_t bound = w[3];
    if (!(cls = calloc(bound, 4)) || !(loc = calloc(bound, 4)) || !(ty = calloc(bound, 4)) || !(ptee = calloc(bound, 4))) FAIL("out of memory");
    for (uint32_t i = 0; i < bound; i++) loc[i] = ~0u;
    uint32_t t_f32 = 0, t_bool = 0, t_fvec[5] = {0}, t_bvec[5] = {0};
    size_t first_fn = nw;
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) FAIL("bad instruction at word %zu", i);
        if (op == OpDecorate && len >= 4 && w[i + 2] == DecLocation && w[i + 1] < bound) loc[w[i + 1]] = w[i + 3];
        else if (op == OpTypeFloat && len >= 3 && w[i + 2] == 32 && w[i + 1] < bound) { t_f32 = w[i + 1]; ty[t_f32] = 1; t_fvec[1] = t_f32; }
        else if (op == OpTypeBool && len >= 2) t_bool = w[i + 1];
        else if (op == OpTypeVector && len >= 4 && w[i + 3] >= 2 && w[i + 3] <= 4 && w[i + 1] < bound) {
            if (w[i + 2] == t_f32 && t_f32) { ty[w[i + 1]] = w[i + 3]; t_fvec[w[i + 3]] = w[i + 1]; }
            if (w[i + 2] == t_bool && t_bool) t_bvec[w[i + 3]] = w[i + 1];
        }
        else if (op == OpTypePointer && len >= 4 && w[i + 2] == SCOutput && w[i + 1] < bound) ptee[w[i + 1]] = w[i + 3];
        else if (op == OpVariable && len >= 4 && w[i + 3] == SCOutput && w[i + 1] < bound && w[i + 2] < bound && first_fn == nw) {
            uint32_t pt = ptee[w[i + 1]], n = pt < bound ? ty[pt] : 0;
            if (n && loc[w[i + 2]] != ~0u) cls[w[i + 2]] = n | 16;   // (a built-in output such as FragDepth has no Location: left as it is)
        }
        else if (op == OpFunction && first_fn == nw) first_fn = i;
        i += len;
    }
    // The stores to rewrite, and the uses this does not follow
    uint32_t need = 0; int nsites = 0;   // need: bit n = a store of n components
    for (size_t i = first_fn; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 4 && w[i + 3] < bound && cls[w[i + 3]]) {
            if (len != 5 || !(cls[w[i + 3]] & 16) || (cls[w[i + 3]] & 7) < 2 || w[i + 2] >= bound) FAIL("an access chain of %u indexes into a colour output", len - 4);
            cls[w[i + 2]] = 1;   // one component: a pointer to the float
        }
        else if (op == OpStore && len >= 3 && w[i + 1] < bound && cls[w[i + 1]]) { need |= 1u << (cls[w[i + 1]] & 7); nsites++; }
        else if (op == OpFunctionCall || op == OpImageTexelPointer || op == OpCopyMemory || op == OpCopyMemorySized || op == OpPtrAccessChain || op == OpInBoundsPtrAccessChain ||
                 op == OpCopyObject || op == OpSelect || op == OpPhi || op == OpReturnValue || (op >= 227 && op <= 242))
            for (uint32_t k = 1; k < len; k++) if (w[i + k] < bound && cls[w[i + k]]) FAIL("opcode %u hands on a colour output's pointer (id %u)", op, w[i + k]);
        i += len;
    }
    if (!nsites) { free(cls); free(loc); free(ty); free(ptee); return NULL; }   // (err empty: nothing to do)
    // New ids: the bool types the module lacks, and a null constant per float type stored
    uint32_t nb = bound, mk_bool = 0, mk_bvec[5] = {0}, zero[5] = {0};
    if (!t_bool) t_bool = mk_bool = nb++;
    for (int n = 2; n <= 4; n++) if ((need >> n & 1) && !t_bvec[n]) t_bvec[n] = mk_bvec[n] = nb++;
    t_bvec[1] = t_bool;
    for (int n = 1; n <= 4; n++) if (need >> n & 1) { if (!t_fvec[n]) FAIL("no float type of %d components", n); zero[n] = nb++; }
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *in = w + i;
        if (i == first_fn) {   // the new types and constants go right before the first function
            if (mk_bool) { uint32_t x[2] = {2u << 16 | OpTypeBool, mk_bool}; if (!put_n(&o, x, 2)) FAIL("out of memory"); }
            for (int n = 2; n <= 4; n++) if (mk_bvec[n]) { uint32_t x[4] = {4u << 16 | OpTypeVector, mk_bvec[n], t_bool, (uint32_t)n}; if (!put_n(&o, x, 4)) FAIL("out of memory"); }
            for (int n = 1; n <= 4; n++) if (zero[n]) { uint32_t x[3] = {3u << 16 | OpConstantNull, t_fvec[n], zero[n]}; if (!put_n(&o, x, 3)) FAIL("out of memory"); }
        }
        if (i >= first_fn && op == OpStore && len >= 3 && w[i + 1] < bound && cls[w[i + 1]]) {
            uint32_t n = cls[w[i + 1]] & 7, a = nb++, b = nb++, c = nb++, d = nb++;
            uint32_t x[19] = {4u << 16 | OpIsNan, t_bvec[n], a, w[i + 2], 4u << 16 | OpIsInf, t_bvec[n], b, w[i + 2], 5u << 16 | OpLogicalOr, t_bvec[n], c, a, b,
                              6u << 16 | OpSelect, t_fvec[n], d, c, zero[n], w[i + 2]};
            if (!put_n(&o, x, 19) || !put_n(&o, in, len)) FAIL("out of memory");
            o.w[o.n - len + 2] = d;
            i += len; continue;
        }
        if (!put_n(&o, in, len)) FAIL("out of memory");
        i += len;
    }
    o.w[3] = nb;
    free(cls); free(loc); free(ty); free(ptee);
    if (sites) *sites = nsites;
    *out_nw = o.n; return o.w;
fail:
    free(cls); free(loc); free(ty); free(ptee); free(o.w);
    return NULL;
#undef FAIL
}

// vka_spv_i64_ptr: physical storage buffer pointers made without 64-bit integers. The translator makes a raw global memory access's pointer from the address's two
// 32-bit words: OpCompositeConstruct uvec2 (lo, hi), OpBitcast to a 64-bit integer, OpConvertUToPtr. That is the only 64-bit integer such a module has, yet it
// declares Int64 for it, which a device that reports shaderInt64 = 0 does not take (Qualcomm's 512.676 on the Adreno 740 refuses most such pipelines with -13).
// SPV_KHR_physical_storage_buffer lets OpBitcast make the pointer from the uvec2 itself, component 0 the low word as the 64-bit bitcast read it, so Int64, the
// 64-bit integer types and those bitcasts go and each OpConvertUToPtr of one becomes an OpBitcast of its uvec2. A module that uses a 64-bit integer for anything
// else (arithmetic, a constant, a load, a phi, atomics) is refused and used as it is; so is one where the scan cannot tell an id from a literal (the safe side)
enum { I64_Capability = 17, I64_CapInt64 = 11, I64_CapInt64Atomics = 12, I64_CapInt64ImageEXT = 5016, I64_TypeInt = 21, I64_TypeVector = 23,
       I64_CompositeConstruct = 80, I64_ConvertUToPtr = 120, I64_Bitcast = 124, I64_Name = 5, I64_Decorate = 71, I64_DecorateId = 332, I64_DecorateString = 5632 };
static int i64_lit(uint32_t op, uint32_t k) {   // word k of an instruction of opcode op is a literal (a string, number or enumerant), for this scan
    switch (op) {
    case 3: case 4: case 7: case 10: case 11: case 14: case 15: case 16: case 17: case 330: return 1;   // source, strings, extensions, memory model, entry point, modes, capabilities
    case 5: case 6: case 8: return k >= 2;   // OpName, OpMemberName, OpLine
    case 21: case 22: return k >= 2;         // OpTypeInt, OpTypeFloat
    case 23: case 24: return k == 3;         // OpTypeVector, OpTypeMatrix: the count
    case 25: return k >= 3;                  // OpTypeImage
    case 32: case 39: return k == 2;         // OpTypePointer, OpTypeForwardPointer: the storage class
    case 52: case 54: return k == 3;         // OpSpecConstantOp: the opcode; OpFunction: the control
    case 43: case 50: return k >= 3;         // OpConstant, OpSpecConstant
    case 59: return k == 3;                  // OpVariable: the storage class
    case 63: return k >= 3;                  // OpCopyMemory: memory operands
    case 64: return k >= 4;                  // OpCopyMemorySized
    case 71: case 72: case 5632: case 5633: return k >= 2;   // the decorations and their literals
    case 342: return k == 4;                 // OpGroupNonUniformBallotBitCount: the group operation
    default: return (op >= 349 && op <= 364 && k == 4) || pf_lit(op, k);   // the group operation of a subgroup reduction
    }
}
uint32_t *vka_spv_i64_ptr(const uint32_t *w, size_t nw, size_t *out_nw, int *sites, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    uint8_t *t64 = NULL, *u32 = NULL, *v2 = NULL, *cast = NULL; uint32_t *src = NULL, *ty = NULL; vec_t o = {0};
    *sites = 0; if (errn) err[0] = 0;
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    int cap = 0;
    for (size_t i = 5; i < nw;) {   // the capabilities lead the module
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) { snprintf(err, errn, "bad instruction at word %zu", i); return NULL; }
        if (op != I64_Capability) break;
        if (len >= 2 && (w[i + 1] == I64_CapInt64Atomics || w[i + 1] == I64_CapInt64ImageEXT)) { snprintf(err, errn, "64-bit atomics or images"); return NULL; }
        cap |= len >= 2 && w[i + 1] == I64_CapInt64;
        i += len;
    }
    if (!cap) return NULL;   // nothing to do
    uint32_t bound = w[3];
    t64 = calloc(bound, 1); u32 = calloc(bound, 1); v2 = calloc(bound, 1); cast = calloc(bound, 1); src = calloc(bound, 4); ty = calloc(bound, 4);
    if (!t64 || !u32 || !v2 || !cast || !src || !ty) FAIL("out of memory");
    for (size_t i = 5; i < nw;) {   // the integer types, the two-word vectors, the type of each constructed composite
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) FAIL("bad instruction at word %zu", i);
        if (op == I64_TypeInt && len >= 4 && w[i + 1] < bound) { if (w[i + 2] == 64) t64[w[i + 1]] = 1; else if (w[i + 2] == 32) u32[w[i + 1]] = 1; }
        else if (op == I64_TypeVector && len >= 4 && w[i + 1] < bound && w[i + 2] < bound && u32[w[i + 2]] && w[i + 3] == 2) v2[w[i + 1]] = 1;
        else if (op == I64_CompositeConstruct && len >= 3 && w[i + 2] < bound) ty[w[i + 2]] = w[i + 1];
        i += len;
    }
    for (size_t i = 5; i < nw; i += w[i] >> 16) {   // the 64-bit bitcasts, each of a constructed pair of 32-bit words
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (op != I64_Bitcast || len != 4 || w[i + 1] >= bound || !t64[w[i + 1]]) continue;
        uint32_t a = w[i + 2], v = w[i + 3];
        if (a >= bound || v >= bound || ty[v] >= bound || !v2[ty[v]]) FAIL("a 64-bit bitcast of something other than a constructed pair of 32-bit words");
        cast[a] = 1; src[a] = v;
    }
#define I64_DROPPED(op, len, i) ((((op) == I64_TypeInt || (op) == I64_Bitcast) && (len) >= 2 && w[(i) + 1] < bound && t64[w[(i) + 1]]) \
        || (((op) == I64_Name || (op) == I64_Decorate || (op) == I64_DecorateId || (op) == I64_DecorateString) && (len) >= 2 && w[(i) + 1] < bound && (t64[w[(i) + 1]] || cast[w[(i) + 1]])))
    for (size_t i = 5; i < nw; i += w[i] >> 16) {   // any other use of a 64-bit integer type or of such a bitcast refuses
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (I64_DROPPED(op, len, i)) continue;
        if (op == I64_ConvertUToPtr && len == 4 && w[i + 3] < bound && cast[w[i + 3]]) { (*sites)++; continue; }
        for (uint32_t k = 1; k < len; k++) if (w[i + k] < bound && (t64[w[i + k]] || cast[w[i + k]]) && !i64_lit(op, k)) FAIL("a 64-bit integer used by opcode %u", op);
    }
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op == I64_Capability && len == 2 && w[i + 1] == I64_CapInt64) || I64_DROPPED(op, len, i)) continue;
        if (op == I64_ConvertUToPtr && len == 4 && w[i + 3] < bound && cast[w[i + 3]]) {
            uint32_t x[4] = {4u << 16 | I64_Bitcast, w[i + 1], w[i + 2], src[w[i + 3]]};
            if (!put_n(&o, x, 4)) FAIL("out of memory");
            continue;
        }
        if (!put_n(&o, w + i, len)) FAIL("out of memory");
    }
#undef I64_DROPPED
    free(t64); free(u32); free(v2); free(cast); free(src); free(ty);
    *out_nw = o.n; return o.w;
fail:
    free(t64); free(u32); free(v2); free(cast); free(src); free(ty); free(o.w); *sites = 0;
    return NULL;
#undef FAIL
}

// ---------- Loop limits for named compute shaders (DM_VK_LOOP_GUARD) ----------
// vka_spv_loop_guard: a compute shader's loops leave after so many turns, so a loop whose exit never comes costs that dispatch's result and not the device. After Cherry Native's
// vka_spv_loop_guard (GPL-3.0, by skoghostz) and nxnative's rule for loops with barriers (bb574c70, MIT, by seedds):
// - a function counts the back edges its invocation takes in a Function variable, and takes one only while the count is under `limit`; past it the loop goes to its merge block;
// - a loop with an execution barrier in it (in its own blocks, a loop inside it, or a function called there) has a counter and a limit (`blimit`) of its own, set back to 0 when
//   the loop is left: what a lane spent in other loops cannot make it leave such a loop before the lanes it meets at the barrier. All of them together have `btotal`, which nothing
//   sets back: without it nested ones multiply (16,384 turns of a queue's loop, each with 16,384 of the loop over an entry inside it, is no limit at all);
// - at each return an invocation that met a limit ORs bit (slot & 31) into word report_word + (slot >> 5) of the storage buffer at fb_set / fb_binding: the log names the shader;
//   with site_word, also a bit for each loop that met it (its place among the module's OpLoopMerge, 31 for the ones past that) into that word;
// - a loop left only by returns has a merge block that is OpUnreachable: the limit's way out goes there, so in a function without a result it reports and returns instead.
// The result of a loop cut short is wrong where it was cut. A malloc'd copy; NULL with err empty: not a compute module or no loop; NULL with the reason in err: not made
enum { LG_CompSh = 5, LG_OpControlBarrier = 224, LG_OpFunctionEnd = 56, LG_OpFunctionCall = 57, LG_OpStore = 62, LG_OpUGreaterThanEqual = 174, LG_OpULessThan = 176, LG_OpLogicalNot = 168,
       LG_OpLogicalOr = 166, LG_OpLogicalAnd = 167, LG_OpBitwiseOr = 197, LG_OpINotEqual = 171, LG_OpSelect = 169, LG_OpIAdd = 128, LG_OpAtomicOr = 241, LG_OpPhi = 245, LG_OpLoopMerge = 246,
       LG_OpSelectionMerge = 247, LG_OpLabel = 248, LG_OpBranch = 249, LG_OpBranchConditional = 250, LG_OpSwitch = 251, LG_OpReturn = 253, LG_OpReturnValue = 254, LG_OpUnreachable = 255, LG_OpTypeVoid = 19, LG_OpTypeBool = 20,
       LG_OpTypeRuntimeArray = 29, LG_OpTypeStruct = 30, LG_OpConstant = 43, LG_OpLine = 8, LG_OpNoLine = 317, LG_SCFunction = 7 };
uint32_t *vka_spv_loop_guard(const uint32_t *w, size_t nw, uint32_t limit, uint32_t blimit, uint32_t btotal, uint32_t slot, uint32_t report_word, uint32_t site_word, uint32_t fb_set, uint32_t fb_binding,
                             size_t *out_nw, int *loops, int *barrier_loops, char *err, size_t errn) {
#define LGF(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
#define LGP(...) do { const uint32_t x_[] = {__VA_ARGS__}; if (!put_n(&o, x_, sizeof x_ / 4)) LGF("out of memory"); } while (0)
#define LGI(op, n) ((uint32_t)(n) << 16 | (uint32_t)(op))
    *loops = *barrier_loops = 0; if (errn) err[0] = 0;
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    uint32_t bound = w[3], nb = bound; if (!bound || bound > 0x400000) { snprintf(err, errn, "invalid ID bound %u", bound); return NULL; }
    vec_t o = {0};
    // by label: merge_of a loop header its merge block, head_of a merge block its header; by header: lv its own counter (0: the function's), bar it holds a barrier, ord its place + 1; fbar: by function
    uint32_t *merge_of = calloc(bound, 4), *head_of = calloc(bound, 4), *lv = calloc(bound, 4), *stack = calloc(bound, 4), *ord = calloc(bound, 4); uint8_t *bar = calloc(bound, 1), *fbar = calloc(bound, 1), *seen = calloc(bound, 1), *floop = calloc(bound, 1);
    if (!merge_of || !head_of || !lv || !stack || !ord || !bar || !fbar || !seen || !floop) LGF("out of memory");
    uint32_t t_u32 = 0, t_bool = 0, t_void = 0, model = UINT32_MAX, cur = 0, fn = 0; size_t first_fn = 0, first_annot = 0;
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; if (!len || i + len > nw) LGF("bad instruction at word %zu", i);
        if (op == OpEntryPoint && len > 3 && model == UINT32_MAX) model = w[i + 1];
        else if (op == OpTypeInt && len == 4 && w[i + 2] == 32 && !w[i + 3]) t_u32 = w[i + 1];
        else if (op == LG_OpTypeBool) t_bool = w[i + 1];
        else if (op == LG_OpTypeVoid) t_void = w[i + 1];
        else if ((op == OpDecorate || op == OpMemberDecorate) && !first_annot) first_annot = i;
        else if (op == OpFunction && len == 5 && w[i + 2] < bound) { fn = w[i + 2]; if (!first_fn) first_fn = i; }
        else if (op == LG_OpLabel && len == 2 && w[i + 1] < bound) cur = w[i + 1];
        else if (op == LG_OpLoopMerge && len >= 4 && w[i + 1] < bound) { merge_of[cur] = w[i + 1]; head_of[w[i + 1]] = cur; floop[fn] = 1; ord[cur] = (uint32_t)++*loops; }
    }
    if (model != LG_CompSh || !*loops) { free(ord); free(merge_of); free(head_of); free(lv); free(stack); free(bar); free(fbar); free(seen); free(floop); *loops = 0; return NULL; }
    if (!t_u32 || !first_fn || !first_annot || first_annot > first_fn) LGF("no uint type, function or decoration to start from");
    for (int more = 1; more;) {   // the loops and functions with a barrier in them, calls included, until nothing is added
        more = 0; int d = 0; fn = 0;
        for (size_t i = first_fn; i < nw; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff;
            if (op == OpFunction) { fn = w[i + 2]; d = 0; }
            else if (op == LG_OpLabel) {
                uint32_t l = w[i + 1];
                if (head_of[l]) for (int k = d; k > 0; k--) if (stack[k - 1] == head_of[l]) { d = k - 1; break; }
                if (merge_of[l]) stack[d++] = l;
            } else if (op == LG_OpControlBarrier || (op == LG_OpFunctionCall && w[i + 3] < bound && fbar[w[i + 3]])) {
                if (!fbar[fn]) { fbar[fn] = 1; more = 1; }
                for (int k = 0; k < d; k++) if (!bar[stack[k]]) { bar[stack[k]] = 1; ++*barrier_loops; }
            }
        }
    }
    uint32_t mk_bool = t_bool ? 0 : nb++; if (mk_bool) t_bool = mk_bool;
    uint32_t p_fn = nb++, rta = nb++, st = nb++, pst = nb++, p_sb = nb++, rv = nb++, c0 = nb++, c1 = nb++, clim = nb++, cblim = nb++, cbit = nb++, cword = nb++, ctot = nb++, csite = nb++, cmask = nb; nb += 32;   // cmask: 1 << 0 .. 1 << 31
    const int v13 = w[1] >= 0x10300; const uint32_t sc = v13 ? 12 : 2, blk = v13 ? 2 : 3;   // StorageBuffer + Block, before SPIR-V 1.3 Uniform + BufferBlock
    if (!put_n(&o, w, 5)) LGF("out of memory");
    uint32_t cnt = 0, hit = 0, tot = 0, after = 0, ret = 0; int first = 0; cur = fn = 0;   // hit: the loops that met their limit, by bit; tot: the barrier loops' turns; after: a barrier loop's merge block, its code due past the phis
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *in = w + i;
        if (op == OpEntryPoint && w[1] >= 0x10400) { LGP(LGI(op, len + 1)); if (!put_n(&o, in + 1, len - 1) || !put(&o, rv)) LGF("out of memory"); continue; }   // (its interface names every variable)
        if (i == first_annot) LGP(LGI(OpDecorate, 4), rta, 6, 4, LGI(OpDecorate, 3), st, blk, LGI(OpMemberDecorate, 5), st, 0, 35, 0, LGI(OpDecorate, 4), rv, 34, fb_set, LGI(OpDecorate, 4), rv, 33, fb_binding);
        if (i == first_fn) {
            if (mk_bool) LGP(LGI(LG_OpTypeBool, 2), t_bool);
            LGP(LGI(OpTypePointer, 4), p_fn, LG_SCFunction, t_u32, LGI(LG_OpTypeRuntimeArray, 3), rta, t_u32, LGI(LG_OpTypeStruct, 3), st, rta, LGI(OpTypePointer, 4), pst, sc, st, LGI(OpTypePointer, 4), p_sb, sc, t_u32,
                LGI(OpVariable, 4), pst, rv, sc, LGI(LG_OpConstant, 4), t_u32, c0, 0, LGI(LG_OpConstant, 4), t_u32, c1, 1, LGI(LG_OpConstant, 4), t_u32, clim, limit, LGI(LG_OpConstant, 4), t_u32, cblim, blimit,
                LGI(LG_OpConstant, 4), t_u32, cbit, 1u << (slot & 31), LGI(LG_OpConstant, 4), t_u32, cword, report_word + (slot >> 5),
                LGI(LG_OpConstant, 4), t_u32, ctot, btotal, LGI(LG_OpConstant, 4), t_u32, csite, site_word);
            for (uint32_t k = 0; k < 32; k++) LGP(LGI(LG_OpConstant, 4), t_u32, cmask + k, 1u << k);
        }
        if (op == OpFunction) { ret = in[1]; fn = in[2]; cnt = hit = tot = 0; first = floop[fn]; }
        if (after && op != LG_OpPhi && op != LG_OpLine && op != LG_OpNoLine) {
            LGP(LGI(LG_OpStore, 3), after, c0);
            after = 0;
        }
        if (op == LG_OpLabel) {
            uint32_t l = in[1]; seen[l] = 1; cur = l; LGP(in[0], l);
            if (first) {   // the function's counters: its own, whether a barrier loop met its limit, and each barrier loop's
                first = 0; cnt = nb++; hit = nb++; tot = nb++; LGP(LGI(OpVariable, 5), p_fn, cnt, LG_SCFunction, c0, LGI(OpVariable, 5), p_fn, hit, LG_SCFunction, c0, LGI(OpVariable, 5), p_fn, tot, LG_SCFunction, c0);
                for (size_t k = i; k < nw && (w[k] & 0xffff) != LG_OpFunctionEnd; k += w[k] >> 16)
                    if ((w[k] & 0xffff) == LG_OpLabel && merge_of[w[k + 1]] && bar[w[k + 1]]) { lv[w[k + 1]] = nb++; LGP(LGI(OpVariable, 5), p_fn, lv[w[k + 1]], LG_SCFunction, c0); }
            }
            if (head_of[l]) after = lv[head_of[l]];
            continue;
        }
        int dead = cnt && op == LG_OpUnreachable && head_of[cur] && ret == t_void;   // only the limit leads there
        if (cnt && (op == LG_OpReturn || op == LG_OpReturnValue || dead)) {   // (a returning block has no successor whose phis name it: it can be split)
            uint32_t h = nb++, u = nb++, y = nb++, x = nb++, p = nb++, r = nb++;
            LGP(LGI(OpLoad, 4), t_u32, h, hit, LGI(LG_OpINotEqual, 5), t_bool, u, h, c0,
                LGI(LG_OpSelectionMerge, 3), x, 0, LGI(LG_OpBranchConditional, 4), u, y, x, LGI(LG_OpLabel, 2), y, LGI(OpAccessChain, 6), p_sb, p, rv, c0, cword,
                LGI(LG_OpAtomicOr, 7), t_u32, r, p, c1, c0, cbit);
            if (site_word) { uint32_t p2 = nb++, r2 = nb++; LGP(LGI(OpAccessChain, 6), p_sb, p2, rv, c0, csite, LGI(LG_OpAtomicOr, 7), t_u32, r2, p2, c1, c0, h); }
            LGP(LGI(LG_OpBranch, 2), x, LGI(LG_OpLabel, 2), x);
            if (dead) { LGP(LGI(LG_OpReturn, 1)); continue; }
        }
        if (cnt && op == LG_OpSwitch) for (uint32_t k = 2; k < len; k = k == 2 ? 4 : k + 2) if (in[k] < bound && seen[in[k]] && merge_of[in[k]]) LGF("a loop's back edge through a switch");
        int at = cnt && op == LG_OpBranch && seen[in[1]] && merge_of[in[1]] ? 1 : cnt && op == LG_OpBranchConditional ? seen[in[2]] && merge_of[in[2]] ? 2 : seen[in[3]] && merge_of[in[3]] ? 3 : 0 : 0;
        if (!at) { if (!put_n(&o, in, len)) LGF("out of memory"); continue; }
        uint32_t h = in[at], M = merge_of[h], c = lv[h] ? lv[h] : cnt, a = nb++, n = nb++, ok = nb++;   // a back edge: counted, taken only under the limit
        LGP(LGI(OpLoad, 4), t_u32, a, c, LGI(LG_OpIAdd, 5), t_u32, n, a, c1, LGI(LG_OpStore, 3), c, n, LGI(LG_OpULessThan, 5), t_bool, ok, n, lv[h] ? cblim : clim);
        if (lv[h]) {   // and under the barrier loops' own total
            uint32_t b = nb++, m = nb++, in_ = nb++, both = nb++;
            LGP(LGI(OpLoad, 4), t_u32, b, tot, LGI(LG_OpIAdd, 5), t_u32, m, b, c1, LGI(LG_OpStore, 3), tot, m, LGI(LG_OpULessThan, 5), t_bool, in_, m, ctot, LGI(LG_OpLogicalAnd, 5), t_bool, both, ok, in_);
            ok = both;
        }
        { uint32_t b = nb++, s = nb++, r = nb++, k = ord[h] - 1;   // which loop it was
          LGP(LGI(OpLoad, 4), t_u32, b, hit, LGI(LG_OpSelect, 6), t_u32, s, ok, c0, cmask + (k < 31 ? k : 31), LGI(LG_OpBitwiseOr, 5), t_u32, r, b, s, LGI(LG_OpStore, 3), hit, r); }
        if (at == 1) {   // a new way into the merge block: its phis would lack a value for it
            for (size_t k = first_fn; k + 1 < nw; k += w[k] >> 16) if ((w[k] & 0xffff) == LG_OpLabel && w[k + 1] == M) { if ((w[k + 2] & 0xffff) == LG_OpPhi) LGF("the merge block of a loop has phis"); break; }
            LGP(LGI(LG_OpBranchConditional, 4), ok, h, M);
        } else if (in[5 - at] != M) LGF("a loop's back edge whose other way is not its merge block");
        else if (at == 2) { uint32_t q = nb++; LGP(LGI(LG_OpLogicalAnd, 5), t_bool, q, in[1], ok, LGI(LG_OpBranchConditional, 4), q, h, M); }
        else { uint32_t no = nb++, q = nb++; LGP(LGI(LG_OpLogicalNot, 4), t_bool, no, ok, LGI(LG_OpLogicalOr, 5), t_bool, q, in[1], no, LGI(LG_OpBranchConditional, 4), q, M, h); }
    }
    o.w[3] = nb; *out_nw = o.n;
    free(ord); free(merge_of); free(head_of); free(lv); free(stack); free(bar); free(fbar); free(seen); free(floop);
    return o.w;
fail:
    free(ord); free(merge_of); free(head_of); free(lv); free(stack); free(bar); free(fbar); free(seen); free(floop); free(o.w); *loops = *barrier_loops = 0;
    return NULL;
#undef LGF
#undef LGP
#undef LGI
}
// 350: vka_spv_bary_flatten: a pixel shader's per-vertex attribute reads (LDTRAM: PerVertexKHR inputs, arrays of 3) and its barycentric weights (BaryCoordKHR) on a device
// without VK_KHR_fragment_shader_barycentric. Libraries built before vk_android_spv.py per_vertex_inputs made the same rewrite at build time keep both (Resident Evil 4's
// pack: 7,218 of its 18,217 pixel shaders), and Qualcomm's driver (891.14 on the Adreno 830, no such extension) takes those modules without a word and reads undefined
// weights and vertex values: its materials drew as noise. The rewrite is per_vertex_inputs's: each PerVertexKHR input becomes the ordinary interpolated input at its location
// (another input already at that location: that one), each read of vertex k of it reads the interpolated value, and the weights read the constant (1/3, 1/3, 1/3), so the
// weighted sum the shader forms, sum of w_k * a_k, is the interpolated attribute. A use that is not linear in the vertices' values gets the interpolated value instead: a
// workaround for the driver limit (open where a game needs the exact vertex values). A malloc'd copy (*out_nw words); NULL with err empty when the module has neither
uint32_t *vka_spv_bary_flatten(const uint32_t *w, size_t nw, size_t *out_nw, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    enum { OpCapability_ = 17, OpExtension_ = 10, OpEntryPoint_ = 15, OpTypeArray_ = 28, OpCopyObject_ = 83, OpConstant_ = 43, OpConstantComposite_ = 44,
           OpTypeVector_ = 23, OpTypeFloat_ = 22, OpName_ = 5, DecBuiltIn = 11, DecFlat = 14, DecPerVertex = 5285, BIBary = 5286, BIBaryNoPersp = 5287, CapBary = 5284 };
    uint32_t *def = NULL, *map = NULL, *ptr = NULL, *loc = NULL; uint8_t *kind = NULL, *fl = NULL, *hf = NULL; vec_t o = {0};   // kind: 1 a per-vertex input, 2 a weights input, 3 a chain into the weights
    if (errn) err[0] = 0;
    *out_nw = 0;
    if (nw < 5 || w[0] != 0x07230203) FAIL("not SPIR-V");
    if (nw > UINT32_MAX) FAIL("module too large");
    uint32_t bound = w[3];
    if (!bound || bound > 0x400000) FAIL("invalid ID bound %u", bound);
    if (!(def = calloc(bound, sizeof *def)) || !(map = calloc(bound, sizeof *map)) || !(ptr = calloc(bound, sizeof *ptr)) || !(loc = calloc(bound, sizeof *loc)) || !(kind = calloc(bound, 1)) || !(fl = calloc(bound, 1)))
        FAIL("out of memory");
    size_t first_fn = 0; int any = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        if (!len || len > nw - i) FAIL("bad instruction at word %zu", i);
        if (op == OpFunction && !first_fn) first_fn = i;
        if (!first_fn && op >= OpTypeVoid && op < OpTypeForwardPointer && len >= 2 && w[i + 1] < bound) def[w[i + 1]] = (uint32_t)i;
        if (!first_fn && (op == OpVariable || op == OpConstant_ || op == OpConstantComposite_) && len >= 3 && w[i + 2] < bound) def[w[i + 2]] = (uint32_t)i;
        if (op == OpDecorate && len >= 3 && w[i + 1] < bound) {
            uint32_t id = w[i + 1];
            if (w[i + 2] == DecPerVertex) { kind[id] = 1; any = 1; }
            else if (w[i + 2] == DecBuiltIn && len >= 4 && (w[i + 3] == BIBary || w[i + 3] == BIBaryNoPersp)) { kind[id] = 2; any = 1; }
            else if (w[i + 2] == DecLocation && len >= 4) loc[id] = w[i + 3] + 1;
        }
        i += len;
    }
    if (!any) goto none;
    if (!first_fn) FAIL("no function");
    uint32_t nb = bound, t_f32 = 0, t_v3 = 0, c_third = 0, c_v3 = 0, need_w = 0;
    // The per-vertex inputs: the element type, its Input pointer type (made when the module has none), and the input they read now
    for (uint32_t id = 1; id < bound; id++) {
        if (kind[id] == 2) need_w = 1;
        if (kind[id] != 1) continue;
        uint32_t dv = def[id];
        if (!dv || (w[dv] & 0xffff) != OpVariable || w[dv + 3] != SCInput) FAIL("per-vertex %u is not an input variable", id);
        uint32_t dp = def[w[dv + 1]];
        if (!dp || (w[dp] & 0xffff) != OpTypePointer) FAIL("per-vertex %u: no pointer type", id);
        uint32_t da = def[w[dp + 3]];
        if (!da || (w[da] & 0xffff) != OpTypeArray_) FAIL("per-vertex %u is not an array", id);
        uint32_t el = w[da + 2], de = def[el], ce = de && (w[de] & 0xffff) == OpTypeVector_ ? def[w[de + 2]] : de;
        fl[id] = ce && (w[ce] & 0xffff) == OpTypeFloat_;   // a float attribute is interpolated (its Flat goes); an integer one stays flat
        ptr[id] = 0;
        for (size_t i = 5; i < first_fn; i += w[i] >> 16) if (w[i] == (4u << 16 | OpTypePointer) && w[i + 2] == SCInput && w[i + 3] == el) { ptr[id] = w[i + 1]; break; }
        if (!ptr[id]) { for (uint32_t j = 1; j < id; j++) if (kind[j] == 1 && def[w[def[j] + 1]] && ptr[j] >= bound && w[def[w[def[w[def[j] + 1]] + 3]] + 2] == el) { ptr[id] = ptr[j]; break; }
                        if (!ptr[id]) ptr[id] = nb++; }
        map[id] = id;
        if (loc[id]) for (uint32_t j = 1; j < bound; j++) if (j != id && kind[j] != 1 && loc[j] == loc[id] && def[j] && (w[def[j]] & 0xffff) == OpVariable && w[def[j] + 3] == SCInput) {
            uint32_t pj = def[w[def[j] + 1]];
            if (pj && w[pj + 3] == el) { map[id] = j; break; }   // the shader reads the attribute interpolated too: that input
        }
    }
    if (need_w) {   // the weights' float and vec3 types, and the constants (1/3) and (1/3, 1/3, 1/3)
        for (uint32_t id = 1; id < bound && !t_v3; id++) if (kind[id] == 2) {
            uint32_t dp = def[w[def[id] + 1]]; uint32_t dt = dp ? def[w[dp + 3]] : 0;
            if (!dt || (w[dt] & 0xffff) != OpTypeVector_ || w[dt + 3] != 3) FAIL("weights %u are not a vec3", id);
            t_v3 = w[dt + 1]; t_f32 = w[dt + 2];
        }
        c_third = nb++; c_v3 = nb++;
    }
    // The chains into the weights (pointers to one weight) and what else may use them
    for (size_t i = first_fn; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 5 && w[i + 3] < bound && kind[w[i + 3]] == 2) { if (len != 5) FAIL("chain into the weights with %u indices", len - 4); kind[w[i + 2]] = 3; }
        else if (op == OpLoad && len >= 4 && w[i + 3] < bound && kind[w[i + 3]] == 1) FAIL("a whole per-vertex array loaded");
    }
    // A float per-vertex input whose loads the shader bitcasts to integers holds packed bits (Resident Evil 4's G-buffer pixel shaders: material and texture indices at
    // location 3), not a value to blend: interpolated, those bits came out as garbage and the materials read the wrong textures (the albedo target black). Such an input
    // becomes flat (the provoking vertex's value, which is every vertex's where the data is per object) and is not merged into an interpolated input at its location
    hf = calloc(bound, 1); uint32_t *cbase = calloc(bound, sizeof *cbase), *lbase = calloc(bound, sizeof *lbase);
    if (!hf || !cbase || !lbase) { free(cbase); free(lbase); FAIL("out of memory"); }
    for (size_t i = 5; i < first_fn; i += w[i] >> 16) if ((w[i] & 0xffff) == OpDecorate && (w[i] >> 16) >= 3 && w[i + 1] < bound && w[i + 2] == DecFlat) hf[w[i + 1]] = 1;
    for (size_t i = first_fn; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 4 && w[i + 3] < bound && w[i + 2] < bound && kind[w[i + 3]] == 1) cbase[w[i + 2]] = w[i + 3];
        else if (op == OpLoad && len >= 4 && w[i + 3] < bound && w[i + 2] < bound && cbase[w[i + 3]]) lbase[w[i + 2]] = cbase[w[i + 3]];
        else if ((op == OpCopyObject_ || op == 81) && len >= 4 && w[i + 3] < bound && w[i + 2] < bound && lbase[w[i + 3]]) lbase[w[i + 2]] = lbase[w[i + 3]];   // OpCopyObject, OpCompositeExtract
        else if (op == 79 && len >= 5 && w[i + 2] < bound) {   // OpVectorShuffle
            uint32_t s = w[i + 3] < bound && lbase[w[i + 3]] ? lbase[w[i + 3]] : w[i + 4] < bound ? lbase[w[i + 4]] : 0;
            if (s) lbase[w[i + 2]] = s;
        }
        else if (op == 124 && len >= 4 && w[i + 3] < bound && lbase[w[i + 3]]) { uint32_t id = lbase[w[i + 3]]; fl[id] = 0; map[id] = id; }   // OpBitcast
    }
    free(cbase); free(lbase);
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    for (size_t i = 5; i < nw;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        const uint32_t *x = w + i; i += len;
        if (op == OpCapability_ && len >= 2 && x[1] == CapBary) continue;
        if (op == OpExtension_) { const char *s = (const char *)(x + 1); if (strstr(s, "fragment_shader_barycentric")) continue; }
        if ((op == OpDecorate || op == OpName_) && len >= 2 && x[1] < bound) {
            uint32_t id = x[1];
            if (kind[id] == 2 || kind[id] == 3) continue;                                         // the weights' variable goes
            if (kind[id] == 1 && map[id] == id && op == OpDecorate && x[2] == DecPerVertex && !fl[id] && !hf[id]) {   // a packed or integer input: flat in its place
                uint32_t d[] = {3u << 16 | OpDecorate, id, DecFlat}; if (!put_n(&o, d, 3)) FAIL("out of memory");
                hf[id] = 1; continue;
            }
            if (kind[id] == 1 && (map[id] != id || (op == OpDecorate && (x[2] == DecPerVertex || (x[2] == DecFlat && fl[id]))))) continue;   // a merged input goes; the others become interpolated
        }
        if (op == OpEntryPoint_) {   // its interface without the weights and the merged inputs
            size_t at = o.n, s = 3; while (s < len && !(((x[s] >> 24) & 0xff) == 0 || ((x[s] >> 16) & 0xff) == 0 || ((x[s] >> 8) & 0xff) == 0 || (x[s] & 0xff) == 0)) s++;
            s++;
            if (!put_n(&o, x, s > len ? len : s)) FAIL("out of memory");
            for (size_t k = s; k < len; k++) if (!(x[k] < bound && (kind[x[k]] == 2 || (kind[x[k]] == 1 && map[x[k]] != x[k])))) if (!put(&o, x[k])) FAIL("out of memory");
            o.w[at] = (uint32_t)(o.n - at) << 16 | OpEntryPoint_;
            continue;
        }
        if (op == OpVariable && len >= 4 && x[2] < bound && kind[x[2]]) {
            uint32_t id = x[2];
            if (kind[id] == 2 || map[id] != id) continue;
            if (ptr[id] >= bound) { int made = 0; for (uint32_t j = 1; j < id; j++) if (kind[j] == 1 && ptr[j] == ptr[id] && map[j] == j) made = 1;
                                    uint32_t el = w[def[w[def[w[def[id] + 1]] + 3]] + 2], tp[] = {4u << 16 | OpTypePointer, ptr[id], SCInput, el};
                                    if (!made && !put_n(&o, tp, 4)) FAIL("out of memory"); }
            uint32_t v[] = {4u << 16 | OpVariable, ptr[id], id, SCInput}; if (!put_n(&o, v, 4)) FAIL("out of memory");
            continue;
        }
        if (need_w && x == w + first_fn) {
            uint32_t c[] = {4u << 16 | OpConstant_, t_f32, c_third, 0x3eaaaaabu, 6u << 16 | OpConstantComposite_, t_v3, c_v3, c_third, c_third, c_third};
            if (!put_n(&o, c, 10)) FAIL("out of memory");
        }
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 4 && x[3] < bound) {
            if (kind[x[3]] == 2) continue;   // a chain into the weights: its loads read the constant
            if (kind[x[3]] == 1) {           // vertex k of the attribute: the interpolated input, the vertex index dropped
                if (len < 5) FAIL("chain into a per-vertex input without the vertex index");
                uint32_t h[] = {(len - 1) << 16 | op, x[1], x[2], map[x[3]]};
                if (!put_n(&o, h, 4) || !put_n(&o, x + 5, len - 5)) FAIL("out of memory");
                continue;
            }
        }
        if (op == OpLoad && len >= 4 && x[3] < bound && (kind[x[3]] == 2 || kind[x[3]] == 3)) {
            uint32_t c[] = {4u << 16 | OpCopyObject_, x[1], x[2], kind[x[3]] == 2 ? c_v3 : c_third}; if (!put_n(&o, c, 4)) FAIL("out of memory");
            continue;
        }
        if ((op == OpStore && len >= 3 && x[1] < bound && kind[x[1]] >= 2) || ((op == 63 || op == 57) && len >= 3)) {   // a store, copy or call: the pointer operands
            for (uint32_t k = op == 57 ? 4 : 1; k < (op == OpStore ? 2u : len); k++) if (x[k] < bound && kind[x[k]] >= 1 && kind[x[k]] != 0) FAIL("a per-vertex input or the weights used by op %u", op);
        }
        if (!put_n(&o, x, len)) FAIL("out of memory");
    }
    o.w[3] = nb; *out_nw = o.n;
    free(hf); free(def); free(map); free(ptr); free(loc); free(kind); free(fl); return o.w;
none:
fail:
    free(hf); free(def); free(map); free(ptr); free(loc); free(kind); free(fl); free(o.w); return NULL;
#undef FAIL
}

// vka_spv_rect_norm: 2D textures viewed as NVN_TEXTURE_TARGET_RECTANGLE. Their samples take coordinates in texels, not 0..1; the translator does not know the target and emits
// ordinary 2D samples, which Vulkan normalizes: every sample but the first texel's lands outside and the clamped edge is read (a game's sky dome reading its depth that way: a
// grey haze). So for a pipeline that binds such textures at set 0 bindings base + n (n in mask), each sample, gather and LOD query of them gets coord.xy * scale / textureSize,
// and explicit gradients the same factor. scale: how much larger than the game's the bound image is (DM_RES_SCALE), else 1. Fetches, reads and size queries are untouched. A
// coordinate the library's build moved a register offset into (vk_android_spv.py lower_sample_offsets: c + float(offset) / float(size)) has only the game's own c divided.
// Only pipelines that bind such a texture use the module, so no other draw pays for it (the idea is banana-native #840's, which multiplies in every module instead)
uint32_t *vka_spv_rect_norm(const uint32_t *w, size_t nw, uint32_t base, uint64_t mask, float scale, size_t *out_nw, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
#define EMIT(...) do { uint32_t x_[] = {__VA_ARGS__}; x_[0] |= (uint32_t)(sizeof x_ / 4) << 16; if (!put_n(&o, x_, sizeof x_ / 4)) FAIL("out of memory"); } while (0)
    enum { R_Capability = 17, R_TypeInt = 21, R_TypeFloat = 22, R_TypeVector = 23, R_TypeImage = 25, R_TypeSampledImage = 27, R_TypePointer = 32, R_Constant = 43, R_Function = 54,
           R_FunctionCall = 57, R_Variable = 59, R_Load = 61, R_Decorate = 71, R_VectorShuffle = 79, R_CompositeConstruct = 80, R_CompositeExtract = 81, R_CopyObject = 83,
           R_SampledImage = 86, R_SampleFirst = 87, R_SampleLast = 94, R_Gather = 96, R_DrefGather = 97, R_Image = 100, R_QuerySizeLod = 103, R_QueryLod = 105, R_ConvertSToF = 111,
           R_FAdd = 129, R_FDiv = 136, R_VectorTimesScalar = 142, R_Select = 169, R_Phi = 245, R_SparseFirst = 305, R_SparseLast = 312, R_SparseGather = 314, R_SparseDrefGather = 315,
           CapImageQuery = 50 };
    uint32_t *bind = NULL, *set = NULL, *ptee = NULL, *rt = NULL, *tag = NULL, *si_of = NULL, *vec = NULL; size_t *def = NULL; vec_t o = {0};
    // tag[id]: 1 a variable to normalize, 2 an image loaded from one, 3 a sampled image of one; vec[id]: the size of a float vector type; def[id]: where an id is defined
    if (nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return NULL; }
    uint32_t bound = w[3], nb = bound, f32 = 0, i32 = 0, v2f = 0, v2i = 0, zero = 0, fac = 0; size_t first_fn = nw; int cap = 0, put_cap = 0;
    if (!mask) { snprintf(err, errn, "no texture"); return NULL; }
    if (!(bind = malloc(bound * 4ull)) || !(set = malloc(bound * 4ull)) || !(ptee = calloc(bound, 4)) || !(rt = calloc(bound, 4)) || !(tag = calloc(bound, 4)) || !(si_of = calloc(bound, 4))
        || !(vec = calloc(bound, 4)) || !(def = calloc(bound, sizeof *def))) FAIL("out of memory");
    memset(bind, 0xff, bound * 4ull); memset(set, 0xff, bound * 4ull);
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *in = w + i;
        if (!len || i + len > nw) FAIL("bad instruction at word %zu", i);
        if (op == R_Capability && len >= 2 && in[1] == CapImageQuery) cap = 1;
        else if (op == R_Decorate && len >= 4 && in[1] < bound) { if (in[2] == 33) bind[in[1]] = in[3]; else if (in[2] == 34) set[in[1]] = in[3]; }
        else if (op >= R_TypeInt && op <= R_TypePointer && len >= 2 && in[1] < bound) {
            def[in[1]] = i;
            if (op == R_TypeFloat && len >= 3 && in[2] == 32) f32 = in[1];
            else if (op == R_TypeInt && len >= 4 && in[2] == 32 && in[3]) i32 = in[1];
            else if (op == R_TypeVector && len >= 4) { if (f32 && in[2] == f32) { vec[in[1]] = in[3]; if (in[3] == 2) v2f = in[1]; } else if (i32 && in[2] == i32 && in[3] == 2) v2i = in[1]; }
            else if (op == R_TypeSampledImage && len >= 3) si_of[in[1]] = in[2];
            else if (op == R_TypePointer && len >= 4) ptee[in[1]] = in[3];
        } else if (op == R_Constant && len == 4 && in[2] < bound) { rt[in[2]] = in[1]; def[in[2]] = i; if (i32 && in[1] == i32 && !in[3]) zero = in[2]; }
        else if (op == R_Function) { if (first_fn == nw) first_fn = i; }
        else if (i >= first_fn && len >= 3 && in[1] < bound && in[2] < bound && in[1] && def[in[1]] && def[in[1]] < first_fn && !rt[in[1]] && !def[in[2]]) { rt[in[2]] = in[1]; def[in[2]] = i; }
        i += len;
    }
    uint64_t found = 0;
    for (size_t i = 5; i < first_fn; i += w[i] >> 16) {
        const uint32_t *in = w + i; uint32_t id;
        if ((in[0] & 0xffff) != R_Variable || (in[0] >> 16) < 4 || in[3] != 0 || in[1] >= bound || (id = in[2]) >= bound) continue;
        if (set[id] != 0 || bind[id] < base || bind[id] - base >= 64 || !(mask >> (bind[id] - base) & 1)) continue;
        uint32_t t = ptee[in[1]]; if (t < bound && si_of[t]) t = si_of[t];
        const uint32_t *f = t < bound && def[t] ? w + def[t] : NULL;   // result, sampled type, dim, depth, arrayed, ms, sampled
        if (!f || (f[0] & 0xffff) != R_TypeImage || f[3] != 1 || f[5] || f[6] || f[7] != 1) FAIL("binding %u is not one plain 2D texture", bind[id]);
        tag[id] = 1; found |= 1ull << (bind[id] - base);
    }
    if (found != mask) FAIL("bindings %#llx are not texture variables", (unsigned long long)(mask & ~found));
    if (!f32) FAIL("no 32-bit float type");
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *in = w + i;
        if (!put_cap) { put_cap = 1; if (!cap) EMIT(R_Capability, CapImageQuery); }   // (capabilities come first)
        if (i == first_fn) {
            if (!i32) { i32 = nb++; EMIT(R_TypeInt, i32, 32, 1); }
            if (!v2i) { v2i = nb++; EMIT(R_TypeVector, v2i, i32, 2); }
            if (!v2f) { v2f = nb++; EMIT(R_TypeVector, v2f, f32, 2); }
            if (!zero) { zero = nb++; EMIT(R_Constant, i32, zero, 0); }
            if (scale != 1.0f) { uint32_t b; memcpy(&b, &scale, 4); fac = nb++; EMIT(R_Constant, f32, fac, b); }
        }
        uint32_t a = i >= first_fn && len >= 4 && in[3] < bound ? tag[in[3]] : 0;
        if (a && in[2] < bound && (op == R_Load || op == R_CopyObject || op == R_SampledImage || op == R_Image)) {
            if (op == R_Load) tag[in[2]] = si_of[in[1] < bound ? in[1] : 0] ? 3 : 2;
            else tag[in[2]] = op == R_SampledImage ? 3 : op == R_Image ? 2 : a;
        } else if (i >= first_fn && (op == R_FunctionCall || op == R_Select || op == R_Phi)) {
            for (uint32_t k = 3; k < len; k++) if (in[k] < bound && tag[in[k]]) FAIL("opcode %u takes a rectangle texture (id %u)", op, in[k]);
        }
        int smp = op >= R_SampleFirst && op <= R_SampleLast, sps = op >= R_SparseFirst && op <= R_SparseLast, gat = op == R_Gather || op == R_DrefGather || op == R_SparseGather || op == R_SparseDrefGather;
        if (a != 3 || len < 5 || !(smp || sps || gat || op == R_QueryLod)) { if (!put_n(&o, in, len)) FAIL("out of memory"); i += len; continue; }
        uint32_t coord = in[4], ct = coord < bound ? rt[coord] : 0, nc = ct < bound ? vec[ct] : 0, st = in[3] < bound ? rt[in[3]] : 0, it = st < bound ? si_of[st] : 0;
        if (nc < 2 || !it) FAIL("a sample (id %u) whose coordinate is no float vector", in[2]);
        uint32_t img = nb++, isz = nb++, sz = nb++, c2 = coord, off = 0;
        EMIT(R_Image, it, img, in[3]); EMIT(R_QuerySizeLod, v2i, isz, img, zero); EMIT(R_ConvertSToF, v2f, sz, isz);
        const uint32_t *cc = def[coord] ? w + def[coord] : NULL; uint32_t e[2] = {0}, t[2] = {0}, low = 0;   // c + float(offset) / float(size), per component?
        if (cc && (cc[0] & 0xffff) == R_CompositeConstruct && (cc[0] >> 16) == 3 + nc) for (uint32_t c = 0; c < 2; c++) {
            const uint32_t *p = cc[3 + c] < bound && def[cc[3 + c]] ? w + def[cc[3 + c]] : NULL; if (!p || (p[0] & 0xffff) != R_FAdd || p[3] >= bound || p[4] >= bound) break;
            const uint32_t *d = def[p[4]] ? w + def[p[4]] : NULL; if (!d || (d[0] & 0xffff) != R_FDiv || d[3] >= bound || d[4] >= bound || !def[d[3]] || !def[d[4]]) break;
            const uint32_t *n = w + def[d[3]], *q = w + def[d[4]]; if ((n[0] & 0xffff) != R_ConvertSToF || (q[0] & 0xffff) != R_ConvertSToF || q[3] >= bound || !def[q[3]]) break;
            q = w + def[q[3]]; if ((q[0] & 0xffff) != R_CompositeExtract || q[3] >= bound || !def[q[3]] || (w[def[q[3]]] & 0xffff) != R_QuerySizeLod) break;
            e[c] = p[3]; t[c] = p[4]; low++;
        }
        if (low == 1) FAIL("a sample (id %u) with an offset in one component only", in[2]);
        if (low) { c2 = nb++; off = nb++; EMIT(R_CompositeConstruct, v2f, c2, e[0], e[1]); EMIT(R_CompositeConstruct, v2f, off, t[0], t[1]); }
        else if (nc > 2) { c2 = nb++; EMIT(R_VectorShuffle, v2f, c2, coord, coord, 0, 1); }
#define NORM(v) do { if (fac) { uint32_t s_ = nb++; EMIT(R_VectorTimesScalar, v2f, s_, v, fac); v = s_; } uint32_t d_ = nb++; EMIT(R_FDiv, v2f, d_, v, sz); v = d_; } while (0)
        NORM(c2);
        if (off) { uint32_t s = nb++; EMIT(R_FAdd, v2f, s, c2, off); c2 = s; }
        if (nc == 3) { uint32_t s = nb++; EMIT(R_VectorShuffle, ct, s, c2, coord, 0, 1, 4); c2 = s; }
        else if (nc == 4) { uint32_t s = nb++; EMIT(R_VectorShuffle, ct, s, c2, coord, 0, 1, 4, 5); c2 = s; }
        uint32_t g[2] = {0}, gp = 0;
        if (smp || sps) {
            uint32_t k = (op - (smp ? (uint32_t)R_SampleFirst : (uint32_t)R_SparseFirst)) & 3, mi = k >= 2 ? 6 : 5;   // (a comparison sample has its reference before the operands)
            if (len > mi && (in[mi] & 4)) {
                gp = mi + 1 + (in[mi] & 1) + (in[mi] >> 1 & 1);
                if (gp + 1 >= len) FAIL("a sample (id %u) with short gradients", in[2]);
                g[0] = in[gp]; g[1] = in[gp + 1]; NORM(g[0]); NORM(g[1]);
            }
        }
        if (!put_n(&o, in, len)) FAIL("out of memory");
        o.w[o.n - len + 4] = c2; if (gp) { o.w[o.n - len + gp] = g[0]; o.w[o.n - len + gp + 1] = g[1]; }
        i += len;
    }
    o.w[3] = nb;
    free(bind); free(set); free(ptee); free(rt); free(tag); free(si_of); free(vec); free(def);
    *out_nw = o.n; return o.w;
fail:
    free(bind); free(set); free(ptee); free(rt); free(tag); free(si_of); free(vec); free(def); free(o.w);
    return NULL;
#undef NORM
#undef EMIT
#undef FAIL
}
// The module of a pair of texture masks (vka_gkey.tex_u / tex_s, a compute pipeline's umask / smask): a binding in umask alone is retyped uint, in smask alone int
// (vka_spv_img_retype), in both a rectangle texture (vka_spv_rect_norm). VKA_RECT_SCALED in both: the rectangle textures are scaled images, scale times the game's size
uint32_t *vka_spv_tex_variant(const uint32_t *w, size_t nw, uint32_t base, uint64_t umask, uint64_t smask, float scale, size_t *out_nw, char *err, size_t errn) {
    uint64_t rect = umask & smask & ~VKA_RECT_SCALED; int scaled = (umask & smask & VKA_RECT_SCALED) != 0;
    uint64_t um = umask & ~smask, sm = smask & ~umask;
    if (!rect) return vka_spv_img_retype(w, nw, base, um, sm, out_nw, err, errn);
    uint32_t *r = NULL; size_t rn = nw;
    if (um | sm) { if (!(r = vka_spv_img_retype(w, nw, base, um, sm, &rn, err, errn))) return NULL; }
    uint32_t *o = vka_spv_rect_norm(r ? r : w, rn, base, rect, scaled ? scale : 1.0f, out_nw, err, errn);
    free(r); return o;
}

// ---------- Phase 3: Geometry-Shader emulation of PerVertexKHR + BaryCoordKHR ----------

// Classify a 32-bit scalar or vector type id (using def[]): kind 1=float, 2=sint, 3=uint; comps 1..4. Returns 1 on match, 0 otherwise.
static int bary_classify_type(const uint32_t *w, const uint32_t *def, uint32_t bound, uint32_t tid, uint8_t *kind, uint8_t *comps) {
    if (!tid || tid >= bound || !def[tid]) return 0;
    uint32_t di = def[tid], op = w[di] & 0xffff, len = w[di] >> 16;
    uint32_t sc = tid; uint8_t nc = 1;
    if (op == OpTypeVector && len >= 4) {
        sc = w[di + 2]; uint32_t n = w[di + 3];
        if (n < 2 || n > 4 || sc >= bound || !def[sc]) return 0;
        nc = (uint8_t)n; di = def[sc]; op = w[di] & 0xffff; len = w[di] >> 16;
    }
    if (op == OpTypeFloat && len >= 3 && w[di + 2] == 32) { *kind = 1; *comps = nc; return 1; }
    if (op == OpTypeInt && len >= 4 && w[di + 2] == 32) { *kind = w[di + 3] ? 2 : 3; *comps = nc; return 1; }
    return 0;
}

int vka_spv_vs_outs(const uint32_t *w, size_t nw, vka_vs_out_sig *out) {
    enum { OpTypeArray_ = 28, OpTypeStruct_ = 30, OpConstant_ = 43, DecBuiltIn = 11, DecComponent = 31, SCOutput_ = 3 };
    memset(out, 0, sizeof *out);
    if (!w || nw < 5 || w[0] != 0x07230203u) return -1;
    uint32_t bound = w[3];
    if (!bound || bound > 0x400000u) return -1;
    uint32_t *def = calloc(bound, sizeof *def);
    uint32_t *loc = calloc(bound, sizeof *loc);
    uint32_t *cval = calloc(bound, sizeof *cval);
    uint8_t *in_ep = calloc(bound, 1), *has_comp = calloc(bound, 1), *has_c = calloc(bound, 1);
    uint32_t *bi = calloc(bound, sizeof *bi);
    if (!def || !loc || !cval || !in_ep || !has_comp || !has_c || !bi) {
        free(def); free(loc); free(cval); free(in_ep); free(has_comp); free(has_c); free(bi); return -1;
    }
    size_t first_fn = nw;
    for (size_t i = 5; i < nw;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        if (!len || len > nw - i) goto fail;
        if (op == OpFunction) { first_fn = i; break; }
        if (op == OpEntryPoint && len >= 4) {
            size_t s = 3;
            while (s < len && !(((w[i + s] >> 24) & 0xff) == 0 || ((w[i + s] >> 16) & 0xff) == 0 || ((w[i + s] >> 8) & 0xff) == 0 || (w[i + s] & 0xff) == 0)) s++;
            for (size_t k = s + 1; k < len; k++) if (w[i + k] < bound) in_ep[w[i + k]] = 1;
        } else if (op >= 19 && op < 39 && len >= 2 && w[i + 1] < bound) def[w[i + 1]] = (uint32_t)i;
        else if (op == OpVariable && len >= 4 && w[i + 2] < bound) def[w[i + 2]] = (uint32_t)i;
        else if (op == OpConstant_ && len == 4 && w[i + 2] < bound) { def[w[i + 2]] = (uint32_t)i; cval[w[i + 2]] = w[i + 3]; has_c[w[i + 2]] = 1; }
        else if (op == OpDecorate && len >= 4 && w[i + 1] < bound) {
            if (w[i + 2] == DecLocation) loc[w[i + 1]] = w[i + 3] + 1;
            else if (w[i + 2] == DecComponent && w[i + 3] != 0) has_comp[w[i + 1]] = 1;
            else if (w[i + 2] == DecBuiltIn) bi[w[i + 1]] = w[i + 3] + 1;
        }
        i += len;
    }
    // Check struct member BuiltIn decorations for gl_PerVertex outputs
    for (uint32_t id = 1; id < bound; id++) {
        if (!in_ep[id] || !def[id]) continue;
        uint32_t dv = def[id];
        if ((w[dv] & 0xffff) != OpVariable || w[dv + 3] != SCOutput_) continue;
        if (has_comp[id]) goto fail;
        uint32_t dp = def[w[dv + 1]];
        if (!dp || (w[dp] & 0xffff) != OpTypePointer) continue;
        uint32_t vt = w[dp + 3];
        if (bi[id]) {
            uint32_t b = bi[id] - 1;
            if (b == 1) out->has_psize = 1;
            else if (b == 9) out->has_layer = 1;
            else if (b == 10) out->has_vpindex = 1;
            else if ((b == 3 || b == 4) && vt < bound && def[vt] && (w[def[vt]] & 0xffff) == OpTypeArray_) {
                uint32_t lid = w[def[vt] + 3]; uint32_t alen = (lid < bound && has_c[lid]) ? cval[lid] : 0;
                if (alen > 8) goto fail;
                if (b == 3) out->clip_len = (uint8_t)alen; else out->cull_len = (uint8_t)alen;
            }
            continue;
        }
        if (vt < bound && def[vt] && (w[def[vt]] & 0xffff) == OpTypeStruct_) {
            // Scan OpMemberDecorate for this struct type
            uint32_t st_i = def[vt], st_len = w[st_i] >> 16;
            for (size_t i = 5; i < first_fn; i += w[i] >> 16) {
                if ((w[i] & 0xffff) == OpMemberDecorate && (w[i] >> 16) >= 5 && w[i + 1] == vt && w[i + 3] == DecBuiltIn) {
                    uint32_t mem = w[i + 2], b = w[i + 4];
                    if (b == 1) out->has_psize = 1;
                    else if (b == 9) out->has_layer = 1;
                    else if (b == 10) out->has_vpindex = 1;
                    else if ((b == 3 || b == 4) && 2 + mem < st_len) {
                        uint32_t mt = w[st_i + 2 + mem];
                        if (mt < bound && def[mt] && (w[def[mt]] & 0xffff) == OpTypeArray_) {
                            uint32_t lid = w[def[mt] + 3]; uint32_t alen = (lid < bound && has_c[lid]) ? cval[lid] : 0;
                            if (alen > 8) goto fail;
                            if (b == 3) out->clip_len = (uint8_t)alen; else out->cull_len = (uint8_t)alen;
                        }
                    }
                }
            }
            continue;
        }
        if (!loc[id]) continue;
        uint32_t L = loc[id] - 1;
        uint8_t k = 0, nc = 0;
        if (bary_classify_type(w, def, bound, vt, &k, &nc)) {
            if (L < 32) { out->out_mask |= 1u << L; out->out_kind[L] = k; out->out_comps[L] = nc; }
        } else if (vt < bound && def[vt] && (w[def[vt]] & 0xffff) == OpTypeArray_) {
            uint32_t el = w[def[vt] + 2], lid = w[def[vt] + 3];
            uint32_t alen = (lid < bound && has_c[lid]) ? cval[lid] : 0;
            if (alen && bary_classify_type(w, def, bound, el, &k, &nc)) {
                for (uint32_t a = 0; a < alen && L + a < 32; a++) {
                    out->out_mask |= 1u << (L + a); out->out_kind[L + a] = k; out->out_comps[L + a] = nc;
                }
            }
        }
    }
    free(def); free(loc); free(cval); free(in_ep); free(has_comp); free(has_c); free(bi);
    return 0;
fail:
    free(def); free(loc); free(cval); free(in_ep); free(has_comp); free(has_c); free(bi);
    return -1;
}

uint32_t *vka_spv_bary_to_gs(const uint32_t *w, size_t nw, uint32_t max_locs, vka_bary_gs_info *info, size_t *out_nw, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    enum { OpCapability_ = 17, OpExtension_ = 10, OpTypeArray_ = 28, OpConstant_ = 43, OpCompositeConstruct_ = 80,
           DecBuiltIn = 11, DecNoPersp = 13, DecFlat = 14, DecComponent = 31, DecPerVertex = 5285,
           CapBary = 5284, BIBary = 5286, BIBaryNoPersp = 5287 };
    uint32_t *def = NULL, *loc = NULL, *cval = NULL, *ptr_el = NULL, *alias = NULL;
    uint32_t (*pv_var)[3] = NULL;
    uint8_t *kind = NULL, *in_ep = NULL, *has_c = NULL, *has_comp = NULL;
    vec_t o = {0};
    if (errn) err[0] = 0;
    *out_nw = 0;
    memset(info, 0, sizeof *info);
    if (!w || nw < 5 || w[0] != 0x07230203u) FAIL("not SPIR-V");
    if (nw > UINT32_MAX) FAIL("module too large");
    uint32_t bound = w[3];
    if (!bound || bound > 0x400000u) FAIL("invalid ID bound %u", bound);
    if (max_locs > 32) max_locs = 32;
    if (!(def = calloc(bound, sizeof *def)) || !(loc = calloc(bound, sizeof *loc)) || !(cval = calloc(bound, sizeof *cval)) ||
        !(ptr_el = calloc(bound, sizeof *ptr_el)) || !(alias = calloc(bound, sizeof *alias)) || !(pv_var = calloc(bound, sizeof *pv_var)) ||
        !(kind = calloc(bound, 1)) || !(in_ep = calloc(bound, 1)) || !(has_c = calloc(bound, 1)) || !(has_comp = calloc(bound, 1)))
        FAIL("out of memory");

    size_t first_decl = 0, first_fn = 0; int any = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        if (!len || len > nw - i) FAIL("bad instruction at word %zu", i);
        if (op == OpFunction && !first_fn) first_fn = i;
        if (!first_decl && (op >= 19 && op <= 59)) first_decl = i;
        if (op == OpEntryPoint && len >= 4) {
            size_t s = 3;
            while (s < len && !(((w[i + s] >> 24) & 0xff) == 0 || ((w[i + s] >> 16) & 0xff) == 0 || ((w[i + s] >> 8) & 0xff) == 0 || (w[i + s] & 0xff) == 0)) s++;
            for (size_t k = s + 1; k < len; k++) if (w[i + k] < bound) in_ep[w[i + k]] = 1;
        }
        if (!first_fn && op >= 19 && op < 39 && len >= 2 && w[i + 1] < bound) def[w[i + 1]] = (uint32_t)i;
        if (!first_fn && op == OpVariable && len >= 4 && w[i + 2] < bound) def[w[i + 2]] = (uint32_t)i;
        if (!first_fn && op == OpConstant_ && len == 4 && w[i + 2] < bound) { def[w[i + 2]] = (uint32_t)i; cval[w[i + 2]] = w[i + 3]; has_c[w[i + 2]] = 1; }
        if (op == OpDecorate && len >= 3 && w[i + 1] < bound) {
            uint32_t id = w[i + 1];
            if (w[i + 2] == DecPerVertex) { kind[id] = 1; any = 1; }
            else if (w[i + 2] == DecBuiltIn && len >= 4 && w[i + 3] == BIBary) { kind[id] = 2; any = 1; }
            else if (w[i + 2] == DecBuiltIn && len >= 4 && w[i + 3] == BIBaryNoPersp) { kind[id] = 3; any = 1; }
            else if (w[i + 2] == DecLocation && len >= 4) loc[id] = w[i + 3] + 1;
            else if (w[i + 2] == DecComponent && len >= 4 && w[i + 3] != 0) has_comp[id] = 1;
        }
        i += len;
    }
    if (!any) goto none;
    if (!first_fn || !first_decl) FAIL("no function or declarations");

    // Collect ordinary FS inputs and validate PerVertexKHR / BaryCoordKHR variables.
    uint32_t used_locs = 0;
    for (uint32_t id = 1; id < bound; id++) {
        if (!in_ep[id] || !def[id]) continue;
        uint32_t dv = def[id];
        if ((w[dv] & 0xffff) != OpVariable || w[dv + 3] != SCInput) continue;
        if (kind[id] == 1) continue;
        if (kind[id] == 2) { info->bary_persp = 1; continue; }
        if (kind[id] == 3) { info->bary_nopersp = 1; continue; }
        if (!loc[id]) continue;
        if (has_comp[id]) FAIL("ordinary input %u has non-zero Component", id);
        uint32_t L = loc[id] - 1;
        uint32_t dp = def[w[dv + 1]];
        if (!dp || (w[dp] & 0xffff) != OpTypePointer) FAIL("input %u has no pointer type", id);
        uint32_t vt = w[dp + 3]; uint8_t tk = 0, nc = 0;
        if (bary_classify_type(w, def, bound, vt, &tk, &nc)) {
            if (L >= 32) FAIL("input location %u >= 32", L);
            used_locs |= 1u << L; info->in_mask |= 1u << L; info->in_kind[L] = tk; info->in_comps[L] = nc;
        } else if (vt < bound && def[vt] && (w[def[vt]] & 0xffff) == OpTypeArray_) {
            uint32_t el = w[def[vt] + 2], lid = w[def[vt] + 3];
            uint32_t alen = (lid < bound && has_c[lid]) ? cval[lid] : 0;
            if (!alen || !bary_classify_type(w, def, bound, el, &tk, &nc) || L + alen > 32) FAIL("unsupported input array at loc %u", L);
            for (uint32_t a = 0; a < alen; a++) { used_locs |= 1u << (L + a); info->in_mask |= 1u << (L + a); info->in_kind[L + a] = tk; info->in_comps[L + a] = nc; }
        } else FAIL("unsupported input type at loc %u", L);
    }

    uint32_t nb = bound;
    // Pre-reserve every PerVertexKHR primary location L so pv_loc[L][0] = L never gets taken by another attribute's secondary slot.
    for (uint32_t id = 1; id < bound; id++) if (kind[id] == 1) {
        if (!loc[id] || loc[id] - 1 >= 32) FAIL("per-vertex %u has invalid location", id);
        uint32_t L = loc[id] - 1;
        if (info->in_mask & (1u << L)) FAIL("per-vertex location %u collides with ordinary input", L);
        if (info->pv_mask & (1u << L)) FAIL("duplicate per-vertex location %u", L);
        if (L >= max_locs) FAIL("per-vertex location %u >= max_locs %u", L, max_locs);
        info->pv_mask |= 1u << L;
        used_locs |= 1u << L;
    }
    // Helper to allocate a free location < max_locs.
    #define ALLOC_LOC(out_loc) do { \
        uint32_t got_ = 32; \
        for (uint32_t cand_ = 0; cand_ < max_locs; cand_++) if (!(used_locs & (1u << cand_))) { got_ = cand_; break; } \
        if (got_ >= max_locs) FAIL("exceeds %u locations for GS barycentric emulation", max_locs); \
        used_locs |= 1u << got_; *(out_loc) = (uint8_t)got_; \
    } while (0)

    for (uint32_t id = 1; id < bound; id++) {
        if (kind[id] != 1) continue;
        uint32_t dv = def[id];
        if (!dv || (w[dv] & 0xffff) != OpVariable || w[dv + 3] != SCInput) FAIL("per-vertex %u is not an input variable", id);
        uint32_t L = loc[id] - 1;
        uint32_t dp = def[w[dv + 1]];
        if (!dp || (w[dp] & 0xffff) != OpTypePointer) FAIL("per-vertex %u: no pointer type", id);
        uint32_t da = def[w[dp + 3]];
        if (!da || (w[da] & 0xffff) != OpTypeArray_) FAIL("per-vertex %u: not an array", id);
        uint32_t el = w[da + 2]; uint8_t tk = 0, nc = 0;
        if (!bary_classify_type(w, def, bound, el, &tk, &nc)) FAIL("per-vertex %u: unsupported element type", id);
        info->pv_kind[L] = tk; info->pv_comps[L] = nc;
        // Find or allocate OpTypePointer Input el
        uint32_t pe = 0;
        for (size_t i = 5; i < first_fn; i += w[i] >> 16)
            if (w[i] == (4u << 16 | OpTypePointer) && w[i + 2] == SCInput && w[i + 3] == el) { pe = w[i + 1]; break; }
        if (!pe) {
            for (uint32_t j = 1; j < id; j++) if (kind[j] == 1 && ptr_el[j] >= bound && w[def[w[def[w[def[j] + 1]] + 3]] + 2] == el) { pe = ptr_el[j]; break; }
            if (!pe) pe = nb++;
        }
        ptr_el[id] = pe;
        info->pv_loc[L][0] = (uint8_t)L;
        ALLOC_LOC(&info->pv_loc[L][1]);
        ALLOC_LOC(&info->pv_loc[L][2]);
        pv_var[id][0] = nb++; pv_var[id][1] = nb++; pv_var[id][2] = nb++;
    }
    if (info->bary_persp) ALLOC_LOC(&info->bary_loc_p);
    if (info->bary_nopersp) ALLOC_LOC(&info->bary_loc_np);
    #undef ALLOC_LOC

    // Pre-scan function bodies to validate all uses of PerVertexKHR variables and record 1-index aliases.
    for (size_t i = first_fn; i < nw;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 4 && w[i + 3] < bound && kind[w[i + 3]] == 1) {
            if (len < 5) FAIL("access chain into per-vertex without vertex index");
            uint32_t idx_id = w[i + 4];
            if (idx_id >= bound || !has_c[idx_id] || cval[idx_id] > 2) FAIL("non-constant per-vertex index");
            if (len == 5) {
                if (w[i + 2] >= bound) FAIL("bad result id");
                alias[w[i + 2]] = pv_var[w[i + 3]][cval[idx_id]];
            }
        } else if (op == OpLoad && len >= 4 && w[i + 3] < bound && kind[w[i + 3]] == 1) {
            // Whole [3]T load is supported below (3 loads + OpCompositeConstruct).
        } else {
            // Refuse unexpected pointer uses (e.g. OpFunctionCall passing pv_var pointer, OpCopyObject of pv_var or alias).
            uint32_t first_op = (op == 57) ? 4 : (op == 62) ? 1 : (op == 83 || op == 63) ? 3 : len;
            for (uint32_t k = first_op; k < len; k++) {
                uint32_t id = w[i + k];
                if (id < bound && (kind[id] == 1 || alias[id])) FAIL("unsupported op %u on per-vertex pointer", op);
            }
        }
        i += len;
    }

    // Pass 2: emit rewritten SPIR-V.
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    for (size_t i = 5; i < nw;) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffff;
        const uint32_t *x = w + i;
        if (i == first_decl) {
            // Emit Location + Flat decorations for all new pv_var[id][0..2]
            for (uint32_t id = 1; id < bound; id++) if (kind[id] == 1) {
                uint32_t L = loc[id] - 1;
                for (int v = 0; v < 3; v++) {
                    uint32_t d[] = {4u << 16 | OpDecorate, pv_var[id][v], DecLocation, info->pv_loc[L][v],
                                    3u << 16 | OpDecorate, pv_var[id][v], DecFlat};
                    if (!put_n(&o, d, 7)) FAIL("out of memory");
                }
            }
        }
        if (i == first_fn) {
            // Emit new OpTypePointer (if newly created) and OpVariable declarations for pv_var[id][0..2]
            for (uint32_t id = 1; id < bound; id++) if (kind[id] == 1) {
                if (ptr_el[id] >= bound) {
                    int made = 0;
                    for (uint32_t j = 1; j < id; j++) if (kind[j] == 1 && ptr_el[j] == ptr_el[id]) made = 1;
                    if (!made) {
                        uint32_t el = w[def[w[def[w[def[id] + 1]] + 3]] + 2];
                        uint32_t tp[] = {4u << 16 | OpTypePointer, ptr_el[id], SCInput, el};
                        if (!put_n(&o, tp, 4)) FAIL("out of memory");
                    }
                }
                for (int v = 0; v < 3; v++) {
                    uint32_t vr[] = {4u << 16 | OpVariable, ptr_el[id], pv_var[id][v], SCInput};
                    if (!put_n(&o, vr, 4)) FAIL("out of memory");
                }
            }
        }
        i += len;

        if (op == OpCapability_ && len >= 2 && x[1] == CapBary) continue;
        if (op == OpExtension_) { const char *s = (const char *)(x + 1); if (strstr(s, "fragment_shader_barycentric")) continue; }
        if ((op == OpName || op == OpDecorate) && len >= 2 && x[1] < bound && kind[x[1]] == 1) continue;
        if (op == OpDecorate && len >= 4 && x[1] < bound && (kind[x[1]] == 2 || kind[x[1]] == 3) && x[2] == DecBuiltIn) {
            uint32_t d1[] = {4u << 16 | OpDecorate, x[1], DecLocation, kind[x[1]] == 2 ? info->bary_loc_p : info->bary_loc_np};
            if (!put_n(&o, d1, 4)) FAIL("out of memory");
            if (kind[x[1]] == 3) { uint32_t d2[] = {3u << 16 | OpDecorate, x[1], DecNoPersp}; if (!put_n(&o, d2, 3)) FAIL("out of memory"); }
            continue;
        }
        if (op == OpEntryPoint && len >= 4) {
            size_t at = o.n, s = 3;
            while (s < len && !(((x[s] >> 24) & 0xff) == 0 || ((x[s] >> 16) & 0xff) == 0 || ((x[s] >> 8) & 0xff) == 0 || (x[s] & 0xff) == 0)) s++;
            s++;
            if (!put_n(&o, x, s > len ? len : s)) FAIL("out of memory");
            for (size_t k = s; k < len; k++) {
                if (x[k] < bound && kind[x[k]] == 1) {
                    if (!put_n(&o, pv_var[x[k]], 3)) FAIL("out of memory");
                } else if (!put(&o, x[k])) FAIL("out of memory");
            }
            o.w[at] = (uint32_t)(o.n - at) << 16 | OpEntryPoint;
            continue;
        }
        if (op == OpVariable && len >= 4 && x[2] < bound && kind[x[2]] == 1) continue;

        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && len >= 4 && x[3] < bound) {
            if (kind[x[3]] == 1) {
                uint32_t k = cval[x[4]];
                if (len == 5) continue;   // replaced via alias[x[2]]
                uint32_t h[] = {(len - 1) << 16 | op, x[1], x[2], pv_var[x[3]][k]};
                if (!put_n(&o, h, 4) || !put_n(&o, x + 5, len - 5)) FAIL("out of memory");
                continue;
            }
            if (alias[x[3]]) {
                uint32_t h[] = {x[0], x[1], x[2], alias[x[3]]};
                if (!put_n(&o, h, 4) || !put_n(&o, x + 4, len - 4)) FAIL("out of memory");
                continue;
            }
        }
        if (op == OpLoad && len >= 4 && x[3] < bound) {
            if (kind[x[3]] == 1) {
                uint32_t el = w[def[w[def[w[def[x[3]] + 1]] + 3]] + 2];
                uint32_t v0 = nb++, v1 = nb++, v2 = nb++;
                uint32_t l0[] = {4u << 16 | OpLoad, el, v0, pv_var[x[3]][0],
                                 4u << 16 | OpLoad, el, v1, pv_var[x[3]][1],
                                 4u << 16 | OpLoad, el, v2, pv_var[x[3]][2],
                                 6u << 16 | OpCompositeConstruct_, x[1], x[2], v0, v1, v2};
                if (!put_n(&o, l0, 18)) FAIL("out of memory");
                continue;
            }
            if (alias[x[3]]) {
                uint32_t h[] = {x[0], x[1], x[2], alias[x[3]]};
                if (!put_n(&o, h, 4) || !put_n(&o, x + 4, len - 4)) FAIL("out of memory");
                continue;
            }
        }
        if (!put_n(&o, x, len)) FAIL("out of memory");
    }
    o.w[3] = nb; *out_nw = o.n;
    info->active = 1;
    free(def); free(loc); free(cval); free(ptr_el); free(alias); free(pv_var); free(kind); free(in_ep); free(has_c); free(has_comp);
    return o.w;
none:
fail:
    free(def); free(loc); free(cval); free(ptr_el); free(alias); free(pv_var); free(kind); free(in_ep); free(has_c); free(has_comp); free(o.w);
    return NULL;
#undef FAIL
}

// Helper for vka_spv_make_bary_gs: convert a value of (sk, sc) to (dk, dc), emitting instructions into body.
static uint32_t gs_convert_val(vec_t *b, uint32_t *nb, uint32_t val, uint8_t sk, uint8_t sc, uint8_t dk, uint8_t dc,
                               const uint32_t t_sc[4], const uint32_t t_vec[4][5], const uint32_t c_zero[4], uint32_t c_f1) {
    enum { OpCompositeConstruct_ = 80, OpCompositeExtract_ = 81 };
    if (sc != dc) {
        if (dc == 1) {
            uint32_t r = (*nb)++;
            uint32_t ins[] = {5u << 16 | OpCompositeExtract_, t_sc[sk], r, val, 0};
            if (!put_n(b, ins, 5)) return 0;
            val = r;
        } else {
            uint32_t comp[4];
            for (uint8_t c = 0; c < dc; c++) {
                if (c < sc) {
                    if (sc == 1) comp[c] = val;
                    else {
                        uint32_t r = (*nb)++;
                        uint32_t ins[] = {5u << 16 | OpCompositeExtract_, t_sc[sk], r, val, c};
                        if (!put_n(b, ins, 5)) return 0;
                        comp[c] = r;
                    }
                } else comp[c] = (sk == 1 && c == 3) ? c_f1 : c_zero[sk];
            }
            uint32_t r = (*nb)++;
            uint32_t hdr[] = {(3u + dc) << 16 | OpCompositeConstruct_, t_vec[sk][dc], r};
            if (!put_n(b, hdr, 3) || !put_n(b, comp, dc)) return 0;
            val = r;
        }
    }
    if (sk != dk) {
        uint32_t r = (*nb)++;
        uint32_t dst_t = (dc == 1) ? t_sc[dk] : t_vec[dk][dc];
        uint32_t ins[] = {4u << 16 | OpBitcast, dst_t, r, val};
        if (!put_n(b, ins, 4)) return 0;
        val = r;
    }
    return val;
}

uint32_t *vka_spv_make_bary_gs(const vka_vs_out_sig *vs, const vka_bary_gs_info *fs, size_t *out_nw, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    enum { OpMemoryModel_ = 14, OpExecutionMode_ = 16, OpCapability_ = 17, OpTypeVoid_ = 19, OpTypeArray_ = 28, OpTypeStruct_ = 30,
           OpTypeFunction_ = 33, OpConstant_ = 43, OpConstantComposite_ = 44, OpFunctionEnd_ = 56, OpStore_ = 62,
           OpCompositeConstruct_ = 80, OpEmitVertex_ = 218, OpEndPrimitive_ = 219, OpLabel_ = 248, OpReturn_ = 253,
           CapShader = 1, CapGeometry = 2, CapClip = 32, CapCull = 33, CapMultiVP = 57,
           EMGeometry = 3, ModeInvocations = 0, ModeTriangles = 22, ModeOutputVertices = 26, ModeOutTriStrip = 29,
           DecBlock = 2, DecBuiltIn = 11, DecNoPersp = 13, DecFlat = 14, SCOutput_ = 3 };
    vec_t o = {0}, dec = {0}, types = {0}, body = {0}, iface = {0};
    if (errn) err[0] = 0;
    *out_nw = 0;
    if (!vs || !fs || !fs->active) FAIL("invalid bary_gs arguments");

    uint32_t nb = 1;
    uint32_t fn_main = nb++, lbl_entry = nb++;
    uint32_t t_void = nb++, t_fn = nb++;
    uint32_t t_sc[4] = {0}; t_sc[1] = nb++; t_sc[2] = nb++; t_sc[3] = nb++; // 1=f32, 2=i32, 3=u32
    uint32_t t_vec[4][5] = {{0}};
    for (int k = 1; k <= 3; k++) { t_vec[k][1] = t_sc[k]; for (int c = 2; c <= 4; c++) t_vec[k][c] = nb++; }
    // Constants: u32 3, i32 0..7, f32 0.0 / 1.0, i32 0, u32 0, vec3 bary (1,0,0)/(0,1,0)/(0,0,1)
    uint32_t c_u3 = nb++;
    uint32_t c_i[8]; for (int i = 0; i < 8; i++) c_i[i] = nb++;
    uint32_t c_f0 = nb++, c_f1 = nb++, c_u0 = nb++;
    uint32_t c_zero[4] = {0, c_f0, c_i[0], c_u0};
    uint32_t c_bary[3]; c_bary[0] = nb++; c_bary[1] = nb++; c_bary[2] = nb++;

    // Emit basic types & constants into `types`
    {
        uint32_t h[] = {2u << 16 | OpTypeVoid_, t_void,
                        3u << 16 | OpTypeFunction_, t_fn, t_void,
                        3u << 16 | OpTypeFloat, t_sc[1], 32,
                        4u << 16 | OpTypeInt, t_sc[2], 32, 1,
                        4u << 16 | OpTypeInt, t_sc[3], 32, 0};
        if (!put_n(&types, h, sizeof h / 4)) FAIL("out of memory");
        for (int k = 1; k <= 3; k++) for (int c = 2; c <= 4; c++) {
            uint32_t v[] = {4u << 16 | OpTypeVector, t_vec[k][c], t_sc[k], (uint32_t)c};
            if (!put_n(&types, v, 4)) FAIL("out of memory");
        }
        uint32_t cu[] = {4u << 16 | OpConstant_, t_sc[3], c_u3, 3,
                         4u << 16 | OpConstant_, t_sc[3], c_u0, 0,
                         4u << 16 | OpConstant_, t_sc[1], c_f0, 0x00000000u,
                         4u << 16 | OpConstant_, t_sc[1], c_f1, 0x3f800000u};
        if (!put_n(&types, cu, sizeof cu / 4)) FAIL("out of memory");
        for (int i = 0; i < 8; i++) { uint32_t ci[] = {4u << 16 | OpConstant_, t_sc[2], c_i[i], (uint32_t)i}; if (!put_n(&types, ci, 4)) FAIL("out of memory"); }
        uint32_t cb[] = {6u << 16 | OpConstantComposite_, t_vec[1][3], c_bary[0], c_f1, c_f0, c_f0,
                         6u << 16 | OpConstantComposite_, t_vec[1][3], c_bary[1], c_f0, c_f1, c_f0,
                         6u << 16 | OpConstantComposite_, t_vec[1][3], c_bary[2], c_f0, c_f0, c_f1};
        if (!put_n(&types, cb, sizeof cb / 4)) FAIL("out of memory");
    }

    // Pointer caches: Input array[3], Input scalar/vec, Output scalar/vec
    uint32_t t_arr3[4][5] = {{0}}, p_in_arr3[4][5] = {{0}}, p_in_v[4][5] = {{0}}, p_out_v[4][5] = {{0}};
    #define ENSURE_IN_ARR3(k, c) do { \
        if (!t_arr3[k][c]) { \
            t_arr3[k][c] = nb++; p_in_arr3[k][c] = nb++; p_in_v[k][c] = nb++; \
            uint32_t d_[] = {4u << 16 | OpTypeArray_, t_arr3[k][c], t_vec[k][c], c_u3, \
                             4u << 16 | OpTypePointer, p_in_arr3[k][c], SCInput, t_arr3[k][c], \
                             4u << 16 | OpTypePointer, p_in_v[k][c], SCInput, t_vec[k][c]}; \
            if (!put_n(&types, d_, 12)) FAIL("out of memory"); \
        } \
    } while (0)
    #define ENSURE_OUT_V(k, c) do { \
        if (!p_out_v[k][c]) { \
            p_out_v[k][c] = nb++; \
            uint32_t d_[] = {4u << 16 | OpTypePointer, p_out_v[k][c], SCOutput_, t_vec[k][c]}; \
            if (!put_n(&types, d_, 4)) FAIL("out of memory"); \
        } \
    } while (0)

    // gl_PerVertex struct (Position + optional PointSize, ClipDistance, CullDistance)
    uint32_t t_clip = 0, t_cull = 0, c_clip = 0, c_cull = 0;
    if (vs->clip_len) {
        c_clip = nb++; t_clip = nb++;
        uint32_t d[] = {4u << 16 | OpConstant_, t_sc[3], c_clip, vs->clip_len, 4u << 16 | OpTypeArray_, t_clip, t_sc[1], c_clip};
        if (!put_n(&types, d, 8)) FAIL("out of memory");
    }
    if (vs->cull_len) {
        c_cull = nb++; t_cull = nb++;
        uint32_t d[] = {4u << 16 | OpConstant_, t_sc[3], c_cull, vs->cull_len, 4u << 16 | OpTypeArray_, t_cull, t_sc[1], c_cull};
        if (!put_n(&types, d, 8)) FAIL("out of memory");
    }
    uint32_t pv_mems[4], pv_bi[4]; uint32_t n_pvm = 0;
    pv_mems[n_pvm] = t_vec[1][4]; pv_bi[n_pvm++] = 0;   // Position
    int m_psize = -1, m_clip = -1, m_cull = -1;
    if (vs->has_psize) { m_psize = (int)n_pvm; pv_mems[n_pvm] = t_sc[1]; pv_bi[n_pvm++] = 1; }
    if (vs->clip_len)  { m_clip  = (int)n_pvm; pv_mems[n_pvm] = t_clip;  pv_bi[n_pvm++] = 3; }
    if (vs->cull_len)  { m_cull  = (int)n_pvm; pv_mems[n_pvm] = t_cull;  pv_bi[n_pvm++] = 4; }

    uint32_t t_pv = nb++, t_pv3 = nb++, p_in_pv3 = nb++, p_out_pv = nb++, v_in_pv = nb++, v_out_pv = nb++;
    {
        uint32_t sh[] = {(2u + n_pvm) << 16 | OpTypeStruct_, t_pv};
        if (!put_n(&types, sh, 2) || !put_n(&types, pv_mems, n_pvm)) FAIL("out of memory");
        uint32_t d[] = {4u << 16 | OpTypeArray_, t_pv3, t_pv, c_u3,
                        4u << 16 | OpTypePointer, p_in_pv3, SCInput, t_pv3,
                        4u << 16 | OpTypePointer, p_out_pv, SCOutput_, t_pv,
                        4u << 16 | OpVariable, p_in_pv3, v_in_pv, SCInput,
                        4u << 16 | OpVariable, p_out_pv, v_out_pv, SCOutput_};
        if (!put_n(&types, d, sizeof d / 4)) FAIL("out of memory");
        uint32_t bd[] = {3u << 16 | OpDecorate, t_pv, DecBlock};
        if (!put_n(&dec, bd, 3)) FAIL("out of memory");
        for (uint32_t m = 0; m < n_pvm; m++) {
            uint32_t md[] = {5u << 16 | OpMemberDecorate, t_pv, m, DecBuiltIn, pv_bi[m]};
            if (!put_n(&dec, md, 5)) FAIL("out of memory");
        }
        if (!put(&iface, v_in_pv) || !put(&iface, v_out_pv)) FAIL("out of memory");
    }
    ENSURE_IN_ARR3(1, 4); ENSURE_OUT_V(1, 4);   // Position vec4 pointers
    if (vs->has_psize || vs->clip_len || vs->cull_len) { ENSURE_IN_ARR3(1, 1); ENSURE_OUT_V(1, 1); }

    uint32_t v_in_layer = 0, v_out_layer = 0, v_in_vp = 0, v_out_vp = 0;
    if (vs->has_layer) {
        ENSURE_IN_ARR3(2, 1); ENSURE_OUT_V(2, 1);
        v_in_layer = nb++; v_out_layer = nb++;
        uint32_t vr[] = {4u << 16 | OpVariable, p_in_arr3[2][1], v_in_layer, SCInput,
                         4u << 16 | OpVariable, p_out_v[2][1], v_out_layer, SCOutput_};
        uint32_t dd[] = {4u << 16 | OpDecorate, v_in_layer, DecBuiltIn, 9, 4u << 16 | OpDecorate, v_out_layer, DecBuiltIn, 9};
        if (!put_n(&types, vr, 8) || !put_n(&dec, dd, 8) || !put(&iface, v_in_layer) || !put(&iface, v_out_layer)) FAIL("out of memory");
    }
    if (vs->has_vpindex) {
        ENSURE_IN_ARR3(2, 1); ENSURE_OUT_V(2, 1);
        v_in_vp = nb++; v_out_vp = nb++;
        uint32_t vr[] = {4u << 16 | OpVariable, p_in_arr3[2][1], v_in_vp, SCInput,
                         4u << 16 | OpVariable, p_out_v[2][1], v_out_vp, SCOutput_};
        uint32_t dd[] = {4u << 16 | OpDecorate, v_in_vp, DecBuiltIn, 10, 4u << 16 | OpDecorate, v_out_vp, DecBuiltIn, 10};
        if (!put_n(&types, vr, 8) || !put_n(&dec, dd, 8) || !put(&iface, v_in_vp) || !put(&iface, v_out_vp)) FAIL("out of memory");
    }

    // User location inputs from VS (only locations read by FS and actually written by VS)
    uint32_t read_mask = fs->in_mask | fs->pv_mask;
    uint32_t v_in[32] = {0}, v_out[32] = {0}, v_pv_out[32][3] = {{0}};
    for (uint32_t L = 0; L < 32; L++) {
        if ((read_mask & (1u << L)) && (vs->out_mask & (1u << L))) {
            uint8_t k = vs->out_kind[L], c = vs->out_comps[L];
            ENSURE_IN_ARR3(k, c);
            v_in[L] = nb++;
            uint32_t vr[] = {4u << 16 | OpVariable, p_in_arr3[k][c], v_in[L], SCInput};
            uint32_t dd[] = {4u << 16 | OpDecorate, v_in[L], DecLocation, L};
            if (!put_n(&types, vr, 4) || !put_n(&dec, dd, 4) || !put(&iface, v_in[L])) FAIL("out of memory");
        }
        if (fs->in_mask & (1u << L)) {
            uint8_t k = fs->in_kind[L], c = fs->in_comps[L];
            ENSURE_OUT_V(k, c);
            v_out[L] = nb++;
            uint32_t vr[] = {4u << 16 | OpVariable, p_out_v[k][c], v_out[L], SCOutput_};
            uint32_t dd[] = {4u << 16 | OpDecorate, v_out[L], DecLocation, L};
            if (!put_n(&types, vr, 4) || !put_n(&dec, dd, 4) || !put(&iface, v_out[L])) FAIL("out of memory");
        }
        if (fs->pv_mask & (1u << L)) {
            uint8_t k = fs->pv_kind[L], c = fs->pv_comps[L];
            ENSURE_OUT_V(k, c);
            for (int v = 0; v < 3; v++) {
                v_pv_out[L][v] = nb++;
                uint32_t vr[] = {4u << 16 | OpVariable, p_out_v[k][c], v_pv_out[L][v], SCOutput_};
                uint32_t dd[] = {4u << 16 | OpDecorate, v_pv_out[L][v], DecLocation, fs->pv_loc[L][v]};
                if (!put_n(&types, vr, 4) || !put_n(&dec, dd, 4) || !put(&iface, v_pv_out[L][v])) FAIL("out of memory");
            }
        }
    }
    uint32_t v_bary_p = 0, v_bary_np = 0;
    if (fs->bary_persp) {
        ENSURE_OUT_V(1, 3); v_bary_p = nb++;
        uint32_t vr[] = {4u << 16 | OpVariable, p_out_v[1][3], v_bary_p, SCOutput_};
        uint32_t dd[] = {4u << 16 | OpDecorate, v_bary_p, DecLocation, fs->bary_loc_p};
        if (!put_n(&types, vr, 4) || !put_n(&dec, dd, 4) || !put(&iface, v_bary_p)) FAIL("out of memory");
    }
    if (fs->bary_nopersp) {
        ENSURE_OUT_V(1, 3); v_bary_np = nb++;
        uint32_t vr[] = {4u << 16 | OpVariable, p_out_v[1][3], v_bary_np, SCOutput_};
        uint32_t dd[] = {4u << 16 | OpDecorate, v_bary_np, DecLocation, fs->bary_loc_np, 3u << 16 | OpDecorate, v_bary_np, DecNoPersp};
        if (!put_n(&types, vr, 4) || !put_n(&dec, dd, 7) || !put(&iface, v_bary_np)) FAIL("out of memory");
    }
    #undef ENSURE_IN_ARR3
    #undef ENSURE_OUT_V

    // Build function body: main()
    {
        uint32_t fh[] = {5u << 16 | OpFunction, t_void, fn_main, 0, t_fn, 2u << 16 | OpLabel_, lbl_entry};
        if (!put_n(&body, fh, 7)) FAIL("out of memory");
    }
    // Helper to synthesize default value (0,0,0,1 for float; 0 for int) if VS didn't write a location.
    #define MAKE_DEFAULT(k, c, out_id) do { \
        if ((c) == 1) { (out_id) = c_zero[k]; } \
        else { \
            uint32_t r_ = nb++; uint32_t h_[] = {(3u + (c)) << 16 | OpCompositeConstruct_, t_vec[k][c], r_}; \
            if (!put_n(&body, h_, 3)) FAIL("out of memory"); \
            for (int j_ = 0; j_ < (c); j_++) if (!put(&body, ((k) == 1 && j_ == 3) ? c_f1 : c_zero[k])) FAIL("out of memory"); \
            (out_id) = r_; \
        } \
    } while (0)

    // Pre-load all 3 vertex values for every PerVertexKHR attribute once.
    uint32_t pv_vals[32][3] = {{0}};
    for (uint32_t L = 0; L < 32; L++) if (fs->pv_mask & (1u << L)) {
        uint8_t dk = fs->pv_kind[L], dc = fs->pv_comps[L];
        for (int v = 0; v < 3; v++) {
            uint32_t val = 0;
            if (v_in[L]) {
                uint8_t sk = vs->out_kind[L], sc = vs->out_comps[L];
                uint32_t p = nb++, ld = nb++;
                uint32_t ins[] = {5u << 16 | OpAccessChain, p_in_v[sk][sc], p, v_in[L], c_i[v],
                                  4u << 16 | OpLoad, t_vec[sk][sc], ld, p};
                if (!put_n(&body, ins, 9)) FAIL("out of memory");
                val = gs_convert_val(&body, &nb, ld, sk, sc, dk, dc, t_sc, t_vec, c_zero, c_f1);
                if (!val) FAIL("out of memory");
            } else MAKE_DEFAULT(dk, dc, val);
            pv_vals[L][v] = val;
        }
    }

    // Unrolled loop over vertices v = 0, 1, 2
    for (int v = 0; v < 3; v++) {
        // Copy gl_PerVertex.Position
        {
            uint32_t pi = nb++, ld = nb++, po = nb++;
            uint32_t ins[] = {6u << 16 | OpAccessChain, p_in_v[1][4], pi, v_in_pv, c_i[v], c_i[0],
                              4u << 16 | OpLoad, t_vec[1][4], ld, pi,
                              5u << 16 | OpAccessChain, p_out_v[1][4], po, v_out_pv, c_i[0],
                              3u << 16 | OpStore_, po, ld};
            if (!put_n(&body, ins, sizeof ins / 4)) FAIL("out of memory");
        }
        if (m_psize >= 0) {
            uint32_t pi = nb++, ld = nb++, po = nb++;
            uint32_t ins[] = {6u << 16 | OpAccessChain, p_in_v[1][1], pi, v_in_pv, c_i[v], c_i[m_psize],
                              4u << 16 | OpLoad, t_sc[1], ld, pi,
                              5u << 16 | OpAccessChain, p_out_v[1][1], po, v_out_pv, c_i[m_psize],
                              3u << 16 | OpStore_, po, ld};
            if (!put_n(&body, ins, sizeof ins / 4)) FAIL("out of memory");
        }
        if (m_clip >= 0) for (uint32_t ci = 0; ci < vs->clip_len; ci++) {
            uint32_t pi = nb++, ld = nb++, po = nb++;
            uint32_t ins[] = {7u << 16 | OpAccessChain, p_in_v[1][1], pi, v_in_pv, c_i[v], c_i[m_clip], c_i[ci],
                              4u << 16 | OpLoad, t_sc[1], ld, pi,
                              6u << 16 | OpAccessChain, p_out_v[1][1], po, v_out_pv, c_i[m_clip], c_i[ci],
                              3u << 16 | OpStore_, po, ld};
            if (!put_n(&body, ins, sizeof ins / 4)) FAIL("out of memory");
        }
        if (m_cull >= 0) for (uint32_t ci = 0; ci < vs->cull_len; ci++) {
            uint32_t pi = nb++, ld = nb++, po = nb++;
            uint32_t ins[] = {7u << 16 | OpAccessChain, p_in_v[1][1], pi, v_in_pv, c_i[v], c_i[m_cull], c_i[ci],
                              4u << 16 | OpLoad, t_sc[1], ld, pi,
                              6u << 16 | OpAccessChain, p_out_v[1][1], po, v_out_pv, c_i[m_cull], c_i[ci],
                              3u << 16 | OpStore_, po, ld};
            if (!put_n(&body, ins, sizeof ins / 4)) FAIL("out of memory");
        }
        if (v_in_layer) {
            uint32_t pi = nb++, ld = nb++;
            uint32_t ins[] = {5u << 16 | OpAccessChain, p_in_v[2][1], pi, v_in_layer, c_i[v],
                              4u << 16 | OpLoad, t_sc[2], ld, pi, 3u << 16 | OpStore_, v_out_layer, ld};
            if (!put_n(&body, ins, sizeof ins / 4)) FAIL("out of memory");
        }
        if (v_in_vp) {
            uint32_t pi = nb++, ld = nb++;
            uint32_t ins[] = {5u << 16 | OpAccessChain, p_in_v[2][1], pi, v_in_vp, c_i[v],
                              4u << 16 | OpLoad, t_sc[2], ld, pi, 3u << 16 | OpStore_, v_out_vp, ld};
            if (!put_n(&body, ins, sizeof ins / 4)) FAIL("out of memory");
        }
        // Copy ordinary FS inputs
        for (uint32_t L = 0; L < 32; L++) if (fs->in_mask & (1u << L)) {
            uint8_t dk = fs->in_kind[L], dc = fs->in_comps[L];
            uint32_t val = 0;
            if (v_in[L]) {
                uint8_t sk = vs->out_kind[L], sc = vs->out_comps[L];
                uint32_t pi = nb++, ld = nb++;
                uint32_t ins[] = {5u << 16 | OpAccessChain, p_in_v[sk][sc], pi, v_in[L], c_i[v],
                                  4u << 16 | OpLoad, t_vec[sk][sc], ld, pi};
                if (!put_n(&body, ins, 9)) FAIL("out of memory");
                val = gs_convert_val(&body, &nb, ld, sk, sc, dk, dc, t_sc, t_vec, c_zero, c_f1);
                if (!val) FAIL("out of memory");
            } else MAKE_DEFAULT(dk, dc, val);
            uint32_t st[] = {3u << 16 | OpStore_, v_out[L], val};
            if (!put_n(&body, st, 3)) FAIL("out of memory");
        }
        // Emit all 3 vertex copies for every PerVertexKHR attribute (identical across all 3 vertices, provoking-vertex independent)
        for (uint32_t L = 0; L < 32; L++) if (fs->pv_mask & (1u << L)) {
            for (int k = 0; k < 3; k++) {
                uint32_t st[] = {3u << 16 | OpStore_, v_pv_out[L][k], pv_vals[L][k]};
                if (!put_n(&body, st, 3)) FAIL("out of memory");
            }
        }
        // Emit barycentric basis vector for vertex v
        if (v_bary_p)  { uint32_t st[] = {3u << 16 | OpStore_, v_bary_p,  c_bary[v]}; if (!put_n(&body, st, 3)) FAIL("out of memory"); }
        if (v_bary_np) { uint32_t st[] = {3u << 16 | OpStore_, v_bary_np, c_bary[v]}; if (!put_n(&body, st, 3)) FAIL("out of memory"); }
        if (!put(&body, 1u << 16 | OpEmitVertex_)) FAIL("out of memory");
    }
    #undef MAKE_DEFAULT
    {
        uint32_t ft[] = {1u << 16 | OpEndPrimitive_, 1u << 16 | OpReturn_, 1u << 16 | OpFunctionEnd_};
        if (!put_n(&body, ft, 3)) FAIL("out of memory");
    }

    // Assemble final SPIR-V 1.3 module
    {
        uint32_t hdr[5] = {0x07230203u, 0x00010300u, 0, nb, 0};
        if (!put_n(&o, hdr, 5)) FAIL("out of memory");
        uint32_t caps[] = {2u << 16 | OpCapability_, CapShader, 2u << 16 | OpCapability_, CapGeometry};
        if (!put_n(&o, caps, 4)) FAIL("out of memory");
        if (vs->clip_len)   { uint32_t c[] = {2u << 16 | OpCapability_, CapClip};    if (!put_n(&o, c, 2)) FAIL("out of memory"); }
        if (vs->cull_len)   { uint32_t c[] = {2u << 16 | OpCapability_, CapCull};    if (!put_n(&o, c, 2)) FAIL("out of memory"); }
        if (vs->has_vpindex){ uint32_t c[] = {2u << 16 | OpCapability_, CapMultiVP}; if (!put_n(&o, c, 2)) FAIL("out of memory"); }
        uint32_t mm[] = {3u << 16 | OpMemoryModel_, 0, 1};   // Logical, GLSL450
        if (!put_n(&o, mm, 3)) FAIL("out of memory");
        // OpEntryPoint Geometry %main "main" <iface...> ("main\0" = 2 words: 0x6e69616d, 0x00000000)
        uint32_t ep_hdr[] = {(uint32_t)(5 + iface.n) << 16 | OpEntryPoint, EMGeometry, fn_main, 0x6e69616du, 0u};
        if (!put_n(&o, ep_hdr, 5) || !put_n(&o, iface.w, iface.n)) FAIL("out of memory");
        uint32_t em[] = {3u << 16 | OpExecutionMode_, fn_main, ModeTriangles,
                         4u << 16 | OpExecutionMode_, fn_main, ModeInvocations, 1,
                         3u << 16 | OpExecutionMode_, fn_main, ModeOutTriStrip,
                         4u << 16 | OpExecutionMode_, fn_main, ModeOutputVertices, 3};
        if (!put_n(&o, em, sizeof em / 4)) FAIL("out of memory");
        if (!put_n(&o, dec.w, dec.n) || !put_n(&o, types.w, types.n) || !put_n(&o, body.w, body.n)) FAIL("out of memory");
    }
    free(dec.w); free(types.w); free(body.w); free(iface.w);
    *out_nw = o.n;
    return o.w;
fail:
    free(dec.w); free(types.w); free(body.w); free(iface.w); free(o.w);
    return NULL;
#undef FAIL
}

// NVN's indexed texture handles can differ across lanes. Mark the resource operands, including an OpImage or a sampled image
// made from them, so the Vulkan compiler keeps that distinction. Constant and provably uniform indices need no decoration.
uint32_t *vka_spv_sampled_nonuniform(const uint32_t *w, size_t nw, uint64_t binding_bits, size_t *out_nw) {
    enum { OpExtension = 10, OpCapability = 17, CapShaderNonUniform = 5301, CapSampledNonUniform = 5307, DecNonUniform = 5300 };
    enum { Set0 = 1, Binding = 2, Constant = 4, Array = 8, Varying = 16, Decorated = 32, UniformPtr = 64, UniformValue = 128, UniformBlock = 256 };
    enum { SCUniform = 2, SCPushConstant = 9, DecBlock = 2, OpCompositeExtract = 81,
           OpIAdd = 128, OpISub = 130, OpIMul = 132, OpShiftRightLogical = 194, OpBitwiseAnd = 199 };
    *out_nw = 0;
    if (!binding_bits || nw < 5 || w[0] != 0x07230203 || w[3] > nw * 4) return NULL;
    uint32_t bound = w[3];
    uint16_t *ids = calloc(bound, sizeof *ids);
    if (!ids) return NULL;
    vec_t out = {0};
    size_t after_caps = 5, first_annotation = nw;
    int shader_cap = 0, sampled_cap = 0, extension = 0, changed = 0;
    const char ext[] = "SPV_EXT_descriptor_indexing";
    for (size_t i = 5; i < nw;) {
        unsigned op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || len > nw - i) goto done;
        const uint32_t *x = w + i;
        if (op == OpCapability && len == 2) {
            after_caps = i + len;
            shader_cap |= x[1] == CapShaderNonUniform;
            sampled_cap |= x[1] == CapSampledNonUniform;
        } else if (op == OpExtension && (len - 1) * 4 >= sizeof ext && !memcmp(x + 1, ext, sizeof ext)) {
            extension = 1;
        } else if (op == OpDecorate || op == OpMemberDecorate) {
            if (first_annotation == nw) first_annotation = i;
            if (op == OpDecorate && len >= 3 && x[1] < bound) {
                if (x[2] == DecNonUniform) ids[x[1]] |= Decorated;
                if (x[2] == DecBlock) ids[x[1]] |= UniformBlock;
                if (len == 4 && x[2] == DecDescriptorSet && x[3] == 0) ids[x[1]] |= Set0;
                if (len == 4 && x[2] == DecBinding && x[3] < 64 && (binding_bits >> x[3] & 1)) ids[x[1]] |= Binding;
            }
        } else if ((op == OpConstant || op == OpConstantNull || op == OpSpecConstant) && len >= 3 && x[2] < bound) {
            ids[x[2]] |= Constant;
        } else if (op == OpTypePointer && len == 4 && x[1] < bound && x[3] < bound) {
            // Uniform with BufferBlock is legacy storage-buffer syntax and can be written.
            if (x[2] == SCUniform && (ids[x[3]] & UniformBlock)) ids[x[1]] |= UniformPtr;
        } else if (op == OpVariable && len >= 4 && x[2] < bound) {
            if (x[3] == SCPushConstant || (x[3] == SCUniform && x[1] < bound && (ids[x[1]] & UniformPtr))) ids[x[2]] |= UniformPtr;
            if (x[3] == 0 && (ids[x[2]] & (Set0 | Binding)) == (Set0 | Binding)) ids[x[2]] |= Array;
        } else if (len >= 4 && x[2] < bound && x[3] < bound) {
            if (op == OpAccessChain || op == OpInBoundsAccessChain) {
                if (len == 5 && (ids[x[3]] & Array) && x[4] < bound && !(ids[x[4]] & (Constant | UniformValue)))
                    ids[x[2]] |= Varying;
                if (ids[x[3]] & UniformPtr) {
                    unsigned index = 4;
                    while (index < len && x[index] < bound && (ids[x[index]] & (Constant | UniformValue))) index++;
                    if (index == len) ids[x[2]] |= UniformPtr;
                }
            } else if ((op == OpLoad || op == OpImage || op == OpCopyObject || op == OpSampledImage) &&
                     ((ids[x[3]] & Varying) || (op == OpSampledImage && len == 5 && x[4] < bound && (ids[x[4]] & Varying)))) ids[x[2]] |= Varying;
            if (op == OpLoad && (ids[x[3]] & UniformPtr)) ids[x[2]] |= UniformValue;
            if (op == OpCopyObject) ids[x[2]] |= ids[x[3]] & (Constant | UniformPtr | UniformValue);
            if ((op == OpBitcast || op == OpCompositeExtract) && (ids[x[3]] & (Constant | UniformValue))) ids[x[2]] |= UniformValue;
            if (len == 5 && (op == OpIAdd || op == OpISub || op == OpIMul ||
                             (op >= OpShiftRightLogical && op <= OpBitwiseAnd)) &&
                x[4] < bound && (ids[x[3]] & (Constant | UniformValue)) && (ids[x[4]] & (Constant | UniformValue)))
                ids[x[2]] |= UniformValue;
            if ((ids[x[2]] & (Varying | Decorated)) == Varying) changed = 1;
        }
        i += len;
    }
    if (!changed || first_annotation == nw || !put_n(&out, w, after_caps)) goto done;
    if (!shader_cap && (!put(&out, 2u << 16 | OpCapability) || !put(&out, CapShaderNonUniform))) goto done;
    if (!sampled_cap && (!put(&out, 2u << 16 | OpCapability) || !put(&out, CapSampledNonUniform))) goto done;
    if (!extension && w[1] < 0x00010500) {
        uint32_t x[1 + (sizeof ext + 3) / 4] = {0};
        x[0] = (uint32_t)(sizeof x / 4) << 16 | OpExtension;
        memcpy(x + 1, ext, sizeof ext);
        if (!put_n(&out, x, sizeof x / 4)) goto done;
    }
    if (!put_n(&out, w + after_caps, first_annotation - after_caps)) goto done;
    for (uint32_t id = 1; id < bound; ++id) if ((ids[id] & (Varying | Decorated)) == Varying) {
        uint32_t x[] = {3u << 16 | OpDecorate, id, DecNonUniform};
        if (!put_n(&out, x, 3)) goto done;
    }
    if (!put_n(&out, w + first_annotation, nw - first_annotation)) goto done;
    *out_nw = out.n;
done:
    free(ids);
    if (!*out_nw) { free(out.w); return NULL; }
    return out.w;
}

// 355. vka_spv_fs_warp: two things a pixel shader built for a 32-lane warp does that cost a wide host subgroup dearly and change nothing in its result.
// 1. SHFL.BFLY (a quad's derivatives, 12 a pixel in Resident Evil 4's materials): the translator's helper reads lane (L & ~31) | ((L & 31) ^ I) with the generic shuffle, which Mesa's
//    ir3 lowers to a loop of up to 32 passes. That lane is L ^ I wherever I < 32, and for a larger I the helper takes the lane's own value, so the read is an OpGroupNonUniformShuffleXor
//    by I & 31, one native shuffle (Swap2-Native 8667b5a08 does it in the translator; done here, a library already built has it).
// 2. A shader whose only effect is to store a constant at an address made from one flat input V (Resident Evil 4's occlusion boxes: "object V is visible") elects one lane per V with a
//    loop of shuffles and ballots, so that the word is stored once. Every lane stores the same constant at the same address, so the election is dropped and each lane stores.
//    Taken only when that is proven: one fragment entry point, no output variable, no discard, atomic, image access, barrier or other store; the address a straight-line function of V,
//    constants and uniform data; V used elsewhere only to be passed on, shuffled, or compared (equal / not equal) with a shuffled V; nothing else that differs between lanes but
//    the subgroup built-ins and HelperInvocation. What decides the store is then only which lanes share a subgroup, which the API leaves open: a lane alone in its own always stores.
// *xors / *once: the shuffles rewritten, and 1 when the election went. NULL with err empty: nothing to do. Idempotent
enum { FW_Or = 197, FW_Xor = 198, FW_And = 199, FW_Shuffle = 345, FW_ShuffleXor = 346, FW_LaneId = 41, FW_Param = 55 };
typedef struct { const uint32_t *w; size_t nw; uint32_t bound, *def, *bi; } fw_t;   // def[id]: the word its instruction starts at; bi[id]: its BuiltIn + 1
static uint32_t fw_op(const fw_t *t, uint32_t id) { return id && id < t->bound && t->def[id] ? t->w[t->def[id]] & 0xffff : 0; }
static uint32_t fw_arg(const fw_t *t, uint32_t id, uint32_t k) { uint32_t d = t->def[id]; return (t->w[d] >> 16) > k ? t->w[d + k] : 0; }
static uint32_t fw_bits(const fw_t *t, uint32_t id) { for (int n = 0; n < 16 && fw_op(t, id) == OpBitcast; n++) id = fw_arg(t, id, 3); return id; }
static uint32_t fw_base(const fw_t *t, uint32_t p) { for (int n = 0; n < 16 && (fw_op(t, p) == OpAccessChain || fw_op(t, p) == OpInBoundsAccessChain); n++) p = fw_arg(t, p, 3); return p; }
static int fw_const(const fw_t *t, uint32_t id, uint32_t *v) { id = fw_bits(t, id); if (fw_op(t, id) != OpConstant || t->w[t->def[id]] >> 16 != 4) return 0; *v = fw_arg(t, id, 3); return 1; }
static uint32_t fw_lane_and(const fw_t *t, uint32_t id, uint32_t m1, uint32_t m2) {   // the constant's id when id is (this lane's number & m1 or m2), else 0
    id = fw_bits(t, id); if (fw_op(t, id) != FW_And) return 0;
    for (int s = 0; s < 2; s++) {
        uint32_t a = fw_bits(t, fw_arg(t, id, 3 + s)), c = fw_arg(t, id, 4 - s), v, p;
        if (fw_op(t, a) != OpLoad || !fw_const(t, c, &v) || (v != m1 && v != m2)) continue;
        p = fw_arg(t, a, 3); if (p < t->bound && t->bi[p] == FW_LaneId + 1) return c;
    }
    return 0;
}
static int fw_bfly(const fw_t *t, size_t i, uint32_t *idx, uint32_t *c31) {
    uint32_t o = fw_bits(t, t->w[i + 5]); if (fw_op(t, o) != FW_Or) return 0;
    for (int s = 0; s < 2; s++) {
        uint32_t x = fw_bits(t, fw_arg(t, o, 4 - s)); if (!fw_lane_and(t, fw_arg(t, o, 3 + s), 96, ~31u) || fw_op(t, x) != FW_Xor) continue;
        for (int k = 0; k < 2; k++) if ((*c31 = fw_lane_and(t, fw_arg(t, x, 3 + k), 31, 31))) { *idx = fw_arg(t, x, 4 - k); return 1; }
    }
    return 0;
}
static int fw_group(uint32_t op) { return op >= 333 && op <= 366; }
static int fw_pure(uint32_t op) { return op == OpBitcast || op == 81 || op == OpIAdd || op == 130 || op == 132 || (op >= 194 && op <= 200); }   // the address's integer arithmetic
enum { FW_V = 1, FW_U = 2, FW_S = 4 };   // what an id carries: V itself; anything else the address is made from; (S) its instruction is part of the address
static uint32_t fw_m(const fw_t *t, const uint8_t *mark, uint32_t id) { return id < t->bound ? mark[id] & 3u : 0; }
// The constant store's election: 1 when it can go (mark: FW_S on the instructions to keep, *store its word), 0 when not
static int fw_once(const fw_t *t, uint8_t *mark, uint32_t *flat, size_t *store, uint32_t *entry) {
#define M(id) fw_m(t, mark, id)
    const uint32_t *w = t->w; uint32_t eps = 0, ep = 0, fn = 0, groups = 0, vin = 0; size_t st = 0, first = 0; uint32_t stack[256], sp = 0;
    for (size_t i = 5; i < t->nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, n = w[i] >> 16;
        if (op == OpEntryPoint) { eps++; ep = n > 2 ? w[i + 2] : 0; if (w[i + 1] != 4) return 0; }
        else if (op == OpDecorate && n >= 3 && w[i + 2] == DecFlat && w[i + 1] < t->bound) flat[w[i + 1]] = 1;
        else if (op == OpVariable && n >= 4 && w[i + 3] == 3) return 0;   // an output
        else if (op == OpFunction) { fn = w[i + 2]; if (!first) first = i; }
        if (!first) continue;
        if (fw_group(op)) groups++;
        if (op == OpKill || op == OpTerminateInvocation || op == OpSwitch || op == OpCopyMemory || op == OpCopyMemorySized || op == 224 || op == 225 || (op >= 227 && op <= 242)
            || (op >= 86 && op <= 107) || (op >= 259 && op <= 332) || op > 366) return 0;   // discards, barriers, atomics, images, older group operations, anything of an extension
        if (op == OpStore) {
            uint32_t b = fw_base(t, w[i + 1]), vo = fw_op(t, b);
            if (vo == FW_Param) { uint32_t ty = fw_arg(t, b, 1); if (fw_op(t, ty) != OpTypePointer || fw_arg(t, ty, 2) != 7) return 0; continue; }   // a Function pointer handed in
            if (vo != OpVariable) return 0;
            if (fw_arg(t, b, 3) == 7) continue;
            uint32_t co = fw_op(t, w[i + 2]); if (st || n != 3 || fn != ep || (co != OpConstant && co != 46)) return 0;
            st = i;
        }
    }
    if (eps != 1 || !groups || !st) return 0;
    stack[sp++] = w[st + 1];   // the address, back from the pointer
    while (sp) {
        uint32_t id = stack[--sp], op = fw_op(t, id); size_t d = id < t->bound ? t->def[id] : 0;
        if (!d) return 0;
        if (d < first || (mark[id] & FW_S)) continue;   // a constant, a type, a module variable
        uint32_t n = w[d] >> 16, to = n;
        if (op == OpLoad) { if (n != 4) return 0; } else if (op == 81) to = 4; else if (op != OpAccessChain && op != OpInBoundsAccessChain && !fw_pure(op)) return 0;
        mark[id] |= FW_S;
        for (uint32_t k = 3; k < to; k++) { if (sp == 256) return 0; stack[sp++] = w[d + k]; }
    }
    // What carries V and the uniform data, to a fixed point (calls: an argument into the parameter, a returned value into the result)
    for (int more = 1, turn = 0; more; turn++) {
        if (turn > 64) return 0;
        more = 0; fn = 0;
        for (size_t i = first; i < t->nw; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff, n = w[i] >> 16, m = 0, to = 0;
            if (op == OpFunction) { fn = w[i + 2]; continue; }
            if (op == OpStore) { if (i == st) continue; m = M(w[i + 2]); to = fw_base(t, w[i + 1]); }
            else if (op == OpReturnValue) { m = M(w[i + 1]); to = fn; }
            else if (op == OpLoad) {
                uint32_t b = fw_base(t, w[i + 3]); to = w[i + 2];
                if (fw_op(t, b) == OpVariable) {
                    uint32_t sc = fw_arg(t, b, 3), bi = t->bi[b];
                    if (sc == SCInput && !bi) { if (!flat[b] || (vin && vin != to)) return 0; vin = to; m = FW_V; }
                    else if (sc == SCInput) { if ((mark[to] & FW_S) || (bi != 24 && bi != 37 && bi != FW_LaneId + 1 && !(bi >= 4417 && bi <= 4421))) return 0; }   // HelperInvocation, SubgroupSize, the lane, the masks
                    else if (sc == 7) m = M(b);
                    else { if (!(mark[to] & FW_S)) return 0; m = FW_U; }
                } else m = M(b);
            } else if (op == OpFunctionCall) {
                uint32_t k = 4; to = w[i + 2]; m = M(w[i + 3]);
                for (size_t j = t->def[w[i + 3]]; j && j < t->nw && k < n; j += w[j] >> 16) if ((w[j] & 0xffff) == FW_Param) { uint32_t a = M(w[i + k]), q = w[j + 2]; k++; if (a & ~(uint32_t)mark[q]) { mark[q] |= a; more = 1; } }
            } else if (!no_result(op) && n >= 3 && op != OpVariable && op != FW_Param) {
                to = w[i + 2];
                if (mark[to] & FW_S) m = op == OpBitcast ? M(w[i + 3]) : FW_U;
                else if (op == OpBitcast || op == 83) m = M(w[i + 3]);
                else if (op == 169) m = M(w[i + 4]) | M(w[i + 5]);
                else if (op == OpPhi) for (uint32_t k = 3; k + 1 < n; k += 2) m |= M(w[i + k]);
                else if (op == FW_Shuffle || op == FW_ShuffleXor) m = M(w[i + 4]);
            }
            if (to && to < t->bound && (m & ~(uint32_t)mark[to])) { mark[to] |= m; more = 1; }
        }
    }
    if (!vin || !(mark[vin] & FW_S)) return 0;
    // Nothing outside the address reads the uniform data or works on V, but to pass it on, shuffle it or compare it with itself
    for (size_t i = first; i < t->nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, n = w[i] >> 16;
        if (i == st || op == OpFunction || op == OpVariable || op == OpLabel || op == FW_Param || op == OpBranch || op == OpSelectionMerge || op == OpLoopMerge || op == OpReturn || op == OpFunctionEnd) continue;
        if (!no_result(op) && n >= 3 && (mark[w[i + 2]] & FW_S)) continue;
        if (op == OpStore) { uint32_t a = M(w[i + 2]), b = M(fw_base(t, w[i + 1])); if ((a | b) & FW_U || a != b) return 0; continue; }
        if (op == OpFunctionCall) {
            uint32_t k = 4;
            for (size_t j = t->def[w[i + 3]]; j && j < t->nw && k < n; j += w[j] >> 16) if ((w[j] & 0xffff) == FW_Param) { uint32_t a = M(w[i + k]); k++; if (a & FW_U || a != M(w[j + 2])) return 0; }
            continue;
        }
        if (op == OpReturnValue) { uint32_t a = M(w[i + 1]); if (a & FW_U) return 0; continue; }
        if (op == OpLoad) { if (M(w[i + 2]) & FW_U) return 0; continue; }
        uint32_t any = 0, all = FW_V, a = no_result(op) ? 1 : 3, e = op == OpBranchConditional ? 2 : op == 81 ? 4 : n, step = op == OpPhi ? 2 : 1;
        if (op == 169) { if (M(w[i + 3])) return 0; a = 4; }
        if (op == FW_Shuffle || op == FW_ShuffleXor) { if (M(w[i + 5])) return 0; a = 4; e = 5; }
        for (uint32_t k = a; k < e; k += step) { any |= M(w[i + k]); all &= M(w[i + k]); }
        if (!any) continue;
        int pass = op == OpBitcast || op == 83 || op == 169 || op == OpPhi || op == FW_Shuffle || op == FW_ShuffleXor || op == 170 || op == 171;
        if (any != FW_V || all != FW_V || !pass) return 0;
    }
#undef M
    *store = st; *entry = ep; return 1;
}
static int fw_index(fw_t *t, uint32_t *groups, char *err, size_t errn) {   // def and bi of a whole module, its group operations counted; 0 with the reason in err
    const uint32_t *w = t->w; int in_fn = 0;
    if (t->nw < 5 || w[0] != 0x07230203) { snprintf(err, errn, "not SPIR-V"); return 0; }
    t->bound = w[3]; if (!t->bound || t->bound > 0x400000) { snprintf(err, errn, "invalid ID bound %u", w[3]); return 0; }
    if (!(t->def = calloc(t->bound, 4)) || !(t->bi = calloc(t->bound, 4))) { snprintf(err, errn, "out of memory"); return 0; }
    for (size_t i = 5; i < t->nw;) {
        uint32_t op = w[i] & 0xffff, n = w[i] >> 16, id = 0; if (!n || n > t->nw - i) { snprintf(err, errn, "bad instruction at word %zu", i); return 0; }
        if (op == OpFunction) in_fn = 1;
        if (op == OpLabel || (op >= OpTypeVoid && op <= 38)) id = n > 1 ? w[i + 1] : 0;
        else if ((in_fn && !no_result(op)) || (op >= OpConstantTrue && op <= OpSpecConstantOp) || op == OpVariable || op == OpUndef) id = n > 2 ? w[i + 2] : 0;
        if (id) { if (id >= t->bound) { snprintf(err, errn, "ID %u past the bound", id); return 0; } t->def[id] = (uint32_t)i; }
        if (op == OpDecorate && n >= 4 && w[i + 2] == 11 && w[i + 1] < t->bound) t->bi[w[i + 1]] = w[i + 3] + 1;
        if (groups) *groups += fw_group(op);
        i += n;
    }
    return 1;
}
uint32_t *vka_spv_fs_warp(const uint32_t *w, size_t nw, size_t *out_nw, int *xors, int *once, char *err, size_t errn) {
#undef FAIL
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    fw_t t = {w, nw, 0, NULL, NULL}; vec_t o = {0}; uint8_t *mark = NULL; uint32_t *flat = NULL; size_t st = 0; uint32_t ep = 0, nshuf = 0, nb = 0;
    *out_nw = 0; *xors = *once = 0; if (errn) err[0] = 0;
    if (!fw_index(&t, &nshuf, err, errn)) goto fail;
    if (!nshuf) goto fail;   // (no group operation: nothing to do)
    if (!(mark = calloc(t.bound, 1)) || !(flat = calloc(t.bound, 4))) FAIL("out of memory");
    nb = t.bound;
    if (!put_n(&o, w, 5)) FAIL("out of memory");
    if (fw_once(&t, mark, flat, &st, &ep)) {
        size_t first = 0; int cur = 0; uint32_t lbl = 0;
        for (size_t i = 5; i < nw && !first; i += w[i] >> 16) if ((w[i] & 0xffff) == OpFunction) first = i;
        for (size_t i = 5; i < nw; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff, n = w[i] >> 16; int keep;
            if (i < first) {   // names and decorations of what goes, go
                uint32_t x = (op == OpName || op == OpDecorate || op == OpDecorateId || op == OpDecorateString) && n > 1 && w[i + 1] < t.bound ? w[i + 1] : 0;
                keep = !x || t.def[x] < first || x == ep || (mark[x] & FW_S);
            } else {
                if (op == OpFunction) { cur = w[i + 2] == ep; lbl = 0; }
                keep = cur && (op == OpFunction || op == OpFunctionEnd || i == st || (op == OpLabel && !lbl++) || (!no_result(op) && n >= 3 && op != OpVariable && (mark[w[i + 2]] & FW_S)));
                if (cur && op == OpFunctionEnd && !put(&o, 1u << 16 | OpReturn)) FAIL("out of memory");
            }
            if (keep && !put_n(&o, w + i, n)) FAIL("out of memory");
        }
        *once = 1;
    } else {
        for (size_t i = 5; i < nw; i += w[i] >> 16) {
            uint32_t op = w[i] & 0xffff, n = w[i] >> 16, idx, c31;
            if (op == FW_Shuffle && n == 6 && fw_bfly(&t, i, &idx, &c31)) {
                uint32_t ty = fw_arg(&t, w[i + 5], 1);   // (the source lane's own type: an unsigned 32-bit int, as the instruction takes)
                uint32_t a[] = {5u << 16 | FW_And, ty, nb, idx, c31}, s[] = {6u << 16 | FW_ShuffleXor, w[i + 1], w[i + 2], w[i + 3], w[i + 4], nb};
                if (!put_n(&o, a, 5) || !put_n(&o, s, 6)) FAIL("out of memory");
                nb++; ++*xors;
            } else if (!put_n(&o, w + i, n)) FAIL("out of memory");
        }
        if (!*xors) goto fail;
        o.w[3] = nb;
    }
    *out_nw = o.n; free(t.def); free(t.bi); free(mark); free(flat); return o.w;
fail:
    free(t.def); free(t.bi); free(mark); free(flat); free(o.w); return NULL;
#undef FAIL
}

// 355. vka_spv_shfl_up: SHFL.UP reads lane L - I. The translator of 354v2 to 355 gives its helper a ShuffleXor by I & 31 (the change meant for SHFL.BFLY), which reads lane L ^ I: the
// value of another lane. A helper that has the difference (L & 31) - I and a ShuffleXor by I & 31 of the same I gets the generic shuffle of lane L - I back; the lanes whose
// difference leaves the 32-lane segment keep their own value, as the helper does. Every stage. NULL with err empty: no such helper. Idempotent
uint32_t *vka_spv_shfl_up(const uint32_t *w, size_t nw, size_t *out_nw, int *sites, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    fw_t t = {w, nw, 0, NULL, NULL}; vec_t o = {0}; uint32_t nb = 0, any = 0;
    *out_nw = 0; *sites = 0; if (errn) err[0] = 0;
    for (size_t i = 5; i < nw && (w[i] >> 16) && (w[i] >> 16) <= nw - i; i += w[i] >> 16) any |= (w[i] & 0xffff) == FW_ShuffleXor;
    if (!any) return NULL;
    if (!fw_index(&t, NULL, err, errn)) goto fail;
    nb = t.bound; if (!put_n(&o, w, 5)) FAIL("out of memory");
    size_t fn = 0;
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, n = w[i] >> 16, lane = 0, idx = 0, m, v;
        if (op == OpFunction) fn = i;
        if (op == FW_ShuffleXor && n == 6 && fn && fw_op(&t, m = fw_bits(&t, w[i + 5])) == FW_And) {
            for (int s = 0; s < 2; s++) if (fw_const(&t, fw_arg(&t, m, 4 - s), &v) && v == 31) idx = fw_bits(&t, fw_arg(&t, m, 3 + s));
            for (size_t j = fn; idx && j < i && !lane; j += w[j] >> 16) {
                if ((w[j] & 0xffff) != 130 || fw_bits(&t, w[j + 4]) != idx || !fw_lane_and(&t, w[j + 3], 31, 31)) continue;
                uint32_t a = fw_bits(&t, w[j + 3]);
                for (int s = 0; s < 2; s++) { uint32_t l = fw_bits(&t, fw_arg(&t, a, 3 + s)); if (fw_op(&t, l) == OpLoad && t.bi[fw_arg(&t, l, 3)] == FW_LaneId + 1) lane = l; }
            }
        }
        if (lane) {
            uint32_t a[] = {5u << 16 | 130, fw_arg(&t, lane, 1), nb, lane, idx}, s[] = {6u << 16 | FW_Shuffle, w[i + 1], w[i + 2], w[i + 3], w[i + 4], nb};
            if (!put_n(&o, a, 5) || !put_n(&o, s, 6)) FAIL("out of memory");
            nb++; ++*sites;
        } else if (!put_n(&o, w + i, n)) FAIL("out of memory");
    }
    if (!*sites) goto fail;
    o.w[3] = nb; *out_nw = o.n; free(t.def); free(t.bi); return o.w;
fail:
    free(t.def); free(t.bi); free(o.w); return NULL;
#undef FAIL
}

// 355. vka_spv_gmem_group: raw global memory reads at one pointer share one pool table lookup. Each read calls the library's raw load helper, which tests the entry kept last and, when it
// does not hold the address, looks it up by the hint or a 13-step search. Resident Evil 4's materials make 30 to 95 such calls in a row for the constants of one instance, all at
// P + ((B + c) & ~3) with P a pointer from a buffer, B an offset from a uniform block and c a constant: vk_android_spv.py groups base + constant only, so each kept a call, and Mesa's
// ir3 inlines every one with its search loops (24b12909d4b48d5e: 9,389 instructions, 76 loops).
// The first read of a group calls the helper as before. When the entry it kept holds the whole group (its first and last word, and B + the largest c does not wrap), every word
// is read there at once, through that entry's delta; otherwise one loop calls the helper for each, at the address the shader computed. So every read gives what its call gave.
// A group: three to twelve calls in one block (more at once would keep so many words live that Turnip runs half the waves: 24 registers to 42 at 30 reads), with no store but to Function or Private variables, no atomic, barrier, image write or other call between its first and its last.
// Only helpers that read one word; anything else is left alone. *reads: the calls replaced, *groups. NULL with err empty: nothing to do. Idempotent
enum { GG_Select = 169, GG_ULess = 176, GG_ULessEq = 178, GG_LogOr = 166, GG_LogAnd = 167, GG_IEq = 170, GG_Shl = 196, GG_Construct = 80, GG_Extract = 81, GG_ISub = 130, GG_U2Ptr = 117,
       GG_ConvertUToPtr = 120, GG_MIN = 3, GG_MAX = 12, GG_SPAN = 1 << 16 };
typedef struct { uint32_t fn, v4, u32, b1, v2, u64, ptr, word, idx, var[6]; } gg_help;   // the helper, its types and its kept entry: start, end, delta (low and high words); word, idx: the access chain to a struct's word, when it has one
typedef struct { size_t at; uint32_t blk, p, h, b, c; int g; } gg_call;   // at: the call's word; address p:h + zero-extended (b + c)
typedef struct { uint32_t n, cmin, cmax, ids, more; int first; } gg_grp;   // more: another group at the same pointer comes right before it, so the kept entry is the one it needs
static int gg_same(const fw_t *t, uint32_t a, uint32_t b, int depth) {   // the same value: the same id, constant, or integer operation on the same values
    a = fw_bits(t, a); b = fw_bits(t, b); if (a == b) return 1;
    uint32_t op = fw_op(t, a), x, y; if (!op || op != fw_op(t, b) || depth > 12) return 0;
    if (op == OpConstant) return fw_const(t, a, &x) && fw_const(t, b, &y) && x == y;
    if (!fw_pure(op) || op == GG_Extract) return 0;
    uint32_t n = t->w[t->def[a]] >> 16; if (n != t->w[t->def[b]] >> 16) return 0;
    for (uint32_t k = 3; k < n; k++) if (!gg_same(t, fw_arg(t, a, k), fw_arg(t, b, k), depth + 1)) return 0;
    return 1;
}
static int gg_align4(const fw_t *t, uint32_t id) {   // a multiple of 4, whatever its inputs
    uint32_t op = fw_op(t, id = fw_bits(t, id)), v;
    if (op == OpConstant) return fw_const(t, id, &v) && !(v & 3);
    if (op == GG_Shl) return fw_const(t, fw_arg(t, id, 4), &v) && v >= 2 && v < 32;
    if (op == FW_And) return (fw_const(t, fw_arg(t, id, 3), &v) && !(v & 3)) || (fw_const(t, fw_arg(t, id, 4), &v) && !(v & 3));
    return 0;
}
static void gg_offset(const fw_t *t, uint32_t id, uint32_t *b, uint32_t *c) {   // id = *b + *c (*b 0: a constant)
    uint32_t op, v; *c = 0;
    for (int n = 0; n < 16; n++) {
        op = fw_op(t, id = fw_bits(t, id));
        if (fw_const(t, id, &v)) { *b = 0; *c += v; return; }
        if (op == OpIAdd) {
            int s = fw_const(t, fw_arg(t, id, 4), &v) ? 3 : fw_const(t, fw_arg(t, id, 3), &v) ? 4 : 0; if (!s) break;
            *c += v; id = fw_arg(t, id, s); continue;
        }
        if (op == FW_And) {   // (x + k) & ~3 is x + (k & ~3) when x is a multiple of 4
            int s = fw_const(t, fw_arg(t, id, 4), &v) ? 3 : fw_const(t, fw_arg(t, id, 3), &v) ? 4 : 0; uint32_t ib, ic;
            if (!s || v != ~3u) break;
            gg_offset(t, fw_arg(t, id, s), &ib, &ic); if (ib && !gg_align4(t, ib)) break;
            *b = ib; *c += ic & ~3u; return;
        }
        break;
    }
    *b = id;
}
static int gg_address(const fw_t *t, uint32_t lo, uint32_t hi, gg_call *o) {   // (lo, hi) = (p, h) + zero-extended (b + c), the carry taken as the translator does: lo < p
    uint32_t v;
    lo = fw_bits(t, lo); hi = fw_bits(t, hi); if (fw_op(t, lo) != OpIAdd || fw_op(t, hi) != OpIAdd) return 0;
    for (int s = 0; s < 2; s++) {
        uint32_t cy = fw_bits(t, fw_arg(t, hi, 4 - s)); if (fw_op(t, cy) != GG_Select || !fw_const(t, fw_arg(t, cy, 4), &v) || v != 1 || !fw_const(t, fw_arg(t, cy, 5), &v) || v) continue;
        uint32_t lt = fw_arg(t, cy, 3); if (fw_op(t, lt) != GG_ULess || fw_bits(t, fw_arg(t, lt, 3)) != lo) continue;
        for (int k = 0; k < 2; k++) {   // (a carry shows against either term of the sum)
            uint32_t p = fw_arg(t, lo, 3 + k), q = fw_arg(t, lo, 4 - k); if (!gg_same(t, fw_arg(t, lt, 4), p, 0)) continue;
            if (fw_const(t, p, &v)) { uint32_t x = p; p = q; q = x; }
            o->p = p; o->h = fw_arg(t, hi, 3 + s); gg_offset(t, q, &o->b, &o->c);
            return o->c < GG_SPAN;
        }
    }
    return 0;
}
static int gg_cmp(const fw_t *t, size_t a, size_t e, uint32_t op, uint32_t x, uint32_t y) { for (size_t i = a; i < e; i += t->w[i] >> 16) if ((t->w[i] & 0xffff) == op && fw_bits(t, t->w[i + 3]) == fw_bits(t, x) && fw_bits(t, t->w[i + 4]) == fw_bits(t, y)) return 1; return 0; }
// The function at word f is the raw load helper that keeps its last entry and reads one word: its six Private words by the use its first block and its hit make of them
static int gg_helper(const fw_t *t, size_t f, gg_help *h) {
    const uint32_t *w = t->w; uint32_t par[2], np = 0, ld[6], nl = 0, hit = 0; size_t body = 0, end = 0, br = 0;
    memset(h, 0, sizeof *h); h->fn = w[f + 2]; h->v4 = w[f + 1];
    if (fw_op(t, h->v4) != OpTypeVector || fw_arg(t, h->v4, 3) != 4) return 0;
    h->u32 = fw_arg(t, h->v4, 2); if (fw_op(t, h->u32) != OpTypeInt || fw_arg(t, h->u32, 2) != 32 || fw_arg(t, h->u32, 3)) return 0;
    for (size_t i = f; i < t->nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, b;
        if (op == OpFunctionEnd) { end = i; break; }
        if (op == FW_Param) { if (np == 2) return 0; par[np++] = w[i + 2]; }
        if (op == OpFunctionCall || (op >= 227 && op <= 242)) return 0;
        if (op == OpStore && (fw_op(t, b = fw_base(t, w[i + 1])) != OpVariable || (fw_arg(t, b, 3) != 6 && fw_arg(t, b, 3) != 7))) return 0;
        if (br) continue;
        if (op == OpLabel) body = i;
        if (op == OpLoad && nl < 6 && fw_op(t, w[i + 3]) == OpVariable && fw_arg(t, w[i + 3], 3) == 6) { h->var[nl] = w[i + 3]; ld[nl++] = w[i + 2]; }
        if (op == OpBranchConditional) { br = i; hit = w[i + 2]; }
    }
    if (np != 2 || nl != 6 || !br || !end || !hit) return 0;
    for (int i = 0; i < 6; i++) { for (int j = 0; j < i; j++) if (h->var[i] == h->var[j]) return 0; }
    if (!gg_cmp(t, body, br, GG_ULess, ld[1], par[1]) || !gg_cmp(t, body, br, GG_ULessEq, ld[0], par[0]) || !gg_cmp(t, body, br, GG_ULess, par[1], ld[3]) || !gg_cmp(t, body, br, GG_ULess, par[0], ld[2])) return 0;
    size_t a = t->def[hit], e = a; while (e < end && (w[e] & 0xffff) != OpBranch) e += w[e] >> 16;
    if (!gg_cmp(t, a, e, OpIAdd, par[0], ld[4]) || !gg_cmp(t, a, e, OpIAdd, par[1], ld[5])) return 0;
    uint32_t loads = 0;
    for (size_t i = a; i < e; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff;
        if (op == OpLoad && fw_op(t, fw_base(t, w[i + 3])) == GG_ConvertUToPtr) {
            uint32_t cv = fw_base(t, w[i + 3]), q = fw_arg(t, cv, 3); loads++;
            h->ptr = fw_arg(t, cv, 1); h->u64 = fw_arg(t, q, 1); if (fw_op(t, q) != OpBitcast) return 0;
            h->v2 = fw_arg(t, fw_arg(t, q, 3), 1);
            if (cv != w[i + 3]) { size_t d = t->def[w[i + 3]]; uint32_t v; if (w[d] >> 16 != 5 || w[d + 3] != cv || !fw_const(t, w[d + 4], &v) || v) return 0; h->word = w[d + 1]; h->idx = w[d + 4]; }
            if (w[i + 1] != h->u32) return 0;
        }
        if (op == GG_ULess) h->b1 = w[i + 1];
    }
    return loads == 1 && h->b1 && fw_op(t, h->v2) == OpTypeVector && fw_arg(t, h->v2, 2) == h->u32 && fw_op(t, h->u64) == OpTypeInt && fw_arg(t, h->u64, 2) == 64;
}
typedef struct { vec_t *o; uint32_t nb, k[1024][3], nk; int bad; } gg_out;   // k: constants made (type, value, id)
static uint32_t gg_k(gg_out *g, uint32_t ty, uint32_t v) {
    for (uint32_t i = 0; i < g->nk; i++) if (g->k[i][0] == ty && g->k[i][1] == v) return g->k[i][2];
    if (g->nk == sizeof g->k / sizeof *g->k) { g->bad = 1; return 1; }
    g->k[g->nk][0] = ty; g->k[g->nk][1] = v; return g->k[g->nk++][2] = g->nb++;
}
static uint32_t gg_e(gg_out *g, uint32_t op, uint32_t ty, uint32_t n, const uint32_t *a) {   // one instruction with a result
    uint32_t id = g->nb++, h[3] = {(3 + n) << 16 | op, ty, id}; if (!put_n(g->o, h, 3) || !put_n(g->o, a, n)) g->bad = 1; return id;
}
#define GE(op, ty, ...) gg_e(&g, op, ty, sizeof((uint32_t[]){__VA_ARGS__}) / 4, (uint32_t[]){__VA_ARGS__})
#define GP(...) do { if (!put_n(g.o, (uint32_t[]){__VA_ARGS__}, sizeof((uint32_t[]){__VA_ARGS__}) / 4)) g.bad = 1; } while (0)
uint32_t *vka_spv_gmem_group(const uint32_t *w, size_t nw, size_t *out_nw, int *reads, int *groups, char *err, size_t errn) {
#define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); goto fail; } while (0)
    fw_t t = {w, nw, 0, NULL, NULL}; vec_t o = {0}, body = {0}; gg_call *call = NULL; gg_grp *grp = NULL; uint32_t *relabel = NULL, nc = 0, cc = 0, ng = 0, privs = 0, calls = 0; size_t first = 0;
    gg_help H[4]; int nh = 0; gg_out g; memset(&g, 0, sizeof g); g.o = &body;
    *out_nw = 0; *reads = *groups = 0; if (errn) err[0] = 0;
    for (size_t i = 5; i < nw && (w[i] >> 16) && (w[i] >> 16) <= nw - i; i += w[i] >> 16) { calls += (w[i] & 0xffff) == OpFunctionCall; privs += (w[i] & 0xffff) == OpVariable && (w[i] >> 16) >= 4 && w[i + 3] == 6; }
    if (calls < GG_MIN || privs < 6) return NULL;
    if (!fw_index(&t, NULL, err, errn)) goto fail;
    for (size_t i = 5; i < nw; i += w[i] >> 16) if ((w[i] & 0xffff) == OpFunction) { if (!first) first = i; if (nh < 4 && gg_helper(&t, i, &H[nh])) nh++; }
    if (!nh) goto fail;
    if (!(relabel = calloc(t.bound, 4))) FAIL("out of memory");
    g.nb = t.bound;
    // The calls, block by block: open groups end at anything that could change what a later read gives
    { uint32_t blk = 0, g0 = 0; int which = -1;
      for (size_t i = first; i < nw; i += w[i] >> 16) {
          uint32_t op = w[i] & 0xffff, n = w[i] >> 16; int stop = 0;
          if (op == OpLabel) { blk = w[i + 1]; stop = 1; }
          else if (op == OpStore) { uint32_t b = fw_base(&t, w[i + 1]), sc = fw_op(&t, b) == OpVariable ? fw_arg(&t, b, 3) : 0; int kept = 0; for (int q = 0; q < nh; q++) for (int k = 0; k < 6; k++) kept |= b == H[q].var[k]; stop = (sc != 6 && sc != 7) || kept; }
          else if (op == OpCopyMemory || op == OpCopyMemorySized || op == 99 || op == 224 || op == 225 || (op >= 227 && op <= 242) || op > 4000) stop = 1;
          else if (op == OpFunctionCall) {
              int q = -1; for (int k = 0; k < nh; k++) if (w[i + 3] == H[k].fn) q = k;
              gg_call x = {.at = i, .blk = blk, .g = -1};
              if (q < 0 || n != 6) stop = 1;
              else if (which >= 0 && q != which) { g0 = ng; which = q; }
              else which = q;
              if (!stop && gg_address(&t, w[i + 4], w[i + 5], &x)) {
                  if (nc == cc) { cc = cc ? 2 * cc : 64; gg_call *p = realloc(call, cc * sizeof *p); if (!p) FAIL("out of memory"); call = p; }
                  uint32_t full = 0;
                  for (uint32_t k = g0; k < ng && x.g < 0; k++) {
                      const gg_call *f = &call[grp[k].first]; uint32_t lo = x.c < grp[k].cmin ? x.c : grp[k].cmin, hi = x.c > grp[k].cmax ? x.c : grp[k].cmax;
                      if (!f->b != !x.b || !gg_same(&t, f->p, x.p, 0) || !gg_same(&t, f->h, x.h, 0) || (x.b && !gg_same(&t, f->b, x.b, 0))) continue;
                      if (grp[k].n == GG_MAX) full = 1;
                      else if (hi - lo < GG_SPAN) { x.g = (int)k; grp[k].n++; grp[k].cmin = lo; grp[k].cmax = hi; }
                  }
                  if (x.g < 0) {
                      if (!(ng & 63)) { gg_grp *p = realloc(grp, (ng + 64) * sizeof *p); if (!p) FAIL("out of memory"); grp = p; }
                      grp[ng] = (gg_grp){1, x.c, x.c, 0, full, (int)nc}; x.g = (int)ng++;
                  }
                  call[nc++] = x;
              }
          }
          if (stop) { g0 = ng; which = -1; }
      }
    }
    // A block that ends in a loop's header cannot be cut; the others' last piece takes their place as the phis' parent
    for (size_t i = first, lb = 0; i < nw; i += w[i] >> 16) {
        if ((w[i] & 0xffff) == OpLabel) lb = w[i + 1];
        if ((w[i] & 0xffff) == OpLoopMerge) for (uint32_t k = 0; k < ng; k++) if (call[grp[k].first].blk == lb) grp[k].n = 0;
    }
    for (uint32_t k = 0; k < ng; k++) if (grp[k].n >= GG_MIN) { grp[k].ids = g.nb; g.nb += 7 + grp[k].n; relabel[call[grp[k].first].blk] = grp[k].ids; *reads += (int)grp[k].n; ++*groups; }   // (in the order of their first reads)
    if (!*groups) goto fail;
    uint32_t ci = 0;
    for (size_t i = first; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, n = w[i] >> 16; while (ci < nc && call[ci].at < i) ci++;
        if (op == OpPhi) {
            if (!put_n(&body, w + i, n)) FAIL("out of memory");
            for (uint32_t k = 4; k < n; k += 2) if (relabel[w[i + k]]) body.w[body.n - n + k] = relabel[w[i + k]];
            continue;
        }
        if (ci == nc || call[ci].at != i || grp[call[ci].g].n < GG_MIN) { if (!put_n(&body, w + i, n)) FAIL("out of memory"); continue; }
        const gg_call *c = &call[ci]; gg_grp *G = &grp[c->g]; const gg_help *h = NULL; for (int q = 0; q < nh; q++) if (H[q].fn == w[i + 3]) h = &H[q];
        uint32_t u = h->u32, z = gg_k(&g, u, 0), one = gg_k(&g, u, 1), M = G->ids, hit = M + 1, pre = M + 2, loop = M + 3, turn = M + 4, next = M + 5, done = M + 6, val = M + 7;
        if (G->first == (int)ci) {
            uint32_t m[GG_MAX], cs[GG_MAX], rd[GG_MAX], nm = 0, s[6];   // the members' constants in order of their calls
            for (uint32_t k = ci; k < nc && nm < G->n; k++) if (call[k].g == c->g) cs[nm++] = call[k].c;
            if (!G->more) GE(OpFunctionCall, h->v4, h->fn, w[i + 4], w[i + 5]);
            for (int k = 0; k < 6; k++) s[k] = GE(OpLoad, u, h->var[k]);
            uint32_t p = GE(OpBitcast, u, c->p), ph = GE(OpBitcast, u, c->h), b = c->b ? GE(OpBitcast, u, c->b) : z;
            uint32_t of = GE(OpIAdd, u, b, gg_k(&g, u, G->cmin)), al = GE(OpIAdd, u, p, of), ah = GE(OpIAdd, u, ph, GE(GG_Select, u, GE(GG_ULess, h->b1, al, p), one, z));   // the first word
            uint32_t el = GE(OpIAdd, u, al, gg_k(&g, u, G->cmax - G->cmin)), eh = GE(OpIAdd, u, ah, GE(GG_Select, u, GE(GG_ULess, h->b1, el, al), one, z));   // the last one
            uint32_t in = GE(GG_LogOr, h->b1, GE(GG_ULess, h->b1, s[1], ah), GE(GG_LogAnd, h->b1, GE(GG_IEq, h->b1, s[1], ah), GE(GG_ULessEq, h->b1, s[0], al)));
            uint32_t ie = GE(GG_LogOr, h->b1, GE(GG_ULess, h->b1, eh, s[3]), GE(GG_LogAnd, h->b1, GE(GG_IEq, h->b1, eh, s[3]), GE(GG_ULess, h->b1, el, s[2])));
            uint32_t ok = GE(GG_LogAnd, h->b1, in, ie); ok = GE(GG_LogAnd, h->b1, ok, GE(GG_ULessEq, h->b1, ah, eh));   // (ah <= eh: the group does not wrap the address space)
            if (c->b) ok = GE(GG_LogAnd, h->b1, ok, GE(GG_ULessEq, h->b1, b, gg_k(&g, u, ~0u - G->cmax)));
            GP(3u << 16 | OpSelectionMerge, M, 0); GP(4u << 16 | OpBranchConditional, ok, hit, pre);
            GP(2u << 16 | OpLabel, hit);
            uint32_t dl = GE(OpIAdd, u, al, s[4]), dh = GE(OpIAdd, u, GE(OpIAdd, u, ah, s[5]), GE(GG_Select, u, GE(GG_ULess, h->b1, dl, al), one, z)), base = GE(OpBitcast, h->u64, GE(GG_Construct, h->v2, dl, dh));
            for (uint32_t k = 0; k < nm; k++) {
                rd[k] = 0; for (uint32_t q = 0; q < k && !rd[k]; q++) if (cs[q] == cs[k]) rd[k] = rd[q];
                if (rd[k]) continue;
                uint32_t a = cs[k] == G->cmin ? base : GE(OpIAdd, h->u64, base, gg_k(&g, h->u64, cs[k] - G->cmin));
                a = GE(GG_ConvertUToPtr, h->ptr, a); if (h->word) a = GE(OpAccessChain, h->word, a, h->idx);
                rd[k] = GE(OpLoad, u, a, 2, 4);
            }
            GP(2u << 16 | OpBranch, M);
            // The entry does not hold the group: the helper's own lookup for each read
            uint32_t ki = g.nb++, kn = g.nb++, more = g.nb++, vi = g.nb; g.nb += 2 * nm;
            GP(2u << 16 | OpLabel, pre); GP(2u << 16 | OpBranch, loop);
            GP(2u << 16 | OpLabel, loop); GP(7u << 16 | OpPhi, u, ki, z, pre, kn, next);
            for (uint32_t k = 0; k < nm; k++) GP(7u << 16 | OpPhi, u, vi + k, z, pre, vi + nm + k, next);
            GP(4u << 16 | OpLoopMerge, done, next, 2); GP(2u << 16 | OpBranch, turn);   // (2: DontUnroll)
            GP(2u << 16 | OpLabel, turn);
            uint32_t cv = gg_k(&g, u, cs[0]);
            for (uint32_t k = 0; k < nm; k++) { m[k] = GE(GG_IEq, h->b1, ki, gg_k(&g, u, k)); if (k) cv = GE(GG_Select, u, m[k], gg_k(&g, u, cs[k]), cv); }
            uint32_t xl = GE(OpIAdd, u, p, GE(OpIAdd, u, b, cv)), xh = GE(OpIAdd, u, ph, GE(GG_Select, u, GE(GG_ULess, h->b1, xl, p), one, z)), ta = fw_arg(&t, w[i + 4], 1), tb = fw_arg(&t, w[i + 5], 1);
            uint32_t r = GE(OpFunctionCall, h->v4, h->fn, GE(OpBitcast, ta, xl), GE(OpBitcast, tb, xh)), r0 = GE(GG_Extract, u, r, 0);
            for (uint32_t k = 0; k < nm; k++) GP(6u << 16 | GG_Select, u, vi + nm + k, m[k], r0, vi + k);
            GP(5u << 16 | OpIAdd, u, kn, ki, one); GP(5u << 16 | GG_ULess, h->b1, more, kn, gg_k(&g, u, nm)); GP(2u << 16 | OpBranch, next);
            GP(2u << 16 | OpLabel, next); GP(4u << 16 | OpBranchConditional, more, loop, done);
            GP(2u << 16 | OpLabel, done); GP(2u << 16 | OpBranch, M);
            GP(2u << 16 | OpLabel, M);
            for (uint32_t k = 0; k < nm; k++) GP(7u << 16 | OpPhi, u, val + k, rd[k], hit, vi + nm + k, done);
        }
        uint32_t at = 0; for (uint32_t k = (uint32_t)G->first; k < ci; k++) at += call[k].g == c->g;
        GP(7u << 16 | GG_Construct, w[i + 1], w[i + 2], val + at, z, z, z);
        if (g.bad) FAIL("out of memory");
    }
    if (g.bad) FAIL("out of memory");
    if (!put_n(&o, w, first)) FAIL("out of memory");
    for (uint32_t k = 0; k < g.nk; k++) {
        int wide = fw_arg(&t, g.k[k][0], 2) == 64; uint32_t a[5] = {(wide ? 5u : 4u) << 16 | OpConstant, g.k[k][0], g.k[k][2], g.k[k][1], 0};
        if (!put_n(&o, a, wide ? 5 : 4)) FAIL("out of memory");
    }
    if (!put_n(&o, body.w, body.n)) FAIL("out of memory");
    o.w[3] = g.nb; *out_nw = o.n;
    free(t.def); free(t.bi); free(call); free(grp); free(relabel); free(body.w); return o.w;
fail:
    *reads = *groups = 0;
    free(t.def); free(t.bi); free(call); free(grp); free(relabel); free(body.w); free(o.w); return NULL;
#undef FAIL
}
int vka_spv_pixel_cuts(const uint32_t *w, size_t nw) {
    enum { DepthReplacing = 12, ScInput = 1, ScOutput = 3, ScPrivate = 6, ScFunction = 7 }; int cuts = 0;
    if (nw < 5 || w[0] != 0x07230203 || !w[3] || w[3] > nw) return VKA_CUTS_ALL;
    uint8_t *own = calloc(w[3], 1);   // pointers to the invocation's own variables: a store through any other reaches memory
    if (!own) return VKA_CUTS_ALL;
    for (size_t i = 5; i < nw && cuts < VKA_CUTS_ALL;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (!len || i + len > nw) { cuts = VKA_CUTS_ALL; break; }
        if (op == 252 || op == 4416 || op == 5380) cuts += cuts < VKA_CUTS_WRITE - 1;   // OpKill, OpTerminateInvocation, OpDemoteToHelperInvocation
        else if (op == 16 && len >= 3 && w[i + 2] == DepthReplacing) cuts = VKA_CUTS_ALL;   // OpExecutionMode
        else if (op == OpDecorate && len >= 4 && w[i + 2] == DecBuiltIn && w[i + 3] >= 18 && w[i + 3] <= 20) cuts = VKA_CUTS_ALL;   // SampleId, SamplePosition, SampleMask
        else if (op == 32 && len == 4 && w[i + 1] < w[3]) own[w[i + 1]] = w[i + 2] == ScOutput || w[i + 2] == ScPrivate || w[i + 2] == ScFunction;   // OpTypePointer
        else if (op == 55 && len == 3 && w[i + 1] < w[3] && w[i + 2] < w[3]) own[w[i + 2]] = own[w[i + 1]];   // OpFunctionParameter: a pointer to the caller's own variable (Resident Evil 4's shuffle helpers)
        else if (op == 59 && len >= 4 && w[i + 2] < w[3]) own[w[i + 2]] = w[i + 3] == ScOutput || w[i + 3] == ScPrivate || w[i + 3] == ScFunction;   // OpVariable
        else if ((op == 65 || op == 66) && len >= 4 && w[i + 2] < w[3] && w[i + 3] < w[3]) own[w[i + 2]] = own[w[i + 3]];   // OpAccessChain, OpInBoundsAccessChain
        else if ((op == 62 && (len < 3 || w[i + 1] >= w[3] || !own[w[i + 1]])) || op == 99 || op == 63 || op == 64   // OpStore, OpImageWrite, OpCopyMemory(Sized)
                 || (op >= 228 && op <= 235) || op == 242 || op == 6035) cuts = VKA_CUTS_WRITE;   // atomics but the load and those a repeat changes nothing in: minimum, maximum, and, or (236 to 241)
        i += len;
    }
    free(own);
    return cuts;
}
// A pixel shader's sample number is 0 in a pass of one sample, but reading it makes the driver run the shader once a sample, which turns coarse shading off. Each load of the builtin
// becomes a copy of a constant 0: a malloc'd copy, NULL when the module reads none. In a pass of several samples such a shader then takes sample 0's values (only with DM_VK_VRS on)
uint32_t *vka_spv_sample_zero(const uint32_t *w, size_t nw, size_t *out_nw) {
    uint32_t var = 0, ptr = 0, ty = 0, zero; size_t fn = 0; int n = 0; vec_t o = {0}; *out_nw = 0;
    if (nw < 5 || w[0] != 0x07230203) return NULL;
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; if (!len || i + len > nw) return NULL;
        if (op == OpDecorate && len == 4 && w[i + 2] == DecBuiltIn && w[i + 3] == 18) var = w[i + 1];
        if (op == 59 && var && w[i + 2] == var) ptr = w[i + 1];
        if (op == OpFunction && !fn) fn = i;
        if (op == OpLoad && var && w[i + 3] == var) { n++; ty = w[i + 1]; }
    }
    if (!n || !ptr || !fn || !put_n(&o, w, 5)) { free(o.w); return NULL; }
    zero = o.w[3]++; int ok = 1;
    for (size_t i = 5; ok && i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        if (i == fn) ok = put_n(&o, (uint32_t[]){4 << 16 | OpConstant, ty, zero, 0}, 4);
        if (((op == OpName || op == OpDecorate) && w[i + 1] == var) || (op == 59 && w[i + 2] == var)) continue;   // the builtin itself goes: a driver may look at the declaration alone
        if (op == OpEntryPoint) {
            size_t at = o.n, k = 3; while (k < len && (w[i + k] & 0xff) && (w[i + k] >> 8 & 0xff) && (w[i + k] >> 16 & 0xff) && w[i + k] >> 24) k++;   // the name ends in the word with a zero byte
            ok = ok && put_n(&o, w + i, k + 1); for (k++; ok && k < len; k++) if (w[i + k] != var) ok = put_n(&o, &w[i + k], 1);
            if (ok) o.w[at] = (uint32_t)(o.n - at) << 16 | OpEntryPoint;
        } else ok = ok && (op == OpLoad && w[i + 3] == var ? put_n(&o, (uint32_t[]){4 << 16 | 83, ty, w[i + 2], zero}, 4) : put_n(&o, w + i, len));   // OpCopyObject
    }
    if (!ok) { free(o.w); return NULL; }
    *out_nw = o.n; return o.w;
}
// The pool table's search (the helper's loop over the sorted starts: 13 steps of two reads each, whenever the pointer's 2 MiB chunk is not one pool whole) starts where the chunk's
// bounds say: word 7 of the chunk's entry holds the last pool that starts at or before the chunk and the first step that reaches the last pool that starts inside it (vka_gmem.h
// VKA_GMEM_BOUNDS), used when word 6's tag names the chunk. The steps and the result are the search's own; a chunk without bounds searches the whole table as before.
// In the block ahead of the loop, for each such loop: *loops counts them
uint32_t *vka_spv_gmem_short(const uint32_t *w, size_t nw, size_t *out_nw, int *loops) {
    enum { Phi = 245, Line = 8, IEqual = 170, INotEqual = 171, LAnd = 167, Shr = 194, And = 199, Sel = 169, NF = 16 };
    fw_t t = {w, nw, 0, NULL, NULL}; vec_t o = {0}, body = {0}; char err[64]; gg_out g; memset(&g, 0, sizeof g); g.o = &body; size_t first = 0; int n4096 = 0, nf = 0;
    struct { size_t at; uint32_t eq, ac, sphi, iphi, base, step; } f[NF]; uint32_t v, ut = 0;
    *out_nw = 0; *loops = 0;
    if (nw < 5 || w[0] != 0x07230203) return NULL;
    for (size_t i = 5; i < nw && (w[i] >> 16) && (w[i] >> 16) <= nw - i; i += w[i] >> 16) n4096 += (w[i] & 0xffff) == OpConstant && w[i] >> 16 == 4 && w[i + 3] == 4096;
    if (!n4096) return NULL;
    if (!fw_index(&t, NULL, err, sizeof err)) goto fail;
    g.nb = t.bound;
    for (size_t i = 5, lab = 0; i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff;
        if (op == OpFunction && !first) first = i;
        if (op == OpTypeInt && w[i + 2] == 32 && !w[i + 3]) ut = w[i + 1];
        if (op == OpLabel) lab = i;
        if (op != Phi || w[i] >> 16 != 7 || nf == NF || !ut) continue;
        int k = fw_const(&t, w[i + 3], &v) && v == 4096 ? 3 : fw_const(&t, w[i + 5], &v) && v == 4096 ? 5 : 0; if (!k) continue;
        // the index that starts at 0 from the same block: the loop's only other phi
        uint32_t pre = w[i + k + 1], iphi = 0; int others = 0;
        for (size_t j = lab + 2; j < nw && ((w[j] & 0xffff) == Phi || (w[j] & 0xffff) == Line); j += w[j] >> 16)
            if ((w[j] & 0xffff) == Phi && j != i) { others++; if (w[j] >> 16 == 7 && w[j + 1] == w[i + 1]) for (int q = 3; q <= 5; q += 2) if (w[j + q + 1] == pre && fw_const(&t, w[j + q], &v) && !v) iphi = w[j + 2]; }
        if (!iphi || others != 1 || pre >= t.bound) continue;
        size_t end = t.def[pre]; if (!end || (w[end] & 0xffff) != OpLabel) continue;
        while (end < nw && (w[end] & 0xffff) != OpBranch && (w[end] & 0xffff) != OpBranchConditional && (w[end] & 0xffff) != OpFunctionEnd) end += w[end] >> 16;
        if (end >= nw || (w[end] & 0xffff) != OpBranch || w[end + 1] != w[lab + 1]) continue;
        // the hint's tag test, in the block that decides to search
        uint32_t eq = 0, ac = 0; size_t hb = 0;
        for (size_t j = first ? first : 5, l = 0; j < nw && !hb; j += w[j] >> 16) { if ((w[j] & 0xffff) == OpLabel) l = j; if ((w[j] & 0xffff) == OpBranchConditional && (w[j + 2] == pre || w[j + 3] == pre)) hb = l; }
        for (size_t j = hb; hb && j < nw && (w[j] & 0xffff) != OpBranchConditional; j += w[j] >> 16) {
            if ((w[j] & 0xffff) != IEqual) continue;
            for (int s = 3; s <= 4; s++) {
                uint32_t x = w[j + s]; if (fw_op(&t, x) != Shr || !fw_const(&t, fw_arg(&t, x, 4), &v) || v != 13) continue;
                uint32_t ld = fw_arg(&t, x, 3), a; if (fw_op(&t, ld) != OpLoad || fw_op(&t, a = fw_arg(&t, ld, 3)) != OpAccessChain) continue;
                uint32_t last = w[t.def[a] + (w[t.def[a]] >> 16) - 1];   // entry * 8 + 6
                if (fw_op(&t, last) != OpIAdd || !((fw_const(&t, fw_arg(&t, last, 4), &v) && v == 6) || (fw_const(&t, fw_arg(&t, last, 3), &v) && v == 6))) continue;
                eq = w[j + 2]; ac = a;
            }
        }
        if (!eq) continue;
        f[nf].at = end; f[nf].eq = eq; f[nf].ac = ac; f[nf].sphi = w[i + 2]; f[nf].iphi = iphi; f[nf].base = f[nf].step = 0; nf++;
    }
    if (!nf) goto fail;
    for (size_t i = first; i < nw; i += w[i] >> 16) {
        uint32_t n = w[i] >> 16;
        for (int k = 0; k < nf; k++) if (f[k].at == i) {
            size_t a = t.def[f[k].ac]; uint32_t an = w[a] >> 16, idx = w[a + an - 1], it = fw_arg(&t, idx, 1), bt = fw_arg(&t, f[k].eq, 1), pt = fw_arg(&t, f[k].sphi, 1);
            uint32_t at7 = GE(OpIAdd, it, idx, gg_k(&g, it, 1)), p = g.nb++;
            GP(an << 16 | OpAccessChain, w[a + 1], p); if (!put_n(g.o, w + a + 3, an - 4)) g.bad = 1;
            GP(at7);
            uint32_t b = GE(OpLoad, ut, p), fl = GE(And, ut, b, gg_k(&g, ut, 1u << 31)), has = GE(INotEqual, bt, fl, gg_k(&g, ut, 0)), on = GE(LAnd, bt, f[k].eq, has);
            uint32_t lo = GE(And, ut, b, gg_k(&g, ut, 8191)), hi = GE(Shr, ut, b, gg_k(&g, ut, 13)), st = GE(And, ut, hi, gg_k(&g, ut, 8191));
            f[k].base = GE(Sel, ut, on, lo, gg_k(&g, ut, 0)); f[k].step = GE(Sel, ut, on, st, gg_k(&g, ut, 4096));
            if (pt != ut) { f[k].base = GE(OpBitcast, pt, f[k].base); f[k].step = GE(OpBitcast, pt, f[k].step); }
        }
        size_t at = body.n; if (!put_n(&body, w + i, n)) goto fail;
        if ((w[i] & 0xffff) == Phi && n == 7) for (int k = 0; k < nf; k++) {
            int s = w[i + 2] == f[k].sphi; if (!s && w[i + 2] != f[k].iphi) continue;
            if (!f[k].step) goto fail;   // (the block ahead always comes first)
            for (int q = 3; q <= 5; q += 2) if (fw_const(&t, w[i + q], &v) && v == (s ? 4096u : 0u)) body.w[at + q] = s ? f[k].step : f[k].base;
        }
    }
    if (g.bad || !put_n(&o, w, first)) goto fail;
    for (uint32_t i = 0; i < g.nk; i++) if (!put_n(&o, (uint32_t[]){4 << 16 | OpConstant, g.k[i][0], g.k[i][2], g.k[i][1]}, 4)) goto fail;
    if (!put_n(&o, body.w, body.n)) goto fail;
    o.w[3] = g.nb; *out_nw = o.n; *loops = nf; free(body.w); free(t.def); free(t.bi); return o.w;
fail:
    free(o.w); free(body.w); free(t.def); free(t.bi); return NULL;
}
#undef GE
#undef GP

// vka_spv_fair: Adreno's default wave scheduling does not promise every resident wave a turn, and a shader whose workgroups wait for one another needs that promise: a group
// polling memory for work another group is still to publish (Unreal's Nanite culling) can keep the publisher from ever running, and the dispatch never ends. The Switch's
// GPUs schedule fairly, so games rely on it. Turnip turns its round-robin mode on for a compute module that carries dxil-spirv's NonSemantic quirk 15 (SIGNAL_CONCURRENT_WORKGROUP),
// which other drivers may ignore. A module gets it when a loop holds an atomic that only reads (a load, or an add, subtract, or, xor of 0: a poll) or a compare-exchange
// against a constant (taking a lock or an empty slot). A compare-exchange against a value just read is lock-free and needs no promise. Round-robin mode limits the waves
// resident at once, so modules without such a loop stay as they are. A malloc'd copy (*out_nw words), or NULL when there is nothing to do.
// The Adreno 7xx parts that need the 8-wave limit make Turnip end the process when a workgroup with a barrier has more waves than that, so a barrier across more than
// 8 waves of 64 (the narrowest) leaves the module as it is. ponytail: loops are read in block order within one function, so an atomic in a function called from the loop is not seen. The translator inlines its atomics
static int fair_waits(const uint32_t *w, size_t nw, uint32_t *voidty) {
    enum { MAXLOOP = 64, FAIR_GROUP_MAX = 8 * 64 };
    uint32_t bound = w[3], merge[MAXLOOP]; int depth = 0, compute = 0, waits = 0, barrier = 0; uint64_t group = 1;
    if (!bound || bound > (1u << 22)) return 0;
    uint8_t *k = calloc(bound, 1); if (!k) return 0;   // 1 a constant, 2 the constant 0
    for (size_t i = 5; i < nw;) {
        uint32_t op = w[i] & 0xffff, len = w[i] >> 16; const uint32_t *a = w + i;
        if (!len || i + len > nw) { waits = 0; break; }
        if (op == OpEntryPoint && len >= 3 && a[1] == 5) compute = 1;
        else if (op == 16 && len == 6 && a[2] == 17) group = (uint64_t)a[3] * a[4] * a[5];              // OpExecutionMode LocalSize
        else if (op == 331 && len == 6 && a[2] == 38) group = UINT64_MAX;                         // OpExecutionModeId LocalSizeId: not known here
        else if (op == 224) barrier = 1;                                                           // OpControlBarrier
        else if (op == 19 && len == 2) *voidty = a[1];                                             // OpTypeVoid
        else if (op == 43 && len == 4 && a[2] < bound) k[a[2]] = a[3] ? 1 : 2;                     // OpConstant
        else if (op == 46 && len == 3 && a[2] < bound) k[a[2]] = 2;                                // OpConstantNull
        else if (op == OpFunction) { if (!compute) break; depth = 0; }
        else if (op == 246 && len >= 4) { if (depth < MAXLOOP) merge[depth++] = a[1]; }            // OpLoopMerge
        else if (op == 248 && len == 2) { for (int d = depth; d-- > 0;) if (merge[d] == a[1]) { depth = d; break; } }   // OpLabel
        else if (depth && op == 227) waits = 1;                                                    // OpAtomicLoad
        else if (depth && len == 7 && (op == 234 || op == 235 || op == 241 || op == 242) && a[6] < bound && k[a[6]] == 2) waits = 1;
        else if (depth && op == 230 && len == 9 && a[8] < bound && k[a[8]]) waits = 1;              // OpAtomicCompareExchange
        i += len;
    }
    free(k); return waits && !(barrier && group > FAIR_GROUP_MAX);
}
uint32_t *vka_spv_fair(const uint32_t *w, size_t nw, size_t *out_nw) {
    static const char ext[] = "SPV_KHR_non_semantic_info", set[] = "NonSemantic.dxil-spirv.quirks";
    enum { EXTW = sizeof ext / 4 + 1, SETW = sizeof set / 4 + 1, SIGNAL_CONCURRENT_WORKGROUP = 15 };
    uint32_t voidty = 0; *out_nw = 0;
    if (nw < 5 || w[0] != 0x07230203 || !fair_waits(w, nw, &voidty) || !voidty) return NULL;
    uint32_t head[1 + EXTW + 2 + SETW] = {(1 + EXTW) << 16 | 10}, sig[5] = {5 << 16 | OpExtInst, voidty, w[3] + 1, w[3], SIGNAL_CONCURRENT_WORKGROUP};
    memcpy(head + 1, ext, sizeof ext); head[1 + EXTW] = (2 + SETW) << 16 | 11; head[2 + EXTW] = w[3]; memcpy(head + 3 + EXTW, set, sizeof set);
    vec_t o = {0}; int imported = 0, signalled = 0, ok = put_n(&o, w, 5);
    for (size_t i = 5; ok && i < nw; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffff;
        if (!imported && (op == 11 || op == 14)) { ok = put_n(&o, head, sizeof head / 4); imported = 1; }   // before the first OpExtInstImport or OpMemoryModel
        if (!signalled && op == OpFunction) { ok = ok && put_n(&o, sig, 5); signalled = 1; }
        ok = ok && put_n(&o, w + i, w[i] >> 16);
    }
    if (!ok || !imported || !signalled) { free(o.w); return NULL; }
    o.w[3] += 2; *out_nw = o.n; return o.w;
}
