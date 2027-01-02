"""Exercise reflected sampler words and descriptor selection on the host."""
import ast
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

GFX = Path(__file__).resolve().parents[2] / 'gfx'
VK = GFX / 'vk_android'
sys.path.insert(0, str(GFX / 'tools'))
import dmsh_abi as abi
import vk_android_spv as spv


def compile_fixture(directory, body, *sources):
    source = Path(directory) / 'fixture.c'
    exe = source.with_suffix('')
    source.write_text(body)
    subprocess.run(['cc', '-std=gnu11', '-Werror', '-fsanitize=address,undefined', '-I', VK,
                    '-I', GFX / 'nvn', '-I', GFX / 'nvn/include',
                    source, *sources, '-o', exe], check=True)
    return exe


def bindings():
    ns = {'abi': abi, 'spv': spv, 're': re, 'TEX_BASE': abi.C2_TEX, 'IMG_BASE': abi.C2_IMG,
          'IMG_SLOTS': abi.C2_IMG_SLOTS, 'SEPTEX_BASE': abi.C2_SEPTEX, 'SEPTEX_SLOT0': abi.SEPTEX_SLOT0,
          'SAMP_BASE': abi.C2_SAMP, 'POOL_SUFFIX': '_cb0_40000000', 'VK': {'BF_SAMP_RAW': 16}}
    for file, names in [('dmsh_build.py', ('decode_ubo_tex', 'decode_tex', 'const_sampler', 'c2_array')),
                        ('vk_android_build.py', ('classify', 'sampler_half'))]:
        tree = ast.parse((GFX / 'tools' / file).read_text())
        funcs = [n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name in names]
        exec(compile(ast.Module(funcs, []), file, 'exec'), ns)
    ns['NS'] = ns
    return ns['classify']


class RenderGates(unittest.TestCase):
    def test_query_draw_paths_and_failure_reports(self):
        s = (VK / 'vka_exec.c').read_text()
        c = (GFX.parent / 'host/crash.c').read_text()

        def block(text, start, end):
            pos = text.index(start)
            return text[pos:text.index(end, pos)]

        code = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <unistd.h>
#include <stdio.h>
#include <signal.h>
#include "vka_rcgpu.h"
typedef struct {unsigned buf; uint64_t off;} vka_span;
typedef struct {uint32_t arg[5];} VkDrawIndexedIndirectCommand;
enum {NHREC=16};
static struct {unsigned rc_gpu,rc_slot,rc_inv;} S={1,12,0};
static struct {int query_draw_count;} V={1};
static struct {unsigned buf;} G={123};
static int g_cb=1,g_rcg_on,allow=1,opened,closed,scratch;
static int vka_rp_is_open(void){return 1;}
static void rcg_rec(int on){if(on) opened++;else closed++;}
static int vka_scratch(int n,int a,vka_span *args){assert(n==20&&a==4);scratch++;args->buf=99;return allow;}
static uint64_t vka_done(void){return 8176;}
static uint64_t vka_fence_queued(void){return 8180;}
void vka_rcg_pass_end(void);
'''
        code += block(s, 'enum { RC_DIRECT', 'static uint64_t g_sub_queries0')
        code += block(s, 'vka_span vka_rcg_draw(', 'static void rcg_block_end')
        code += block(c, 'static void (*_Atomic g_gpu_dump)', 'static uint64_t watch_now_ns')
        code += block(s, 'static _Atomic unsigned g_wait_mode;', 'void vka_exec_hang_report(')
        code += r'''
