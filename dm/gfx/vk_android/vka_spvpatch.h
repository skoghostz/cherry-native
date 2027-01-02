// SPIR-V rewrites made by the replay at pipeline time (vka_spvpatch.c). Plain C, no Vulkan
#pragma once
#include <stddef.h>
#include <stdint.h>
// Expand the locations and numeric classes of fixed-size vertex input arrays in the cached reflection.
void vka_spv_vin_arrays(const uint32_t *w, size_t nw, uint32_t *mask, uint64_t *types);
// The vertex module w (nw words) with the vec4 float Input variables at the locations of umask retyped as uvec4 and those of smask as ivec4, every load of them bit-cast back
// to float: the shader then sees the integer register bits Maxwell's fetch gives an integer format. A malloc'd copy (*out_nw words), or NULL with the reason in err
uint32_t *vka_spv_vin_retype(const uint32_t *w, size_t nw, uint32_t umask, uint32_t smask, size_t *out_nw, char *err, size_t errn);
// Subgroup operations and built-ins rewritten as subgroups of one invocation, for a stage the device runs none in (vka_spvpatch.c). A malloc'd copy (*out_nw words,
// *changed = 1), NULL with err empty when the module has none, NULL with the reason in err when it cannot be rewritten
uint32_t *vka_spv_subgroup_single(const uint32_t *w, size_t nw, size_t *out_nw, int *changed, char *err, size_t errn);
// 1 when module w (nw words) decorates BuiltIn SubgroupId or NumSubgroups: it addresses whole subgroups, which vka_spv_subgroup_single leaves as the device has them
int vka_spv_subgroup_rows(const uint32_t *w, size_t nw);
// Each scalar shuffle of lane (SubgroupLocalInvocationId & ~31) | k, k a constant under 32, as broadcasts of lanes k and 32 + k and a select on the half: right only where
// the subgroup has exactly 64 lanes (vka_spv_bcast.c). A malloc'd copy (*out_nw words, *sites the shuffles rewritten); NULL with err empty when the module has none, NULL
// with the reason in err when it cannot be read
uint32_t *vka_spv_half_bcast(const uint32_t *w, size_t nw, size_t *out_nw, int *sites, char *err, size_t errn);
// A geometry shader's memory writes, counted (the return; -1 with err on failure) and, with out and a count above 0, the module with each of them made only by the run of
// the shader that first claims its primitive in the storage buffer at set 0 binding (zeroed for each draw, a word per primitive), malloc'd (*out_nw words): vka_spvpatch.c
int vka_spv_gs_claim(const uint32_t *w, size_t nw, uint32_t binding, uint32_t **out, size_t *out_nw, char *err, size_t errn);
// A pixel shader's float colour outputs at the locations of umask / smask as unsigned / signed integers of their bits (each store bit-cast), for integer attachments: malloc'd
// (*out_nw words), NULL with the reason in err (vka_spvpatch.c)
uint32_t *vka_spv_fout_retype(const uint32_t *w, size_t nw, uint32_t umask, uint32_t smask, size_t *out_nw, char *err, size_t errn);
// A compute-like module's specialization constants made plain constants, SpecId spec_id taking value, when it reads a subgroup lane built-in (Qualcomm's driver reads the
// lane as 0 in such a module that has any specialization constant): malloc'd (*out_nw words), NULL when there is nothing to do or it cannot (vka_spvpatch.c)
uint32_t *vka_spv_spec_freeze(const uint32_t *w, size_t nw, uint32_t spec_id, uint32_t value, size_t *out_nw);
// The module's float storage images of unknown format at set 0 bindings base + n (n in umask / smask) as images of uint / int sampled type, each read and written texel
// bit-cast, for integer textures bound to them (a formatted surface access moves register bits the texture's format reads): malloc'd (*out_nw words), NULL with the reason in err
uint32_t *vka_spv_img_retype(const uint32_t *w, size_t nw, uint32_t base, uint64_t umask, uint64_t smask, size_t *out_nw, char *err, size_t errn);
// The module w with the samples of the rectangle textures at set 0 bindings base + n (n in mask) given normalized coordinates: coord.xy * scale / textureSize (vka_spvpatch.c)
uint32_t *vka_spv_rect_norm(const uint32_t *w, size_t nw, uint32_t base, uint64_t mask, float scale, size_t *out_nw, char *err, size_t errn);
// A pipeline's texture masks: a binding in umask alone is retyped uint, in smask alone int, in both a rectangle texture. The last bit in both: those are scaled images
#define VKA_RECT_SCALED (1ull << 63)
uint32_t *vka_spv_tex_variant(const uint32_t *w, size_t nw, uint32_t base, uint64_t umask, uint64_t smask, float scale, size_t *out_nw, char *err, size_t errn);
// An instanced variant of a vertex or pixel shader: reads of the uniform block at `binding` moved by a per-instance offset (a uint vertex input at `loc`, passed flat to
// the pixel shader), malloc'd (*out_nw words), NULL with the reason in err (vka_spvpatch.c)
uint32_t *vka_spv_instance(const uint32_t *w, size_t nw, uint32_t binding, uint32_t loc, size_t *out_nw, char *err, size_t errn);
// A geometry shader with outputs added for the pixel shader's inputs it does not write, each copied from the vertex shader's output at the same location for the vertex
// emitted (or null when the vertex shader has none): the passthrough copies a shader translated alone lacks (vka_spvpatch.c). A malloc'd copy (*out_nw words; *copied /
// *nulled the locations added); NULL with err empty when the pixel shader reads nothing more, NULL with the reason in err when it cannot be made
uint32_t *vka_spv_gs_link(const uint32_t *gw, size_t gn, const uint32_t *vw, size_t vn, const uint32_t *fw, size_t fn, uint32_t *copied, uint32_t *nulled, size_t *out_nw, char *err, size_t errn);
// A geometry shader that may emit nothing for a primitive made to emit one degenerate primitive instead (Adreno's binning pass; vka_spvpatch.c). NULL with err empty: nothing to do
uint32_t *vka_spv_gs_fill(const uint32_t *w, size_t nw, size_t *out_nw, char *err, size_t errn);
// A pixel shader's float colour outputs written as 0 where the value is NaN or infinite (the profile's fs_nan_zero; vka_spvpatch.c). A malloc'd copy (*out_nw words, *sites
// the stores rewritten); NULL with err empty: no such store; NULL with the reason in err: an output used in a way this does not rewrite
uint32_t *vka_spv_fout_finite(const uint32_t *w, size_t nw, size_t *out_nw, int *sites, char *err, size_t errn);
// AND each dynamic 32-bit row index of a chain into a Uniform Block struct's power-of-two array member with the array's length - 1 (Qualcomm's compiler misreads such rows
// otherwise). A malloc'd copy (*out_nw words), or NULL with err empty when no chain needs it; NULL with a reason in err when the module is malformed. Idempotent
uint32_t *vka_spv_ubo_row_mask(const uint32_t *w, size_t nw, size_t *out_nw, char *err, size_t errn);
// A pixel shader's early discards ahead of implicit derivatives (an OpKill block of a selection whose other branch reaches them) made demotions to a helper invocation, which
// stays in its quad for the survivors' derivatives as Maxwell's discarded lane does (vka_spvpatch.c vka_spv_kill_demote): a malloc'd copy (*out_nw words, *changed the sites
// rewritten); NULL with err empty when there is nothing to do, NULL with the reason in err when the module cannot be read. Idempotent
uint32_t *vka_spv_kill_demote(const uint32_t *w, size_t nw, size_t *out_nw, int *changed, char *err, size_t errn);
// 355: a pixel shader's butterfly shuffles (SHFL.BFLY) by OpGroupNonUniformShuffleXor, and the election of one lane per object dropped where every lane stores the same constant at
// the same address (vka_spvpatch.c vka_spv_fs_warp): a malloc'd copy (*out_nw words); NULL with err empty when there is nothing to do, NULL with the reason in err otherwise
uint32_t *vka_spv_fs_warp(const uint32_t *w, size_t nw, size_t *out_nw, int *xors, int *once, char *err, size_t errn);
// 355: SHFL.UP helpers of libraries built by 354v2 to 355, which read lane L ^ I, made to read lane L - I again (vka_spvpatch.c vka_spv_shfl_up): a malloc'd copy; NULL as above
uint32_t *vka_spv_shfl_up(const uint32_t *w, size_t nw, size_t *out_nw, int *sites, char *err, size_t errn);
// What must run once a pixel in a pixel module: its discards (a cut-out's edge), VKA_CUTS_WRITE when it writes memory other than by a minimum, maximum, and / or (one run or four leave the
// same), VKA_CUTS_ALL when it writes depth, reads the sample or its mask, or is no module (Asterwake 2.0.5, GPL-3.0)
enum { VKA_CUTS_WRITE = 254, VKA_CUTS_ALL = 255 };
int vka_spv_pixel_cuts(const uint32_t *w, size_t nw);
uint32_t *vka_spv_sample_zero(const uint32_t *w, size_t nw, size_t *out_nw);   // the sample number read as 0 (vka_spvpatch.c)
// 355: the pool table's search starts at the bounds of the pointer's 2 MiB chunk (vka_gmem.h; vka_spvpatch.c): a malloc'd copy with *loops searches changed; NULL when there are none
uint32_t *vka_spv_gmem_short(const uint32_t *w, size_t nw, size_t *out_nw, int *loops);
// 355: raw global memory reads at one pointer share one pool table lookup (vka_spvpatch.c vka_spv_gmem_group): a malloc'd copy; NULL as above
uint32_t *vka_spv_gmem_group(const uint32_t *w, size_t nw, size_t *out_nw, int *reads, int *groups, char *err, size_t errn);
// 3f8f8024 (Asterwake): a compute module whose workgroups wait for one another asks Turnip for fair scheduling (vka_spvpatch.c)
uint32_t *vka_spv_fair(const uint32_t *w, size_t nw, size_t *out_nw);
// 350: per-vertex inputs (PerVertexKHR) and barycentric weights (BaryCoordKHR) made the interpolated input and (1/3, 1/3, 1/3), for a device without fragment shader barycentrics
// (vka_spvpatch.c vka_spv_bary_flatten): a malloc'd copy (*out_nw words); NULL with err empty when the module has neither
uint32_t *vka_spv_bary_flatten(const uint32_t *w, size_t nw, size_t *out_nw, char *err, size_t errn);
// Pad a compute workgroup along Z to at least min_invocations, returning before the body for the added invocations. A malloc'd copy (*out_nw words), or NULL with
// err empty when nothing changes or the module cannot safely take an early return; NULL with a reason in err on failure. Requires an existing LocalInvocationId input.
uint32_t *vka_spv_cs_pad_wave(const uint32_t *w, size_t nw, uint32_t min_invocations, size_t *out_nw, char *err, size_t errn);
// A pixel shader's colour outputs: the components each location's stores can write (bit c of comp[loc]), for the colour write mask: 0, or -1 when the module is not read
int vka_spv_fout_comps(const uint32_t *w, size_t nw, uint8_t comp[8]);
// Textures and images picked at run time, retyped where their handle names an integer texture (vka_spvpatch.c): a malloc'd copy (*out_nw words); NULL with err empty: nothing to do
uint32_t *vka_spv_pool_retype(const uint32_t *w, size_t nw, uint32_t pool_set, uint32_t tex_binding, uint32_t img_binding, uint32_t draw_set, const uint8_t *c1, size_t c1_len, uint32_t c1_bind,
                              const uint32_t *words, const uint8_t *cls, int n_tex, int n, size_t *out_nw, char *err, size_t errn);
