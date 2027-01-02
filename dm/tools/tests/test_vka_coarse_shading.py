"""NVN2's coarse shading (nvn_obj.h shading_st, hle_nvn.c, vka_draw.c OP_BIND_STATE; Asterwake b7f8a738): what a game's calls make of the rate"""
import pathlib, subprocess, tempfile, unittest
GFX = pathlib.Path(__file__).resolve().parents[2] / 'gfx'


class CoarseShading(unittest.TestCase):
    def test_rate(self):
        obj = (GFX / 'nvn' / 'nvn_obj.h').read_text(); hle = (GFX / 'nvn' / 'hle_nvn.c').read_text(); draw = (GFX / 'vk_android' / 'vka_draw.c').read_text()
        a = obj.index('typedef struct { int32_t kind; uint8_t bytes[0x18]; } p_bind_state;'); b = obj.index('\n}', obj.index('static inline unsigned nvn_coarse_rate')) + 3
        code = """#include <assert.h>
#include <stdint.h>
#include <string.h>
typedef struct { int x; } NVNcommandBuffer; typedef struct { int x; } NVNtexture; typedef struct { int x; } NVNtextureView;
""" + obj[a:b] + """typedef struct { shading_st shading; } vka_dstate;
static vka_dstate D, *d = &D; static int refused;
#define NVN_NOPROTO(name, ret, ...) static ret name(__VA_ARGS__)
#define ONCE_LOG(...) (refused++)
#define LOG(...) (refused++)
static void bind_state(NVNcommandBuffer *c, int kind, const void *st, size_t n) {
    p_bind_state r = {.kind = kind}, *b = &r; (void)c; assert(n <= sizeof r.bytes); memcpy(r.bytes, st, n);
    switch (b->kind) {
""" + draw[draw.index('        case BIND_RATE_PALETTE:'):draw.index('\n', draw.index('        case BIND_RATE_IMAGE:')) + 1] + """    }
}
static void vka_dstate_reset(vka_dstate *s) { memset(s, 0, sizeof *s); s->shading.mode = 1; }
"""
        assert 'd->shading.mode = 1' in draw[draw.index('void vka_dstate_reset'):][:200]
        a = hle.index('NVN_NOPROTO(nvnCommandBufferShadingRateImagePalette'); code += hle[a:hle.index('\n}', hle.index('NVN_NOPROTO(nvnCommandBufferBindShadingRateImage', a)) + 3]
        code += MAIN.replace('vka_dstate_reset(&d)', 'vka_dstate_reset(d)').replace('d.shading', 'd->shading').replace('(NVNtexture *)&d', '(NVNtexture *)d')
        with tempfile.TemporaryDirectory() as tmp:
            p = pathlib.Path(tmp); (p / 't.c').write_text(code)
            subprocess.run(['clang', '-Wall', '-Werror', '-Wno-unused-function', '-g', '-fsanitize=address,undefined', '-o', str(p / 't'), str(p / 't.c')], check=True)
            subprocess.run([str(p / 't')], check=True)


MAIN = r"""
int main(void) {
    NVNcommandBuffer *c = NULL; NVNtexture *image = (NVNtexture *)&d;
    static const uint8_t want[16] = {[6] = 0x01, [7] = 0x10, [8] = 0x11, [9] = 0x12, [10] = 0x21, [11] = 0x22};   // log2 width | log2 height << 4
    vka_dstate_reset(&d); assert(!nvn_coarse_rate(&d.shading));
    for (uint32_t r = 0; r < 16; r++) { nvnCommandBufferShadingRateImagePalette(c, 0, 1, &r); assert(nvn_coarse_rate(&d.shading) == want[r]); }
    uint32_t p[16] = {11, 6, 7, 8, 9, 10, 11, 5, 4, 3}, one = 8;
    nvnCommandBufferShadingRateImagePalette(c, 0, 10, p);
    assert(d.shading.pal.rate[0] == 0x5ba9876b && d.shading.pal.rate[1] == 0x55555534 && nvn_coarse_rate(&d.shading) == 0x22);
    nvnCommandBufferShadingRateImagePalette(c, 3, 1, &one); assert(nvn_coarse_rate(&d.shading) == 0x22);   // another viewport's
    nvnCommandBufferBindShadingRateImage(c, image, NULL); assert(!nvn_coarse_rate(&d.shading));
    nvnCommandBufferBindShadingRateImage(c, NULL, NULL); assert(nvn_coarse_rate(&d.shading) == 0x22);
    nvnCommandBufferSetShadingRatePaletteMode(c, 2); assert(!nvn_coarse_rate(&d.shading));
    nvnCommandBufferSetShadingRatePaletteMode(c, 1); assert(nvn_coarse_rate(&d.shading) == 0x22);
    nvnCommandBufferShadingRateImagePalette(c, 0, 0, p); assert(!nvn_coarse_rate(&d.shading));   // entries left out: one run per pixel
    nvnCommandBufferShadingRateImagePalette(c, 0, 1, p); nvnCommandBufferShadingRateImagePalette(c, 0, 0, NULL); assert(!nvn_coarse_rate(&d.shading));
    nvnCommandBufferShadingRateImagePalette(c, 16, 1, p); nvnCommandBufferShadingRateImagePalette(c, 0, 17, p); nvnCommandBufferShadingRateImagePalette(c, 0, -1, p);
    assert(refused == 3 && !d.shading.pal.on);
}
"""

if __name__ == '__main__':
    unittest.main()
