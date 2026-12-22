// SPDX-FileCopyrightText: Copyright 2026 Hokkaido contributors (the compute mesh emulation: pavelgajdo/Hokkaido #569)
// SPDX-FileCopyrightText: Copyright 2026 Banana Native (this port)
// SPDX-License-Identifier: GPL-3.0-or-later
//
// NVN2 task and mesh programs as compute shaders, and the vertex shaders that draw what they wrote (vka_memu_spv.c). Plain C, no Vulkan: unit-tested on the Mac
// (dm/host/tests t_android_memu). The record and arena layout is vka_memu_abi.h's. GPL-3.0-or-later: see vka_memu_abi.h.
#pragma once
#include <stddef.h>
#include <stdint.h>

// What a task or mesh module of the library is, read from the module itself (the translator's SpirvMeshEntry.cs forms). Words: what one vertex or primitive takes in
// the arena. A vertex: position x, y, z, w, then the point size (points), then 4 words per per-vertex location in vloc order. A primitive: its indices (3, or 1 for
// a point), then the cull word (points), then 4 words per per-primitive location in ploc order, then the primitive ID where it is stored (pid 2); an indexed draw's
// primitive is its 3 indices only
typedef struct {
    int task;                       // 1 task (TaskEXT), 0 mesh (MeshEXT)
    uint32_t local[3], threads;     // the workgroup
    uint32_t payload_words;         // the task payload the module writes (task) or reads (mesh; 0: it reads none)
    uint32_t max_v, max_p;          // mesh: OutputVertices, OutputPrimitivesEXT
    int points;                     // mesh: OutputPoints (else OutputTrianglesEXT)
    int point_size, cull;           // mesh: the per-vertex block has PointSize; the CullPrimitiveEXT array is there
    uint8_t vloc[32], ploc[32];     // mesh: the per-vertex and per-primitive generic locations, in arena order (ascending)
    int nvloc, nploc;
    uint32_t vw, pw;                // mesh: words per vertex, words per primitive (the expanded form's)
    int indexed;                    // mesh: drawn as indexed triangles (triangles without per-primitive values); else expanded (each corner a vertex of its own)
    int pid;                        // mesh: it writes the built-in PrimitiveId. 1: not stored, so it costs nothing (as read from the module); 2: stored (vka_memu_layout_pid)
    int pid_loc, pid_uint;          // pid 2: the location the vertex shader hands it on at, and whether as a uint (else an int)
} vka_memu_layout;

// The layout of a task or mesh module. 1 = known; 0 with the reason in err (a form the emulation does not take: lines, other built-in outputs, 16-bit outputs)
int vka_memu_layout_of(const uint32_t *w, size_t nw, vka_memu_layout *L, char *err, size_t errn);
// The record words a mesh draw of this layout takes from the host (vka_memu_abi.h): VKA_MEMU_R_VSTRIDE, _PSTRIDE, _VW, _MAXV, _DRAWV and the VKA_MEMU_F_INDEXED /
// _INTERLEAVED flags
void vka_memu_rec_mesh(const vka_memu_layout *L, uint32_t rec[32]);

// The task or mesh module w as a GLCompute module (malloc'd, *out_nw words; NULL with the reason in err): its entry point dispatched over the draw's workgroups
// (WorkgroupId.x + WorkgroupId.y x NumWorkgroups.x, past VKA_MEMU_R_NTASK / _TOTAL returning), its record at the push constant. A task module writes its payload and its
// mesh workgroup count into the arena where OpEmitMeshTasksEXT was; a mesh module finds its task by a binary search of the offsets and copies that task's payload into
// its own workgroup memory, and stores its vertices and primitives into the arena where it stored its outputs (no OpSetMeshOutputsEXT). Its workgroup index is the one
// the program reads as WorkgroupId (CtaId): its index among its task's mesh workgroups, or, without a task, the draw's first workgroup plus its own index (task: the same)
// soa: the vertex region component-major (vka_memu_vword; a mesh module only, a task module ignores it). Invocation 0 of a draw's first workgroup adds the draw's
// workgroups to the control word VKA_MEMU_CTL_MESH_WG / _TASK_WG (set 0 binding VKA_MEMU_CTL_BINDING). The search for the task takes the steps it needs unless the record has
// VKA_MEMU_F_SEARCH_FULL (all 17, the old form; the result is the same)
// form: soa, plus VKA_MEMU_FORM_PID to store the primitive ID a mesh module writes (the layout of vka_memu_layout_pid; else its stores are left out)
#define VKA_MEMU_FORM_PID 2
uint32_t *vka_memu_cs(const uint32_t *w, size_t nw, int form, size_t *out_nw, char *err, size_t errn);
// A primitive ID (the built-in PrimitiveId, a per-primitive int or uint) is one more per-primitive value, but the generated vertex shader cannot write that built-in:
// where the pixel shader reads it (vka_memu_fs_pid_in), the mesh layout stores it (pid 2, drawn expanded), the vertex shader writes it as a flat value at a user location
// neither of the two uses (vka_memu_pid_loc), and that pixel shader's input is moved there (vka_memu_fs_pid). Where it does not, the layout is left as it was read
void vka_memu_layout_pid(vka_memu_layout *L, int loc, int is_uint);
// The lowest location below n (the device's) that neither L's vertex shader writes nor in (vka_memu_fs_input_locs) has, -1 none
int vka_memu_pid_loc(const vka_memu_layout *L, uint64_t in, int n);
// A pixel shader's PrimitiveId input: 0 none, 1 an int, 2 a uint, -1 of another type or not SPIR-V
int vka_memu_fs_pid_in(const uint32_t *w, size_t nw);
// That pixel shader with the input at location loc instead: the same variable and type, Flat, without the Geometry capability where only this input needed it. malloc'd
// (*out_nw words); NULL with the reason in err. A module of per-primitive inputs goes through vka_memu_fs_flat first
uint32_t *vka_memu_fs_pid(const uint32_t *w, size_t nw, int loc, size_t *out_nw, char *err, size_t errn);
// The vertex shader that draws a mesh layout's arena words: indexed (VertexIndex = the arena vertex) or expanded (VertexIndex = slot x DRAWV + primitive x corners +
// corner), with Position (Invariant), PointSize for points, every per-vertex location, and every per-primitive location as an output of each of its corners. Set 0
// binding VKA_MEMU_ARENA_BINDING. soa: it reads the vertex region component-major, as vka_memu_cs(soa) wrote it. malloc'd (*out_nw words), NULL with the reason in err
uint32_t *vka_memu_vs(const vka_memu_layout *L, int soa, size_t *out_nw, char *err, size_t errn);

