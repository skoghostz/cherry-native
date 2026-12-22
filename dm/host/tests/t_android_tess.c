// vka_tess.h: the domain, spacing and winding of an NVN2 patch draw, from the control sections of its evaluation and control programs
#include <assert.h>
#include <stdio.h>
#include "../../gfx/vk_android/vka_tess.h"

// The record at control +0x58: primitive, spacing, point mode, winding (GL enums), then which of the four the stage declares
static uint16_t decl(uint32_t prim, uint32_t space, uint32_t point, uint32_t order, uint32_t p, uint32_t s, uint32_t m, uint32_t o) {
    uint8_t c[0xd8] = {0}; uint32_t r[8] = {prim, space, point, order, p, s, m, o};
    memcpy(c + 0x58, r, sizeof r);
    return vka_tess_decl(c, sizeof c);
}

int main(void) {
    // The Witcher 3's terrain: the evaluation program declares quads, the control program quads, fractional even spacing and clockwise order
    uint16_t domain = decl(0x0007, 0x0202, 0, 0x0901, 1, 0, 0, 0), hull = decl(0x0007, 0x8e7c, 0, 0x0900, 1, 1, 0, 1);
    assert(vka_tess_mode(domain, hull) == (VKA_TESS_NV2 | VKA_TESS_QUADS | 0x04 | VKA_TESS_CW));
    assert(vka_tess_mode_valid(vka_tess_mode(domain, hull)));
    // No section for the evaluation stage (read at the wrong place of the program's list): the module keeps its own modes, which are triangles
    assert(vka_tess_decl(NULL, 0) == 0 && vka_tess_mode(0, hull) == 0);
    // A section too short to hold the record, and one whose primitive is none of the three
    uint8_t c[0x78] = {0};
    assert(vka_tess_decl(c, 0x77) == 0 && decl(0x1234, 0, 0, 0, 1, 0, 0, 0) == 0);
    // Neither stage declares anything
    assert(vka_tess_mode(decl(0, 0, 0, 0, 0, 0, 0, 0), decl(0, 0, 0, 0, 0, 0, 0, 0)) == 0);
    puts("t_android_tess: ok");
    return 0;
}
