// SPDX-License-Identifier: MIT
// BCn texture CPU decoding bridge for Mali staging
#include "vka_bc_dec.h"
#include "bc_decoder.h"
#include <vector>
#include <cstddef>
#include <cstdint>

extern "C" int vka_bc_is_bcn(int nvn_format) {
    switch (nvn_format) {
    case 0x41: case 0x42: case 0x45: case 0x46: // BC1
    case 0x43: case 0x47:                         // BC2
    case 0x44: case 0x48:                         // BC3
    case 0x49: case 0x4A:                         // BC4
    case 0x4B: case 0x4C:                         // BC5
    case 0x4F: case 0x50:                         // BC6H
    case 0x4D: case 0x4E:                         // BC7
        return 1;
    default:
        return 0;
    }
}

extern "C" int vka_bc_is_srgb(int nvn_format) {
    switch (nvn_format) {
    case 0x45: case 0x46: // BC1 sRGB
    case 0x47:             // BC2 sRGB
    case 0x48:             // BC3 sRGB
    case 0x4E:             // BC7 sRGB
        return 1;
    default:
        return 0;
    }
}

extern "C" int vka_bc_dst_bpp(int nvn_format) {
    switch (nvn_format) {
    case 0x4F: case 0x50:
        return 8; // VK_FORMAT_R16G16B16A16_SFLOAT (RGBA16F)
    case 0x41: case 0x42: case 0x45: case 0x46:
    case 0x43: case 0x47:
    case 0x44: case 0x48:
    case 0x49: case 0x4A:
    case 0x4B: case 0x4C:
    case 0x4D: case 0x4E:
        return 4; // VK_FORMAT_R8G8B8A8_UNORM / SRGB
    default:
        return 0;
    }
}