int vka_spv_img_pool_src(const uint32_t *w, size_t nw, uint32_t pool_set, uint32_t pool_binding, int written, uint32_t draw_set, const uint8_t *c1, size_t c1_len, uint32_t c1_bind, uint32_t *at, int cap, int *left);   // the storage buffer words image table handles are loaded from
// Texture-use feedback for the texture pool (vka_spvpatch.c vka_spv_pool_fb): before each read of the pool (a one-index access chain into the sampled-image array at set
// `set` binding `tex_binding`) the module sets bit (id & 31) of word id >> 5 of a storage buffer at set `fb_set` binding `fb_binding`, id the index's low 20 bits: an atomic
// OR when a load finds the bit clear. flags: VKA_PFB_VTX_STORES (the device has vertexPipelineStoresAndAtomics: vertex, tessellation and geometry modules may take it),
// VKA_PFB_EARLY (a pixel shader whose tests can give the same result early gets EarlyFragmentTests: its stores would otherwise move its depth test after shading).
// alpha_spec: the SpecId of the alpha test's function (DMSH_VK_SPEC_ALPHA_FUNC). A malloc'd copy (*out_nw words; *sites the reads given code; *early 0 no mode added,
// 1 added and right for every pipeline without alpha to coverage, 2 added and right only with the alpha test off too); NULL with err empty when the module reads no pool,
// NULL with the reason in err when it cannot take the code (the module is then used as it is: its pool reads report nothing)
// VKA_PFB_EARLY_STORE (with VKA_PFB_EARLY): a pixel shader's own stores to memory may move with its tests too, also in a module without a pool read (after Swap2-Native 80d7f77, MIT)
enum { VKA_PFB_VTX_STORES = 1, VKA_PFB_EARLY = 2, VKA_PFB_EARLY_STORE = 4 };
uint32_t *vka_spv_pool_fb(const uint32_t *w, size_t nw, uint32_t set, uint32_t tex_binding, uint32_t fb_set, uint32_t fb_binding, unsigned flags, uint32_t alpha_spec, size_t *out_nw, int *sites, int *early, char *err, size_t errn);
// A pixel shader's user inputs moved to other locations, or made constant, for another earlier stage than its own (vka_spvpatch.c vka_spv_input_remap): the input at location
// L < 16 moves to nibble L of map, or with nibble 0xf becomes a Private (0, 0, 0, 1). A malloc'd copy (*out_nw words; *moved / *consts the original locations of each kind);
// NULL with err empty when nothing changes, NULL with the reason in err when it cannot be made
uint32_t *vka_spv_input_remap(const uint32_t *w, size_t nw, uint64_t map, size_t *out_nw, uint32_t *moved, uint32_t *consts, char *err, size_t errn);
// The 16-byte raw global memory loads of a module (a helper int H(int lo, int hi) that looks the address up in the pool table and loads a uvec4 through a physical
// pointer, storing words 1..3 to a Private array) rewritten (vka_spvpatch.c vka_spv_rawload, DM_VK_RAWLOAD): mode 1 calls a function that reads through the table entry
// H chose last, kept in six Private words, and calls H only when the address leaves it (the same words); mode 9 (a diagnostic, wrong picture) reads every raw load from
// the table's sink with no lookup. A malloc'd copy (*out_nw words; *calls the call sites retargeted); NULL with err empty when the module has no wide helper, no call
// of it, or mode is another value; NULL with the reason in err when something that looks like a wide helper is refused
uint32_t *vka_spv_rawload(const uint32_t *w, size_t nw, int mode, size_t *out_nw, int *calls, char *err, size_t errn);
// A module that declares Int64 only to make physical storage buffer pointers from two 32-bit words (OpCompositeConstruct uvec2, OpBitcast to a 64-bit integer,
// OpConvertUToPtr) made without 64-bit integers: each pointer an OpBitcast of its uvec2, Int64 and the 64-bit types gone (vka_spvpatch.c vka_spv_i64_ptr), for a device
// without shaderInt64. A malloc'd copy (*out_nw words, *sites the pointers made); NULL with err empty when the module declares no Int64, NULL with the reason in err
// when it uses a 64-bit integer for anything else
uint32_t *vka_spv_i64_ptr(const uint32_t *w, size_t nw, size_t *out_nw, int *sites, char *err, size_t errn);
// A compute module whose loops leave after a number of turns (vka_spvpatch.c vka_spv_loop_guard, DM_VK_LOOP_GUARD): limit = the back edges an invocation takes in a function's
// loops without barriers, blimit = those of one run of a loop with a barrier in it, btotal = those of all such loops together. An invocation that met a limit sets bit (slot & 31) of word report_word + (slot >> 5) of the
// storage buffer at set fb_set binding fb_binding, and with site_word != 0 the bits of the loops that met it into that word. A malloc'd copy (*out_nw words; *loops the loops, *barrier_loops those with a barrier); NULL with err empty: nothing to do
uint32_t *vka_spv_loop_guard(const uint32_t *w, size_t nw, uint32_t limit, uint32_t blimit, uint32_t btotal, uint32_t slot, uint32_t report_word, uint32_t site_word, uint32_t fb_set, uint32_t fb_binding,
                             size_t *out_nw, int *loops, int *barrier_loops, char *err, size_t errn);