// Where a vertex's words are, shared by the compute form (which stores them), the vertex shader (which reads them) and the tests (t_android_memu checks that the two
// agree for every vertex and word). A workgroup's vertex region starts at word slot (a multiple of vw: of the slot for an expanded draw). Vertex-major (soa 0, the
// old form): word w of vertex v at slot + v x vw + w, so one store of the 32 lanes (vertex lid) touches 32 places vw words apart. Component-major (soa 1,
// DM_VK_MESH_EMU_SOA): at slot + w x max_v + v, so the lanes' store is 32 words in a row, and so are the vertex shader's reads of neighbouring vertices.
// An indexed draw's index of vertex v is slot / vw + v vertex-major; component-major it is (slot / vw << vka_memu_vbits) + v, from which the vertex shader takes the slot
// and v back (the slot need not be a multiple of the region)
static inline uint32_t vka_memu_vbits(const vka_memu_layout *L) { uint32_t k = 0; while ((1u << k) < L->max_v) k++; return k; }
static inline uint32_t vka_memu_vword(const vka_memu_layout *L, int soa, uint32_t slot, uint32_t v, uint32_t w) { return soa ? slot + w * L->max_v + v : slot + v * L->vw + w; }
static inline uint32_t vka_memu_vindex(const vka_memu_layout *L, int soa, uint32_t slot, uint32_t v) { return soa ? ((slot / L->vw) << vka_memu_vbits(L)) + v : slot / L->vw + v; }
// The vertex shader's side of an indexed draw: word w of the vertex of index n
static inline uint32_t vka_memu_vread(const vka_memu_layout *L, int soa, uint32_t n, uint32_t w) {
    if (!soa) return n * L->vw + w;
    uint32_t k = vka_memu_vbits(L);
    return vka_memu_vword(L, 1, (n >> k) * L->vw, n & ((1u << k) - 1u), w);
}
// Component-major indices of an indexed draw fit: every index of an arena of cap words below 0xffffffff (a primitive restart value) and within the device's
// maxDrawIndexedIndexValue. An expanded draw has no indices: always
static inline int vka_memu_soa_fits(const vka_memu_layout *L, uint32_t cap, uint32_t max_index) {
    if (!L->indexed) return 1;
    uint64_t top = ((uint64_t)(cap / L->vw) << vka_memu_vbits(L)) + L->max_v;
    return top < 0xffffffffull && top <= (uint64_t)max_index;
}
// A pixel shader of per-primitive inputs (PerPrimitiveEXT, made Flat by the library build) for a vertex pipeline: the decoration, MeshShadingEXT and SPV_EXT_mesh_shader
// dropped, every such input flat. malloc'd (*out_nw words); NULL with err empty when the module has none
uint32_t *vka_memu_fs_flat(const uint32_t *w, size_t nw, size_t *out_nw, char *err, size_t errn);
// The locations a mesh layout's vertex shader (vka_memu_vs) writes: bit L for location L (per-vertex and per-primitive ones, a stored primitive ID's)
uint64_t vka_memu_vs_locs(const vka_memu_layout *L);
// The user input locations a pixel shader reads (bit L for location L; an array takes one location per element) into *mask: 1, or 0 when it cannot tell (a block of
// inputs, a 64-bit or matrix input, a location past 63, not SPIR-V)
int vka_memu_fs_input_locs(const uint32_t *w, size_t nw, uint64_t *mask);