extern "C" int vka_bc_decode(int nvn_format, const uint8_t *src, uint8_t *dst, uint32_t width, uint32_t height) {
    if (!vka_bc_is_bcn(nvn_format) || !dst || width == 0 || height == 0) return -1;

    const uint32_t grid_w = (width + 3) / 4;
    const uint32_t grid_h = (height + 3) / 4;
    const uint64_t pixels = (uint64_t)width * height;

    if (!src) {
        // Fallback neutral gray (0.5)
        if (nvn_format == 0x4F || nvn_format == 0x50) {
            uint16_t *f16 = reinterpret_cast<uint16_t *>(dst);
            for (uint64_t i = 0; i < pixels; ++i) {
                f16[i * 4 + 0] = 0x3800; // 0.5f in FP16
                f16[i * 4 + 1] = 0x3800;
                f16[i * 4 + 2] = 0x3800;
                f16[i * 4 + 3] = 0x3C00; // 1.0f in FP16
            }
        } else {
            for (uint64_t i = 0; i < pixels; ++i) {
                dst[i * 4 + 0] = 0x80;
                dst[i * 4 + 1] = 0x80;
                dst[i * 4 + 2] = 0x80;
                dst[i * 4 + 3] = 0xFF;
            }
        }
        return 0;
    }

    uint32_t block_bytes = 16;
    bool is_bc1 = false, is_bc2 = false, is_bc3 = false, is_bc4 = false, is_bc5 = false, is_bc6 = false, is_bc7 = false;
    bool is_signed = false;

    switch (nvn_format) {
    case 0x41: case 0x42: case 0x45: case 0x46:
        is_bc1 = true; block_bytes = 8; break;
    case 0x43: case 0x47:
        is_bc2 = true; block_bytes = 16; break;
    case 0x44: case 0x48:
        is_bc3 = true; block_bytes = 16; break;
    case 0x49:
        is_bc4 = true; block_bytes = 8; is_signed = false; break;
    case 0x4A:
        is_bc4 = true; block_bytes = 8; is_signed = true; break;
    case 0x4B:
        is_bc5 = true; block_bytes = 16; is_signed = false; break;
    case 0x4C:
        is_bc5 = true; block_bytes = 16; is_signed = true; break;
    case 0x4F:
        is_bc6 = true; block_bytes = 16; is_signed = true; break;
    case 0x50:
        is_bc6 = true; block_bytes = 16; is_signed = false; break;
    case 0x4D: case 0x4E:
        is_bc7 = true; block_bytes = 16; break;
    default:
        return -1;
    }

    if (is_bc4) {
        std::vector<uint8_t> narrow(pixels, 0);
        for (uint32_t by = 0; by < grid_h; ++by) {
            for (uint32_t bx = 0; bx < grid_w; ++bx) {
                const uint8_t *block_src = src + (uint64_t{by} * grid_w + bx) * block_bytes;
                const uint32_t px = bx * 4;
                const uint32_t py = by * 4;
                uint8_t *block_dst = narrow.data() + (uint64_t{py} * width + px);
                bcn::DecodeBc4(block_src, block_dst, px, py, width, height, is_signed);
            }
        }
        for (uint64_t i = 0; i < pixels; ++i) {
            uint8_t v = narrow[i];
            dst[i * 4 + 0] = v;
            dst[i * 4 + 1] = 0;
            dst[i * 4 + 2] = 0;
            dst[i * 4 + 3] = is_signed ? 127 : 255;   // CHERRY (#71): 1.0 in RGBA8_SNORM
        }
    } else if (is_bc5) {
        std::vector<uint8_t> narrow(pixels * 2, 0);
        for (uint32_t by = 0; by < grid_h; ++by) {
            for (uint32_t bx = 0; bx < grid_w; ++bx) {
                const uint8_t *block_src = src + (uint64_t{by} * grid_w + bx) * block_bytes;
                const uint32_t px = bx * 4;
                const uint32_t py = by * 4;
                uint8_t *block_dst = narrow.data() + (uint64_t{py} * width + px) * 2;
                bcn::DecodeBc5(block_src, block_dst, px, py, width, height, is_signed);
            }
        }
        for (uint64_t i = 0; i < pixels; ++i) {
            dst[i * 4 + 0] = narrow[i * 2 + 0];
            dst[i * 4 + 1] = narrow[i * 2 + 1];
            dst[i * 4 + 2] = 0;
            dst[i * 4 + 3] = is_signed ? 127 : 255;
        }
    } else if (is_bc6) {
        for (uint32_t by = 0; by < grid_h; ++by) {
            for (uint32_t bx = 0; bx < grid_w; ++bx) {
                const uint8_t *block_src = src + (uint64_t{by} * grid_w + bx) * block_bytes;
                const uint32_t px = bx * 4;
                const uint32_t py = by * 4;
                uint8_t *block_dst = dst + (uint64_t{py} * width + px) * 8;
                bcn::DecodeBc6(block_src, block_dst, px, py, width, height, is_signed);
            }
        }
    } else {
        for (uint32_t by = 0; by < grid_h; ++by) {
            for (uint32_t bx = 0; bx < grid_w; ++bx) {
                const uint8_t *block_src = src + (uint64_t{by} * grid_w + bx) * block_bytes;
                const uint32_t px = bx * 4;
                const uint32_t py = by * 4;
                uint8_t *block_dst = dst + (uint64_t{py} * width + px) * 4;
                if (is_bc1) {
                    bcn::DecodeBc1(block_src, block_dst, px, py, width, height);
                } else if (is_bc2) {
                    bcn::DecodeBc2(block_src, block_dst, px, py, width, height);
                } else if (is_bc3) {
                    bcn::DecodeBc3(block_src, block_dst, px, py, width, height);
                } else if (is_bc7) {
                    bcn::DecodeBc7(block_src, block_dst, px, py, width, height);
                }
            }
        }
    }
    return 0;
}

extern "C" int vka_bc_decode_alias(int nvn_format, const uint8_t *src, uint8_t *dst,
                                       uint32_t width, uint32_t height, int dst_snorm) {
    int rc = vka_bc_decode(nvn_format, src, dst, width, height);
    if (rc || !src) return rc;
    const uint64_t pixels = (uint64_t)width * height;
    if (nvn_format == 0x41 || nvn_format == 0x45) {
        // Legacy DecodeBc1 sets A=0 on 1-bit transparent BC1 blocks; opaque BC1_RGB formats match Khronos/GPU A=255.
        for (uint64_t i = 0; i < pixels; ++i) dst[i * 4 + 3] = 255;
    } else if (dst_snorm && (nvn_format == 0x4A || nvn_format == 0x4C)) {
        // R8G8B8A8_SNORM expects +127 (0x7f) in alpha rather than unsigned 0xff (-1.0 in two's complement).
        for (uint64_t i = 0; i < pixels; ++i) dst[i * 4 + 3] = 127;
    }
    return 0;
}
