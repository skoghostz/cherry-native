# Resident Evil 4 Remake (0400569027BF4000): graphics and RAM fix guide

Verified on device: no OOM (steady ~3.9 GiB), no black blobs, no ground-strip glitches.

## Graphics
- Enable `DM_VK_GS_BARY=1` (geometry-shader barycentric) with the SPIR-V patcher (`dm/gfx/vk_android/vka_spvpatch.c`).
- Skip the barycentric GS on depth/shadow-only passes (`k->ncolor > 0`).
- Keep `Flat` GS stores for **all 3 vertices**. Optimising to `v == 0` only causes grey/black ground strips.
- Guard the barycentric shader compile against OOM (`.bary_busy` / `.bary_skip` in `vka_pso.c`, `vka_prediction.inc`).
- Do NOT enable `DM_VK_UB_SHADOWS` or `DM_VK_UB_JOIN` (ground strips).
- Keep `DM_VK_VRS=0`, `DM_VK_GPU_FLOOR=0`, `DM_VK_SUBGROUP_PIN=16`.
- Textures / render targets: `DM_VK_IMG_GPU_AVAIL_MB=0`, `DM_VK_IMG_GPU_REDRAWN=1`; 8-lane unrolled edge hash (`nvn_ft_hash.h`, `vka_tex.c`); thread-safe `g_pc_ready` pipeline-cache publication (`vka_pso.c`).
- Upscaler: SGSR 1 (`DM_VK_NDSR=4`), sharpness 0.25.

## RAM
- Keep `DM_VK_UNPLACE_ASYNC=0` and `DM_VK_SPARSE_EAGER_MAP=0`.
- `DM_VK_RAM_BUDGET_MB=3600` (normal devices), `5600` (Snapdragon 8 Elite+).
- `LayerGuard`: cap compiler workers to 1 when memory pressure >= 0.85.
- Profiles: handheld 30 fps with `ram_saver` strong (default); dock 1080p 60 fps with `tex_detail=0` on 8 Elite+.
