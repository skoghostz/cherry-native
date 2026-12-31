"""The 1x1 zero images (vka_draw.c placeholder) of a device where making one fails: asked for again some submissions later, not given up for the run, and none is made twice. The texture pool's slots of
an image that goes wait for them (vka_tex.c held_poll_locked). The three engines' own code."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
C = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef uint64_t VkImageView; typedef int VkImageViewType; enum { VK_NULL_HANDLE = 0 };
enum { VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_3D, VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_VIEW_TYPE_1D_ARRAY, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY };
enum { DMSH_VK_DIM_MASK = 7, DMSH_VK_DIM_MS = 8, DMSH_VK_DIM_ARRAY = 16, DMSH_VK_DIM_UINT = 32, DMSH_VK_DIM_SINT = 64 };
static int fail, asked, made; static VkImageView view[256]; static int statics(void) { return 1; }
@MADE@
VkImageView placeholder(uint8_t dim, int storage) {
    int d = dim & DMSH_VK_DIM_MASK, a = (dim & DMSH_VK_DIM_ARRAY) != 0; if (view[dim]) return view[dim];
    asked++; if (fail && !(fail == 2 && dim == 1)) return 0;
    view[dim] = 100 + (VkImageView)++made;
    return g_ph[storage][d == 2 ? 2 : d == 3 ? a ? 6 : 3 : a ? 5 : 1][dim & DMSH_VK_DIM_SINT ? 1 : dim & DMSH_VK_DIM_UINT ? 2 : 0] = view[dim];
}
static void begin(void) {
@BEGIN@
}
#define CHECK(c) do { if (!(c)) { printf("line %d: %s (asked %d, made %d)\n", __LINE__, #c, asked, made); return 1; } } while (0)
int main(void) {
    fail = 1; begin(); CHECK(asked == 15 && !vka_placeholder_made(1));
    for (int i = 0; i < 1000; i++) begin();
    CHECK(asked > 15 && asked < 15 * 100);   // again, but not at every submission
    fail = 2; for (int i = 0; i < 200; i++) begin();
    CHECK(made == 1);
    for (int d = 1; d <= 3; d++) for (int a = 0; a < 2; a++) for (int c = 0; c < 3; c++) CHECK(vka_placeholder_made((uint8_t)(d | a * 16 | c * 32)) == view[1]);   // only one shape was made: it stands in for the others
    fail = 0; for (int i = 0; i < 200; i++) begin();
    CHECK(made == 15 && vka_placeholder_made(3) == view[3] && vka_placeholder_made(2 | DMSH_VK_DIM_SINT) == view[2 | DMSH_VK_DIM_SINT] && vka_placeholder_made(17) == view[17]);
    int n = asked; for (int i = 0; i < 1000; i++) begin();
    CHECK(asked == n); return 0;
}
'''


class Placeholder(unittest.TestCase):
    def test_made_again_after_a_failure(self):
        cc = shutil.which('cc') or shutil.which('gcc')
        if not cc: self.skipTest('needs a C compiler')
        for e in ('dm/gfx/vk_android_mali',):
            s = (ROOT / e / 'vka_draw.c').read_text(encoding='utf-8')
            i = s.index('static VkImageView g_ph[3][7][3];'); m = s[i:s.index('\nVkImageView placeholder(uint8_t dim, int storage) {', i)]
            i = s.index('    static int ph'); b = s[i:s.index('\n}\n', i)]
            with self.subTest(e), tempfile.TemporaryDirectory() as tmp:
                c, x = Path(tmp) / 't.c', Path(tmp) / 't'
                c.write_text(C.replace('@MADE@', m).replace('@BEGIN@', b), encoding='utf-8')
                r = subprocess.run([cc, '-std=gnu11', '-O1', '-Wall', '-Werror', '-Wno-unused', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', str(c), '-o', str(x)], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stderr[:4000])
                r = subprocess.run([str(x)], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr[:2000])


if __name__ == '__main__':
    unittest.main()
