/*
 * NullMoth / MateBook 14 (option B1): the Metal plugin's future backend on Gallium's iris driver, without the Vulkan
 * API in between. Stage 1 is a skeleton: open the GPU through iris, clear a render target on it, wait, read back.
 * SPDX-License-Identifier: MIT
 */
#ifndef NMXI_H
#define NMXI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nmxi;

/* iris on an open DRM render node (the NullMoth kexts provide /dev/dri/renderD128); NULL if iris refuses it */
struct nmxi *nmxi_open(int drm_fd);
/* the screen's name, e.g. "Mesa Intel(R) Arc(tm) Graphics (MTL)" */
const char *nmxi_device_name(struct nmxi *n);
/* Clears a w x h BGRA8 render target to rgba on the GPU, waits for it and reads back the centre pixel as 0xAARRGGBB.
 * gpu_wait_ns: from the flush to the fence signalling. 0 on success, a negative step number on failure. */
int nmxi_clear_test(struct nmxi *n, unsigned w, unsigned h, const float rgba[4], uint32_t *pixel, uint64_t *gpu_wait_ns);
/* Stage 2: the draw path. A 2x1 texture (left texel red, right blue) drawn onto a w x h BGRA8 target as a textured
 * quad (Gallium's pass-through vertex shader and texturing fragment shader, compiled through NIR by brw), read back
 * whole. bad_pixels: pixels that are not red left of the middle or blue right of it (one column at the seam is not
 * checked). 0 on success, a negative step number on failure. */
int nmxi_draw_test(struct nmxi *n, unsigned w, unsigned h, unsigned *bad_pixels, uint64_t *gpu_wait_ns);
/* Stage 3: one SPIR-V module from the Metal plugin's translator (Vulkan binding map, set 0) through spirv_to_nir,
 * the translator's bindings turned into Gallium slots, and iris (which compiles it with brw). which: 0 vertex,
 * 1 fragment, 2 kernel. info: the entry point and what it uses. 0 on success, a negative step number on failure. */
int nmxi_compile_spirv(struct nmxi *n, const uint32_t *words, size_t nwords, int which, char *info, size_t infolen);
void nmxi_close(struct nmxi *n);

#ifdef __cplusplus
}
#endif

#endif