static int mesh[] = {0, 1, 0};
static void handler(int sig){ (void)sig; crash_gpu_dump(); }
int main(void){
 crash_gpu_dump();vka_visibility_setup(2);
 vka_span args={0};
 for(unsigned i=0;i<sizeof(mesh)/sizeof(*mesh);i++){
    S.rc_slot=i;
    vka_span a=vka_rcg_draw(1,mesh[i]?NULL:&args);
    assert(a.buf==G.buf&&a.off==4*i&&!g_rcg_on);
 }
 assert(g_rc_paths==3&&opened==0&&closed==0&&scratch==2);
 S.rc_inv=1;assert(!vka_rcg_draw(1,NULL).buf&&g_rcg_on);
 S.rc_inv=0;assert(!vka_rcg_draw(0,NULL).buf&&g_rcg_on);
 assert(vka_rcg_draw(1,NULL).buf&&!g_rcg_on&&closed==1&&opened==1);
 allow=0;assert(!vka_rcg_draw(1,&args).buf&&g_rcg_on);
 V.query_draw_count=0;assert(!vka_rcg_draw(1,NULL).buf&&g_rcg_on);
 vka_rcg_pass_end();assert(opened==closed&&g_rc_paths==7);
 S.rc_gpu=0;assert(!vka_rcg_draw(1,&args).buf&&!g_rcg_on);
 for (uint64_t i=1; i<=2000000; i++) record_visibility(i, 1, RC_DIRECT);
 record_visibility(8161,999,7);record_visibility(8177,289,RC_DIRECT);
 assert(atomic_load(&g_visibility[8177%NHREC])==((8177ULL<<19)|(289<<3)|RC_DIRECT));
 record_visibility(8177,1,RC_MESH|RC_PRED);
 assert(atomic_load(&g_visibility[8177%NHREC])==((8177ULL<<19)|(290<<3)|7));
 record_visibility(8177,65535,0);
 assert(atomic_load(&g_visibility[8177%NHREC])==((8177ULL<<19)|(65535<<3)|7));
 signal(SIGUSR1,handler);raise(SIGUSR1);
 atomic_store(&g_last_visibility,0);
 crash_gpu_dump();
 return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            result = subprocess.run([compile_fixture(tmp, code)], capture_output=True, text=True, check=True)
        self.assertEqual(result.stdout, '')
        prefix = '[dm] [vk] GPU state TU_OQ_WFI=2 done=8176 queued=8180 last_recorded='
        self.assertEqual(result.stderr.splitlines(), [
            prefix + '8177 count_direct=1 count_mesh=1 predicate=1',
            prefix + '0 count_direct=0 count_mesh=0 predicate=0',
        ])

    def test_mesh_producer_before_indirect_copy(self):
        draw = (VK / 'vka_memu_draw.inc').read_text()
        checks = draw[draw.index('static int memu_hoistable'):draw.index('// A game barrier the replay')]
        decide = draw[draw.index('        if (bars > 0 &&'):draw.index('        if (!MB.live)')]
        prepared = draw[draw.index('        MB.writes |='):draw.index('        E->indexed =', draw.index('        MB.writes |='))]
        code = r"""
#include <assert.h>
#include "dmsh_abi_vk.h"
typedef struct { dmsh_vk_entry *e; dmsh_vk_bind *b; } vka_shader;
static struct { int writes; } MB;
""" + checks + r"""
static int add(vka_shader *ts, vka_shader *ms, int bars, int cond, int ok) {
    int res = ms != 0;
""" + decide + r"""
    if (!ok) return 1;
""" + prepared + r"""
    return 1;
}
int main(void) {
    dmsh_vk_entry e = {.bind_count = 1};
    dmsh_vk_bind src = {.kind = DMSH_VK_KIND_SBUF, .flags = DMSH_VK_BF_RW}, dst = {.kind = DMSH_VK_KIND_SBUF};
    vka_shader wr = {&e, &src}, rd = {&e, &dst};
    for (int i = 0; i < 3; i++) {
        MB.writes = 0;
        assert(add(i == 1 ? &wr : 0, i == 0 ? &wr : &rd, 0, 0, 1) == 1);
        assert(add(0, &rd, 0, 0, 1) == 1);
        int count = 0, early = add(0, &rd, 1, 0, 1);
        int copied = early ? count : -1;   // A single batch copies every indirect argument before its compute work.
        if (i < 2) count = 3;               // The first task or mesh shader writes the count.
        if (!early) copied = count;         // A new batch sees that write.
        assert(copied == count && early == (i == 2));
    }
    src.kind = DMSH_VK_KIND_IMG_UBO;
    assert(add(0, &wr, 1, 0, 1) == 0);
    assert(add(0, &wr, 0, 1, 1) == -1 && !MB.writes);
    assert(add(&wr, &rd, 0, 0, 0) == 1 && !MB.writes);
    assert(add(0, &rd, 1, 1, 1) == 1);
    assert(add(&wr, &rd, 0, 0, 1) == 1 && MB.writes);
    assert(add(0, &wr, 0, 1, 1) == -1);
    assert(add(0, &rd, 1, 0, 1) == 0);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([compile_fixture(tmp, code)], check=True)

    def test_graphics_writer_before_mesh_across_pass_split(self):
        src = (VK / 'vka_draw.c').read_text()
        inc = (VK / 'vka_memu_draw.inc').read_text()
        barrier = src[src.index('int vka_rp_game_barrier('):src.index('void vka_rp_bar_stats(')]
        mesh = inc[inc.index('// A game barrier the replay'):inc.index('// The record being replayed')]
        writer = src[src.index('    if (!R.swrite && draw_writes'):src.index('    d->b.samples = R.samples;')]
        code = r"""
#include <assert.h>
#include <stdio.h>
#include "vka_memu_order.h"
static struct { int on, swrite, block_mask, bar_pending, df; } R;
static struct { int memu; } V = {1};
static struct { vka_memu_order o; uint16_t bar[3]; int bars; } MB;
static int g_bar_in, g_bar_kept;
static uint64_t vka_memu_n_dropped;
static struct { int nbk; } g_zs;
#define VKA_ENV(name, value) (value)
#define g_zlog_pass 0
#define zlog_room() 0
#define VLOG(...) ((void)0)
#define draw_writes(sh, d) writes
""" + barrier + mesh + r"""
static void draw(int writes) {
""" + writer + r"""
}
int main(void) {
    int records[3];
    for (int split = 0; split <= 1; ++split) for (int writes = 0; writes <= 1; ++writes) {
        // The scan already crossed one kept barrier. Two calls share a record.
        MB = (typeof(MB)){.bar = {0, 1, 2}};
        vka_memu_order_add(&MB.o, records);
        vka_memu_order_add(&MB.o, records + 1);
        vka_memu_order_add(&MB.o, records + 1);
        int count = 0, early = count;
        R = (typeof(R)){.on = 1};
        assert(vka_memu_order_take(&MB.o, records) == 0);
        vka_memu_bar_met(vka_rp_game_barrier(0));
        R = (typeof(R)){.on = 1};
        draw(writes);
        if (writes) count = 3;
        if (split) R = (typeof(R)){.on = 1};  // a first texture upload ends the pass
        draw(0);
        assert(vka_memu_order_take(&MB.o, records + 1) == 1);
        vka_memu_bar_met(vka_rp_game_barrier(0));
        int hit = vka_memu_order_take(&MB.o, records + 1) >= 0;
        int seen = hit ? early : count;
        fprintf(stderr, "split=%d writes=%d prepared=%d read=%d expected=%d\n", split, writes, hit, seen, count);
        if (seen != count || hit == writes) return 1;
    }
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([compile_fixture(tmp, code)], check=True)


    def test_empty_commits_preserve_completion_slots(self):
        src = (VK / 'vka_exec.c').read_text()
        start = src.index('typedef struct { uint64_t fence; pop *ops;')
        fn = src[start:src.index('static uint64_t sub_commit(', start)]
        code = r"""
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned pop;
#define VRED_ONCE(...) ((void)0)
""" + fn + r"""
static pop *effect(unsigned v) { pop *p = malloc(sizeof *p); *p = v; return p; }
int main(void) {
    int n = 0;
    for (int i = 1; i <= NCARRY; i++) {
        assert(!carry_take(i, 0, NULL, &n));
        assert(!carry_take(i, i, NULL, &n));
    }
    assert(!g_ncarry);
    n = 1;
    assert(!carry_take(100, 0, effect(1), &n) && !n);
    n = 1;
    assert(!carry_take(102, 0, effect(3), &n) && !n);
    n = 1;
    pop *p = carry_take(101, 101, effect(2), &n);
    assert(n == 2 && p[0] == 1 && p[1] == 2 && g_ncarry == 1);
    free(p);
    n = 0;
    p = carry_take(102, 102, NULL, &n);
    assert(n == 1 && *p == 3 && !g_ncarry);
    free(p);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([compile_fixture(tmp, code)], check=True)

    def test_deferred_handles(self):
        draw = (VK / 'vka_draw.c').read_text()
        fn = draw[draw.index('static void deferred_handles'):draw.index('int vka_state_op')]
        code = r"""
#include <assert.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "nvn_obj.h"
#include "vka_bind.h"
static int fds[2], reads;
#include <pthread.h>
static int plat_load64(uint64_t *out, const uint64_t *src, uint64_t n) { (void)out, (void)src, (void)n; return -1; }   // (t_memload.c tests it)
static void load_hook(void) {}
static int plat_mem_read(uint64_t addr, void *dst, size_t n) {
    reads++;
    ssize_t got = write(fds[1], (const void *)(uintptr_t)addr, n);
    if (got > 0) assert(read(fds[0], dst, got) == got);
    return got == (ssize_t)n ? 0 : -1;
}
""" + fn + r"""
int main(void) {
    const uint64_t values[] = {0xbad1000000000003ull, 0xbad2000000100007ull, 0xbad3000000000009ull};
    size_t page = getpagesize();
    uint8_t *mem = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED && !pipe(fds));
    p_bind_handles b = {.n=3, .src=(uintptr_t)(mem + page - 12)};
    memcpy((void *)(uintptr_t)b.src, values, sizeof values);   // second handle straddles the page boundary
    for (int partial = 0; partial <= 1; partial++) {
        if (partial) assert(!mprotect(mem + page, page, PROT_NONE));
        uint64_t h[] = {0, 0, 17};
        reads = 0; deferred_handles(&b, h, b.n);
        assert(h[0] == vka_direct_handle(3, 3) && h[1] == vka_direct_handle(0x100007, 0x100007));
        assert(h[2] == (partial ? 17 : vka_direct_handle(9, 9)) && reads == (partial ? 4 : 1));
    }
    assert(!munmap(mem, 2 * page)); close(fds[0]); close(fds[1]);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([compile_fixture(tmp, code)], check=True)

    def test_inline_sampler_extent(self):
        draw = (VK / 'vka_draw.c').read_text()
        cases = draw[draw.index('    case OP_BIND_SAMP: case OP_BIND_IMG:'):draw.index('    case OP_STENCIL:')]
        code = r"""
#include <assert.h>
#include <limits.h>
#include <string.h>
#include "nvn_obj.h"
#include "vka_bind.h"
static struct { vka_bstate b; } state;
static int changes;
#define handles_changed(...) (++changes)
static void apply(int op, const void *a) {
    typeof(state) *d = &state;
    switch (op) {
""" + cases + r"""
    }
}
int main(void) {
    struct { op_hdr header; p_bind_handles b; } rec = {{OP_BIND_SAMP, sizeof rec}, {.n=32, .first=96}};
    rec.b.h[31] = 17;
    apply(OP_BIND_SAMP, &rec.b);
    assert(changes == 1 && state.b.samp[0][127] == 17);
    rec.b.first = 0; rec.b.n = 33;
    apply(OP_BIND_SAMP, &rec.b); assert(changes == 1);
    rec.b.n = 2; rec.header.size = sizeof(op_hdr) + offsetof(p_bind_handles, h) + 8;
    apply(OP_BIND_SAMP, &rec.b); apply(OP_BIND_IMG, &rec.b); assert(changes == 1);
    rec.b.n = 1; rec.b.h[0] = 19;
    apply(OP_BIND_SAMP, &rec.b); assert(changes == 2 && state.b.samp[0][0] == 19);
    rec.b.first = INT_MAX; apply(OP_BIND_SAMP, &rec.b); assert(changes == 2);
    op_hdr empty = {OP_BIND_SAMP, sizeof empty};
    apply(OP_BIND_SAMP, &empty + 1); assert(changes == 2);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([compile_fixture(tmp, code)], check=True)

    def test_saved_fragment_pools(self):
        draw = (VK / 'vka_draw.c').read_text()
        def section(start, end):
            a = draw.index(start)
            return draw[a:draw.index(end, a)]
        code = r"""
#include <assert.h>
#include <stdatomic.h>
#include <string.h>
#include "nvn_obj.h"
#include "vka_bind.h"
typedef struct { uint64_t key; } vka_shader;
typedef struct {
    vka_bstate b; uint64_t s_tex[8], s_ssbo[8]; ds_st ds; uint32_t st_vmask[2], st_wmask[2], st_ref[2];
    poly_st poly; p_poly_offset po; int depth_clamp; p_depth_bounds dbnd; color_st color;
    float alpha_ref; ms_st ms; chmask_st chmask;
    shading_st shading;
} vka_dstate;
#define DM_GAME_MESH_PREPASS_CUT {{0, 0, 0, 1}}
#define VLOGQ(...) ((void)0)
uint64_t vka_frame(void) { return 4; }
static vka_shader *vka_shader_remap(vka_shader *s, uint64_t map) { return s; }
static void draw_body(vka_dstate *, const p_set_rt *, int, const p_scissor *, int, const p_draw *, const p_draw_idx *);
"""
        code += section('static const vka_dstate *prepass_colour;', 'static void drv_key(')
        code += section('typedef struct {\n    int pair; uint64_t ind, frame, seq;', '// The depth target')
        code += section('static int prepass_draw(', '// A task or mesh shader')
        code += r"""
static void draw_body(vka_dstate *d, const p_set_rt *rt, int has_rt, const p_scissor *sc, int has_sc,
                      const p_draw *dw, const p_draw_idx *di) {
    for (int st = 1; st <= 7; st += 6) {
        const vka_bstate *s = &stage_bindings(d, st)->b;
        dmsh_vk_entry e = {.bind_count=1};
        dmsh_vk_bind b = {.kind=DMSH_VK_KIND_TEX, .skind=DMSH_VK_KIND_SAMP_TEX};
        vka_res r;
        assert(vka_walk(s, st, &e, &b, 0, 0, NULL, NULL, &r, 1, NULL, NULL, 0) == 1);
        assert(r.tid == (st == 1 ? 257 : 1027) && r.sid == (st == 1 ? 514 : 2052));
    }
    g_sub_drawn = 1;
}
int main(void) {
    vka_dstate d = {0}; vka_shader fs = {1}; p_draw draw = {.ind=8};
    d.b.tex_base = 256; d.b.samp_base = 512;
    d.b.tex[1][0] = vka_direct_handle(1 | (2u << 20), 0);
    prepass_note(&d, 0, 8, &fs);
    d.b.tex_base = 1024; d.b.samp_base = 2048;
    d.b.tex[1][0] = d.b.tex[7][0] = vka_direct_handle(3 | (4u << 20), 0);
    assert(prepass_draw(&d, NULL, 0, NULL, 0, &draw, 0));
    assert(!prepass_colour && d.b.tex_base == 1024 && d.b.samp_base == 2048);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([compile_fixture(tmp, code, VK / 'vka_bind.c')], check=True)

    def test_uniform_sampler_word(self):
        classify = bindings()
        def record(desc, bank, handle):
            r = dict(name=f'fp_t_cb{bank}_{handle:08X}', desc=desc, count=2, id=1, binding=0, dim=None)
            return classify('ps', r, {}, None)
        bank, handle = 2 | 11 << 16, 2 << 28 | 8 << 14 | 0x5a
        combined = record(spv.VK_COMBINED, bank, handle)
        separate = record(spv.VK_SAMPLER, bank, handle)
        self.assertEqual(record(spv.VK_SAMPLER, 2 | (abi.PUSH_BANK + 1) << 16, handle)['reg'], abi.PUSH_BANK - 3)
        self.assertEqual((combined['kind'], combined['reg'], combined['off']), (abi.KIND_TEX_C2A, 128, 0x168))
        self.assertEqual(separate['soff'], 0x168)
        self.assertEqual((combined['skind'], combined['sreg'], combined['soff'], combined['flags']),
                         (abi.KIND_SAMP_UBO, 7, 32, 16))
        self.assertEqual((separate['kind'], separate['reg'], separate['off'], separate['flags']),
                         (abi.KIND_SAMP_UBO, 7, 32, 16))
        for desc, b, h in [(spv.VK_SAMPLED_IMAGE, bank, handle), (spv.VK_COMBINED, 2, handle),
                           (spv.VK_COMBINED, 2 | 18 << 16, handle), (spv.VK_COMBINED, bank, handle ^ 3 << 28)]:
            self.assertEqual(record(desc, b, h)['flags'], 0)
        with tempfile.TemporaryDirectory() as tmp:
            exe = compile_fixture(tmp, r"""
#include <assert.h>
#include <string.h>
#include "vka_bind.h"
static uint32_t words[16];
static unsigned reads;
static int read_word(void *ctx, uint64_t a, void *out, size_t n) {
    assert(a >= 1024 && a + n <= 1024 + sizeof words && n == 4);
    memcpy(out, (char *)words + a - 1024, n);
    reads++;
    return 1;
}
int main(void) {
    dmsh_vk_entry e = {.bind_count=1};
    dmsh_vk_bind b = {.kind=DMSH_VK_KIND_TEX_C2A, .reg=128, .off=0x168, .count=2, .flags=DMSH_VK_BF_SAMP_RAW,
                      .skind=DMSH_VK_KIND_SAMP_UBO, .sreg=7, .soff=32};
    vka_bstate s = {.samp_base=1024};
    s.ubo[1][7] = (vka_range){1024, sizeof words};
    s.tex[1][128] = vka_direct_handle(1u << 20 | 3, 3);
    s.tex[1][129] = vka_direct_handle(4u << 20 | 7, 7);
    vka_res out[2];
    words[8] = 5u << 20 | 2;
    words[10] = 7u << 20 | 42;
#define WALK assert(vka_walk(&s, 1, &e, &b, 0, 0, read_word, NULL, out, 2, NULL, NULL, 0) == 2)
    WALK;
    assert(out[0].tid == 3 && out[0].sid == 1027 && out[1].tid == 7 && out[1].sid == 1030 && reads == 1);
    vka_samp_raw = 0;
    WALK; assert(out[0].tid == 3 && !out[0].sid && !out[1].sid && reads == 1);
    b.flags = 0;
    WALK; assert(out[0].sid == 1029 && out[1].sid == 1031 && reads == 3);
    vka_samp_raw = 1; b.flags = DMSH_VK_BF_SAMP_RAW; b.kind = DMSH_VK_KIND_SAMP_UBO;
    b.reg = 7; b.off = 32; b.soff = 0x168;
    WALK; assert(out[0].sid == 1027 && out[1].sid == 1030 && reads == 4);
    b.soff = 0xffff; words[8] = 5u << 20;
    WALK; assert(!out[0].sid && !out[1].sid);
    words[8] |= 4095; WALK; assert(out[0].sid == 5119 && out[1].sid == 5119);
}
""", VK / 'vka_bind.c')
            subprocess.run([exe], check=True)


if __name__ == '__main__':
    unittest.main()
