"""Build synthetic patch pipelines through the replay's state and pipeline builders."""
from pathlib import Path
import subprocess
import tempfile
import unittest

DM = Path(__file__).resolve().parents[2]
VK = DM / 'gfx/vk_android'


def section(text, first, end):
    start = text.index(first)
    return text[start:text.index(end, start)]


class PatchPipelines(unittest.TestCase):
    def test_patch_state(self):
        draw = (VK / 'vka_draw.c').read_text()
        pso = (VK / 'vka_pso.c').read_text()
        hle = (DM / 'gfx/nvn/hle_nvn.c').read_text()
        # The fixture supplies shader modules and device capabilities. The actual
        # builders choose stages, fill Vulkan create infos and key the libraries.
        source = r'''
#include <assert.h>
#include <vulkan/vulkan_core.h>
#include "nvn_capture.h"
#include "vka_bind.h"
#include "vka_shlib.h"
#include "vka_pwlist.h"
typedef struct { int32_t patch_size; p_prim_restart restart; } vka_dstate;
typedef struct { uint64_t key; dmsh_vk_entry *e; vka_shlib *lib; } vka_shader;
typedef struct { VkPipelineLayout layout; VkDescriptorSetLayout set0; } vka_layout;
static struct { int shading_rate, tess, depth_bounds, depth_clamp; VkPhysicalDeviceProperties props; } V;
static int enabled = 1, nvn2, warnings;
#define VKA_ENV(name, def) (assert(!strcmp(name, "DM_VK_TESS") && (def) == 1), enabled)
#define VRED_ONCE(...) do { static int seen; if (!seen++) warnings++; } while (0)
#define vka_nvn2() nvn2
#define vka_shader_module(s, variant) ((VkShaderModule)(s))
#define vka_shader_module_id(m) ((uint64_t)(uintptr_t)(m))
#define vka_shader_pin(...) ((void)0)
#define vka_tf_shader(...) 0
#define vka_tf_module(...) VK_NULL_HANDLE
#define vka_shader_vin_module(...) VK_NULL_HANDLE
#define vka_shader_gs_module(...) VK_NULL_HANDLE
#define vka_shader_gs_link_module(...) VK_NULL_HANDLE
#define vka_shader_fout_module(...) VK_NULL_HANDLE
#define vka_shader_spec_module(...) VK_NULL_HANDLE
#define vka_shader_tex_range(...) (-1)
#define vka_shader_tex_module(...) VK_NULL_HANDLE
#define vka_shader_pfb_pick(m, ...) (m)
#define vka_shader_sg_pin(...) 0
#define vka_classic_rp() 0
#define vka_rp_compat(...) VK_NULL_HANDLE
#define VKA_FS_RETYPE VKA_PW_FS_VARIANT_MAX
#define NVN(name, ret, ...) static ret name(__VA_ARGS__)
#define CB(c) (c)
#define cs_op(op, size) ((void)0)
static uint8_t *cmd_alloc(NVNcommandBuffer *c, size_t size) {
    assert(size <= sizeof *c);
    return (uint8_t *)c;
}
'''
        source += section(hle, 'static void put_hdr(', '\n') + '\n'
        source += section(hle, 'static void *rec(NVNcommandBuffer', '// Binding records with arrays')
        source += section(hle, 'NVN(nvnCommandBufferSetPatchSize,', '\n') + '\n'
        source += 'static void replay(vka_dstate *d, const void *a, unsigned op) { switch (op) {\n'
        source += section(draw, 'case OP_PATCH_SIZE:', '\n') + '\ndefault: assert(0); } }\n'
        source += section((VK / 'vka.h').read_text(), 'typedef struct { int variant;', 'int vka_shader_tex_ok')
        source += section(draw, 'static VkPrimitiveTopology topology(', '// ---------- Guest memory')
        source += section(draw, 'static int patch_draw_ok(', 'static void draw_body(')
        source += section(pso, 'static VkShaderStageFlags stage_bit(', 'enum { MAXB')
        source += section(pso, 'typedef struct {\n    VkPipelineShaderStageCreateInfo ss', '// A pstate from calloc')
        source += section(pso, 'static int vkf_int_class(', 'static const char *stage_name(')
        source += section(pso, 'enum { L_VI,', 'static kmap g_lib[')
        source += section(pso, 'static int dyn_part(', '// One try of the probe')
        source += section(pso, 'typedef struct {\n    VkDynamicState dl[NLIB]', '// 1 = both shader parts')
        source += r'''
int main(void) {
    dmsh_vk_header hdr = {0};
    memcpy(hdr.abi, "0123456789ab", sizeof hdr.abi);
    vka_shlib lib = {.h = &hdr};
    dmsh_vk_entry entries[5] = {0};
    vka_shader stages[5], *sh[VKA_NSTAGE] = {0};
    for (int i = 0; i < 5; i++) {
        entries[i].stage = vka_vk_stage(i);
        stages[i] = (vka_shader){i + 1, &entries[i], &lib};
        sh[i] = &stages[i];
    }
    vka_dstate d = {0};
    vka_layout layout = {0};
    pwrec record = {.kind = VKA_PW_GFX, .klen = offsetof(vka_gkey, va), .key = {1, 2, 3, 4, 5}};
    V.tess = 1;
    V.props.limits.maxTessellationPatchSize = 32;
    assert(!patch_draw_ok(&d, sh, 0));  // no recorded size
    prekey saved[3];
    const int counts[] = {1, 3, 4};
    int expand;
    for (int i = 0; i < 3; i++) {
        NVNcommandBuffer cmd;
        nvnCommandBufferSetPatchSize(&cmd, counts[i]);
        op_hdr hdr;
        memcpy(&hdr, &cmd, sizeof hdr);
        uint8_t *payload = (uint8_t *)&cmd + sizeof hdr;
        assert(hdr.op == OP_PATCH_SIZE && hdr.size == 16);
        assert(cap_rec_fields(hdr.op, payload, hdr.size, NULL, NULL));
        assert(!cap_rec_fields(hdr.op, payload, sizeof hdr, NULL, NULL));
        replay(&d, payload, hdr.op);
        assert(patch_draw_ok(&d, sh, 0) && patch_draw_ok(&d, sh, 1));
        vka_gkey k = {.samples = 1};
        key_topology(&k, topology(NVN_DRAW_PRIMITIVE_PATCHES, &expand), &d);
        assert(!expand && k.patch_cp == counts[i] && vka_pw_rec_ok(&record, (uint8_t *)&k));
        pstate p;
        assert(pstate_fill(&p, sh, &layout, &k));
        assert(p.ci.pInputAssemblyState->topology == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
        assert(p.ci.stageCount == 5);
        for (int j = 0; j < 5; j++) {
            assert(p.ci.pStages[j].stage == (1u << j));
            assert(p.ci.pStages[j].module == (VkShaderModule)sh[vka_nvn_stage(j)]);
        }
        const VkPipelineTessellationStateCreateInfo *ts = p.ci.pTessellationState;
        assert(ts && ts->patchControlPoints == counts[i]);
        const VkPipelineTessellationDomainOriginStateCreateInfo *origin = ts->pNext;
        assert(origin && origin->sType == VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO);
        assert(origin->domainOrigin == VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT);
        gpl_parts g;
        gpl_keys(&p, &k, &g);
        assert(g.npre == 4 && g.fs->stage == VK_SHADER_STAGE_FRAGMENT_BIT);
        for (int j = 0; j < i; j++) assert(memcmp(&saved[j], &g.key.pre, sizeof g.key.pre));
        saved[i] = g.key.pre;
        record.key[3] = 0; assert(!vka_pw_rec_ok(&record, (uint8_t *)&k)); record.key[3] = 4;
        k.patch_cp = 0; assert(!vka_pw_rec_ok(&record, (uint8_t *)&k));
    }
    enabled = 0; assert(!patch_draw_ok(&d, sh, 0));
    enabled = 1; V.tess = 0;
    int before = warnings;
    assert(!patch_draw_ok(&d, sh, 0) && !patch_draw_ok(&d, sh, 0) && warnings == before + 1);
    before = warnings;
    V.tess = 1; sh[3] = NULL; assert(!patch_draw_ok(&d, sh, 0)); sh[3] = &stages[3];
    sh[4] = NULL; assert(!patch_draw_ok(&d, sh, 0)); sh[4] = &stages[4];
    assert(warnings == before + 1);
    d.patch_size = 33; assert(!patch_draw_ok(&d, sh, 0));
    d.patch_size = -1; assert(!patch_draw_ok(&d, sh, 0));
    d.patch_size = 4; d.restart.on = 1; assert(!patch_draw_ok(&d, sh, 1) && patch_draw_ok(&d, sh, 0));
    lib.by_abi = 1; assert(!patch_draw_ok(&d, sh, 0));
    lib.by_abi = 0; hdr.abi[0] = 0; assert(!patch_draw_ok(&d, sh, 0));  // a library made before the ABI field
    nvn2 = 1; assert(patch_draw_ok(&d, sh, 0));
    vka_gkey tri = {.samples = 1};
    key_topology(&tri, topology(NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP, &expand), &d);
    assert(tri.topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST && !tri.patch_cp);
    sh[3] = sh[4] = NULL;
    pstate p;
    assert(pstate_fill(&p, sh, &layout, &tri) && !p.ci.pTessellationState);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            fixture = Path(tmp) / 'patch.c'
            fixture.write_text(source)
            exe = fixture.with_suffix('')
            subprocess.run(['cc', '-std=gnu11', '-Werror', '-fsanitize=address,undefined',
                            '-I', VK, '-I', DM / 'third_party/vulkan-headers/include',
                            '-I', DM / 'gfx/nvn', '-I', DM / 'gfx/nvn/include',
                            fixture, DM / 'gfx/nvn/nvn_capture.c', '-o', exe], check=True)
            subprocess.run([exe], check=True)


if __name__ == '__main__':
    unittest.main()
