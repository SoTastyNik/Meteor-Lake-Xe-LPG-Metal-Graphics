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
/* Stage 4.1: the same quad with the texture only in one slot of the plugin's bindless heap (iris patched: the heap,
 * Bindless Surface State Base Address, residency), sampled by a fragment shader through the handle slot * 64 - the
 * path WindowServer's heap shaders take. 0 on success, a negative step number on failure (-6 no such slot). */
int nmxi_heap_test(struct nmxi *n, unsigned w, unsigned h, uint32_t slot, unsigned *bad_pixels, uint64_t *gpu_wait_ns);
/* the heap's slots: 0 when this iris has none */
uint32_t nmxi_heap_slots(struct nmxi *n);
/* Stage 3: one SPIR-V module from the Metal plugin's translator (Vulkan binding map, set 0) through spirv_to_nir,
 * the translator's bindings turned into Gallium slots, and iris (which compiles it with brw). which: 0 vertex,
 * 1 fragment, 2 kernel. info: the entry point and what it uses. 0 on success, a negative step number on failure. */
int nmxi_compile_spirv(struct nmxi *n, const uint32_t *words, size_t nwords, int which, char *info, size_t infolen);

/* What a translated shader binds, in Gallium slots (highest slot + 1), and its interface. */
struct nmxi_shader_use {
   unsigned ubos, ssbos, textures, samplers, images;
   unsigned heap;                  /* accesses to the plugin's bindless heap (set 2) */
   uint64_t inputs, outputs;       /* inputs_read / outputs_written */
   int rc;                         /* 0, or the negative step that failed (-5: refused, it uses the heap) */
};
#define NMXI_SHADER_NO_HEAP 1u     /* refuse a shader that uses the heap, before it is compiled */
/* Stage 3.5: as nmxi_compile_spirv, but the shader is kept: the pipe_context vs/fs/compute state, or NULL */
void *nmxi_spirv_shader(struct nmxi *n, const uint32_t *words, size_t nwords, int which, unsigned flags,
                        char *info, size_t infolen, struct nmxi_shader_use *use);
void nmxi_delete_shader(struct nmxi *n, void *shader, int which);

/* Stage 3.5, the go/no-go benchmark: CPU per draw for a CoreAnimation-like frame through iris (passes, draws, the
 * per-draw buffer uploads and state changes of CA) with WindowServer's own shaders. The vertex data is zero, so every
 * triangle is degenerate: the GPU rasterises nothing and reads no bindless heap, and the numbers are the CPU's. */
struct nmxi_bench;
struct nmxi_bench_frame {
   uint64_t encode_ns;       /* wall time from the first pass to the last draw */
   uint64_t encode_cpu_ns;   /* this thread's CPU time over the same span */
   uint64_t flush_ns;        /* ctx->flush: the batch to the kernel */
   uint64_t wait_ns;         /* the fence: submission to completion */
   unsigned draws, passes, pipeline_changes;
};
struct nmxi_bench *nmxi_bench_create(struct nmxi *n, unsigned w, unsigned h,
                                     void *const *vs, const struct nmxi_shader_use *vs_use, unsigned nvs,
                                     void *const *fs, const struct nmxi_shader_use *fs_use, unsigned nfs);
/* one frame: passes render passes, draws draws; vary 0 binds everything once (the floor), 1 does CA's per-draw work */
int nmxi_bench_frame(struct nmxi_bench *b, unsigned passes, unsigned draws, int vary, struct nmxi_bench_frame *out);
void nmxi_bench_destroy(struct nmxi_bench *b);

void nmxi_close(struct nmxi *n);

#ifdef __cplusplus
}
#endif

#endif