// Remove the translator's unused trailing CullDistance from per-vertex blocks in place. Returns the new word count, unchanged if it may be read or written.
size_t vka_spv_trim_cull(uint32_t *w, size_t nw);

// Phase 3: Geometry-Shader emulation of PerVertexKHR + BaryCoordKHR on devices without VK_KHR_fragment_shader_barycentric (e.g., Adreno 725 Turnip).
typedef struct {
    uint32_t out_mask;
    uint8_t  out_kind[32];   // 0=none, 1=float, 2=sint, 3=uint
    uint8_t  out_comps[32];  // 1..4
    uint8_t  has_psize;
    uint8_t  clip_len;
    uint8_t  cull_len;
    uint8_t  has_layer;
    uint8_t  has_vpindex;
} vka_vs_out_sig;
int vka_spv_vs_outs(const uint32_t *w, size_t nw, vka_vs_out_sig *out);

typedef struct {
    uint32_t in_mask;        // ordinary (non-PerVertex) FS input locations
    uint32_t pv_mask;        // original PerVertexKHR FS input locations
    uint8_t  pv_loc[32][3];  // assigned Flat FS input locations for vertex 0, 1, 2 of each L in pv_mask
    uint8_t  pv_kind[32];    // 1=float, 2=sint, 3=uint
    uint8_t  pv_comps[32];   // 1..4
    uint8_t  in_kind[32];    // 1=float, 2=sint, 3=uint
    uint8_t  in_comps[32];   // 1..4
    uint8_t  bary_persp;     // 1 if BaryCoordKHR used
    uint8_t  bary_nopersp;   // 1 if BaryCoordNoPerspKHR used
    uint8_t  bary_loc_p;     // assigned smooth vec3 location
    uint8_t  bary_loc_np;    // assigned NoPerspective vec3 location
    uint8_t  active;         // 1 if GS barycentric emulation is needed
} vka_bary_gs_info;
uint32_t *vka_spv_sampled_nonuniform(const uint32_t *w, size_t nw, uint64_t binding_bits, size_t *out_nw);   // NULL: nothing to mark
uint32_t *vka_spv_bary_to_gs(const uint32_t *w, size_t nw, uint32_t max_locs, vka_bary_gs_info *info, size_t *out_nw, char *err, size_t errn);
uint32_t *vka_spv_make_bary_gs(const vka_vs_out_sig *vs, const vka_bary_gs_info *fs, size_t *out_nw, char *err, size_t errn);
