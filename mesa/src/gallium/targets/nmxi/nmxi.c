/*
 * NullMoth / MateBook 14 (option B1), stage 1: iris opened directly - no Gallium frontend, no pipe-loader - with the
 * driconf options pipe-loader would give it (gallium's and iris's own, defaults: this build has no xmlconfig).
 * SPDX-License-Identifier: MIT
 */
#include "nmxi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/driconf.h"
#include "util/macros.h"
#include "util/os_time.h"
#include "util/box.h"
#include "util/u_inlines.h"
#include "util/xmlconfig.h"
#include "util/u_draw.h"
#include "util/u_sampler.h"
#include "util/u_simple_shaders.h"
#include "pipe/p_shader_tokens.h"
#include "iris/drm/iris_drm_public.h"

#define NMXI_EXPORT __attribute__((visibility("default")))
/* every step on stderr (unbuffered): v97_1's first run on the Mac crashed before any buffered output reached the file */
#define STEP(...) fprintf(stderr, "nmxi: " __VA_ARGS__)

static const driOptionDescription nmxi_driconf[] = {
#include "pipe-loader/driinfo_gallium.h"
#include "iris/driinfo_iris.h"
};

struct nmxi {
   driOptionCache info, options;
   struct pipe_screen *screen;
   struct pipe_context *ctx;
};

NMXI_EXPORT struct nmxi *
nmxi_open(int drm_fd)
{
   struct nmxi *n = calloc(1, sizeof(*n));
   if (!n)
      return NULL;
   STEP("driconf: %u options\n", (unsigned)ARRAY_SIZE(nmxi_driconf));
   driParseOptionInfo(&n->info, nmxi_driconf, ARRAY_SIZE(nmxi_driconf));
   driParseConfigFiles(&n->options, &n->info, &(driConfigFileParseParams) { .driverName = "iris" });
   const struct pipe_screen_config config = { .options = &n->options, .options_info = &n->info };
   STEP("iris_drm_screen_create(fd %d)\n", drm_fd);
   n->screen = iris_drm_screen_create(drm_fd, &config);
   STEP("screen %p\n", (void *)n->screen);
   if (n->screen) {
      STEP("context_create\n");
      n->ctx = n->screen->context_create(n->screen, NULL, 0);
      STEP("context %p\n", (void *)n->ctx);
   }
   if (!n->ctx) {
      nmxi_close(n);
      return NULL;
   }
   return n;
}

NMXI_EXPORT const char *
nmxi_device_name(struct nmxi *n)
{
   return n && n->screen ? n->screen->get_name(n->screen) : "";
}

NMXI_EXPORT int
nmxi_clear_test(struct nmxi *n, unsigned w, unsigned h, const float rgba[4], uint32_t *pixel, uint64_t *gpu_wait_ns)
{
   if (!n || !n->ctx || !w || !h)
      return -1;
   const struct pipe_resource templ = {
      .target = PIPE_TEXTURE_2D,
      .format = PIPE_FORMAT_B8G8R8A8_UNORM,
      .width0 = w, .height0 = h, .depth0 = 1, .array_size = 1,
      .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
      .usage = PIPE_USAGE_DEFAULT,
   };
   STEP("resource_create %ux%u\n", w, h);
   struct pipe_resource *res = n->screen->resource_create(n->screen, &templ);
   if (!res)
      return -2;

   /* BGRA8 in memory: B, G, R, A */
   uint8_t packed[4];
   for (int i = 0; i < 4; i++) {
      float c = rgba[i] < 0 ? 0 : rgba[i] > 1 ? 1 : rgba[i];
      packed[i == 3 ? 3 : 2 - i] = (uint8_t)(c * 255.0f + 0.5f);
   }
   struct pipe_box box;
   u_box_2d(0, 0, w, h, &box);
   STEP("clear_texture\n");
   n->ctx->clear_texture(n->ctx, res, 0, &box, packed);
   STEP("flush\n");

   struct pipe_fence_handle *fence = NULL;
   const int64_t t0 = os_time_get_nano();
   n->ctx->flush(n->ctx, &fence, 0);
   const bool done = fence && n->screen->fence_finish(n->screen, NULL, fence, OS_TIMEOUT_INFINITE);
   if (gpu_wait_ns)
      *gpu_wait_ns = (uint64_t)(os_time_get_nano() - t0);
   n->screen->fence_reference(n->screen, &fence, NULL);
   if (!done) {
      pipe_resource_reference(&res, NULL);
      return -3;
   }

   struct pipe_transfer *xfer = NULL;
   struct pipe_box one;
   u_box_2d(w / 2, h / 2, 1, 1, &one);
   STEP("fence %s, texture_map\n", done ? "signalled" : "NOT signalled");
   const uint8_t *p = n->ctx->texture_map(n->ctx, res, 0, PIPE_MAP_READ, &one, &xfer);
   if (!p) {
      pipe_resource_reference(&res, NULL);
      return -4;
   }
   if (pixel)
      *pixel = (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
   n->ctx->texture_unmap(n->ctx, xfer);
   pipe_resource_reference(&res, NULL);
   return 0;
}

/* the NullMoth heap in iris (iris_context.c), and the fragment shader that samples a heap slot (nmxi_spirv.c) */
uint32_t iris_nmx_heap_slots(struct pipe_screen *pscreen);
bool iris_nmx_heap_set(struct pipe_context *ctx, uint32_t slot, struct pipe_sampler_view *view);
void iris_nmx_heap_use(struct pipe_context *ctx, bool compute);
void *nmxi_heap_fs(struct pipe_context *ctx, uint32_t slot);

/* stage 2's textured quad; heap_slot >= 0: the texture only through that slot of the bindless heap (stage 4.1) */
static int
nmxi_quad(struct nmxi *n, unsigned w, unsigned h, int heap_slot, unsigned *bad_pixels, uint64_t *gpu_wait_ns)
{
   if (!n || !n->ctx || w < 4 || h < 1)
      return -1;
   if (heap_slot >= 0 && (uint32_t)heap_slot >= iris_nmx_heap_slots(n->screen))
      return -7;
   struct pipe_context *ctx = n->ctx;
   struct pipe_screen *screen = n->screen;
   int rc = 0;

   /* the texture: 2x1 BGRA8, left texel red, right texel blue (B, G, R, A in memory) */
   const struct pipe_resource src_templ = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM,
      .width0 = 2, .height0 = 1, .depth0 = 1, .array_size = 1,
      .bind = PIPE_BIND_SAMPLER_VIEW, .usage = PIPE_USAGE_DEFAULT,
   };
   const struct pipe_resource rt_templ = {
      .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM,
      .width0 = w, .height0 = h, .depth0 = 1, .array_size = 1,
      .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW, .usage = PIPE_USAGE_DEFAULT,
   };
   STEP("draw: textures\n");
   struct pipe_resource *src = screen->resource_create(screen, &src_templ);
   struct pipe_resource *rt = screen->resource_create(screen, &rt_templ);
   if (!src || !rt) {
      rc = -2;
      goto out_res;
   }
   static const uint8_t texels[8] = { 0, 0, 255, 255,   255, 0, 0, 255 };
   struct pipe_box box;
   u_box_2d(0, 0, 2, 1, &box);
   ctx->texture_subdata(ctx, src, 0, PIPE_MAP_WRITE, &box, texels, sizeof texels, 0);

   /* a quad over the whole target: clip-space position and texture coordinate per vertex (triangle strip) */
   static const float verts[4][2][4] = {
      { { -1, -1, 0, 1 }, { 0, 1, 0, 1 } },
      { {  1, -1, 0, 1 }, { 1, 1, 0, 1 } },
      { { -1,  1, 0, 1 }, { 0, 0, 0, 1 } },
      { {  1,  1, 0, 1 }, { 1, 0, 0, 1 } },
   };
   STEP("draw: vertex buffer, shaders, state\n");
   struct pipe_resource *vbuf = pipe_buffer_create_with_data(ctx, PIPE_BIND_VERTEX_BUFFER, PIPE_USAGE_IMMUTABLE,
                                                             sizeof verts, verts);
   const enum tgsi_semantic names[2] = { TGSI_SEMANTIC_POSITION, TGSI_SEMANTIC_GENERIC };
   const unsigned indexes[2] = { 0, 0 };
   void *vs = util_make_vertex_passthrough_shader(ctx, 2, names, indexes, false);
   void *fs = heap_slot >= 0 ? nmxi_heap_fs(ctx, (uint32_t)heap_slot) :
              util_make_fragment_tex_shader(ctx, TGSI_TEXTURE_2D, TGSI_RETURN_TYPE_FLOAT, TGSI_RETURN_TYPE_FLOAT,
                                            false, false);
   STEP("draw: shaders vs %p fs %p\n", vs, fs);
   if (!vbuf || !vs || !fs) {
      rc = -3;
      goto out_shaders;
   }

   struct pipe_blend_state blend = { 0 };
   blend.rt[0].colormask = PIPE_MASK_RGBA;
   void *blend_cso = ctx->create_blend_state(ctx, &blend);
   struct pipe_rasterizer_state rast = { 0 };
   rast.half_pixel_center = 1;
   rast.bottom_edge_rule = 1;
   rast.cull_face = PIPE_FACE_NONE;
   rast.fill_front = rast.fill_back = PIPE_POLYGON_MODE_FILL;
   rast.depth_clip_near = rast.depth_clip_far = 1;
   void *rast_cso = ctx->create_rasterizer_state(ctx, &rast);
   struct pipe_depth_stencil_alpha_state dsa = { 0 };
   void *dsa_cso = ctx->create_depth_stencil_alpha_state(ctx, &dsa);
   struct pipe_sampler_state samp = { 0 };
   samp.wrap_s = samp.wrap_t = samp.wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   samp.min_img_filter = samp.mag_img_filter = PIPE_TEX_FILTER_NEAREST;
   samp.min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
   void *samp_cso = ctx->create_sampler_state(ctx, &samp);
   const struct pipe_vertex_element ve[2] = {
      { .src_offset = 0, .vertex_buffer_index = 0, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32 },
      { .src_offset = 16, .vertex_buffer_index = 0, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32 },
   };
   void *ve_cso = ctx->create_vertex_elements_state(ctx, 2, ve);
   struct pipe_sampler_view view_templ;
   u_sampler_view_default_template(&view_templ, src, src->format);
   struct pipe_sampler_view *view = ctx->create_sampler_view(ctx, src, &view_templ);

   struct pipe_framebuffer_state fb = { 0 };
   fb.width = w;
   fb.height = h;
   fb.nr_cbufs = 1;
   fb.cbufs[0].texture = rt;
   fb.cbufs[0].format = rt->format;
   const struct pipe_viewport_state vp = {
      .scale = { w / 2.0f, h / 2.0f, 1.0f },
      .translate = { w / 2.0f, h / 2.0f, 0.0f },
   };

   ctx->bind_vs_state(ctx, vs);
   ctx->bind_fs_state(ctx, fs);
   ctx->bind_blend_state(ctx, blend_cso);
   ctx->bind_rasterizer_state(ctx, rast_cso);
   ctx->bind_depth_stencil_alpha_state(ctx, dsa_cso);
   ctx->bind_sampler_states(ctx, MESA_SHADER_FRAGMENT, 0, 1, &samp_cso);
   if (heap_slot < 0) {
      ctx->set_sampler_views(ctx, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
   } else {
      /* not in the binding table at all: the heap alone has to make it resident */
      STEP("draw: heap slot %d (handle 0x%x)\n", heap_slot, (unsigned)heap_slot * 64);
      if (!iris_nmx_heap_set(ctx, (uint32_t)heap_slot, view))
         rc = -6;
   }
   ctx->bind_vertex_elements_state(ctx, ve_cso);
   /* set_vertex_buffers takes over the reference it is given: hand it one of its own */
   struct pipe_vertex_buffer vb = { .is_user_buffer = false, .buffer_offset = 0 };
   pipe_resource_reference(&vb.buffer.resource, vbuf);
   ctx->set_vertex_buffers(ctx, 1, &vb);
   ctx->set_framebuffer_state(ctx, &fb);
   ctx->set_viewport_states(ctx, 0, 1, &vp);

   if (heap_slot >= 0)
      iris_nmx_heap_use(ctx, false);   /* the start of the pass */
   STEP("draw: draw_vbo (triangle strip, 4 vertices)\n");
   if (!rc)
      util_draw_arrays(ctx, MESA_PRIM_TRIANGLE_STRIP, 0, 4);

   struct pipe_fence_handle *fence = NULL;
   const int64_t t0 = os_time_get_nano();
   STEP("draw: flush\n");
   ctx->flush(ctx, &fence, 0);
   const bool done = fence && screen->fence_finish(screen, NULL, fence, OS_TIMEOUT_INFINITE);
   if (gpu_wait_ns)
      *gpu_wait_ns = (uint64_t)(os_time_get_nano() - t0);
   screen->fence_reference(screen, &fence, NULL);
   STEP("draw: fence %s\n", done ? "signalled" : "NOT signalled");

   if (rc) {
      /* the draw never happened */
   } else if (!done) {
      rc = -4;
   } else {
      struct pipe_transfer *xfer = NULL;
      struct pipe_box all;
      u_box_2d(0, 0, w, h, &all);
      const uint8_t *p = ctx->texture_map(ctx, rt, 0, PIPE_MAP_READ, &all, &xfer);
      if (!p) {
         rc = -5;
      } else {
         unsigned bad = 0;
         for (unsigned y = 0; y < h; y++) {
            const uint32_t *row = (const uint32_t *)(p + (size_t)y * xfer->stride);
            for (unsigned x = 0; x < w; x++) {
               if (x == w / 2 || x + 1 == w / 2)
                  continue;   /* the seam: nearest filtering may land either way */
               const uint32_t want = x < w / 2 ? 0xFFFF0000u : 0xFF0000FFu;   /* 0xAARRGGBB */
               if (row[x] != want) {
                  if (bad < 4)
                     STEP("draw: pixel (%u,%u) 0x%08X, expected 0x%08X\n", x, y, row[x], want);
                  bad++;
               }
            }
         }
         if (bad_pixels)
            *bad_pixels = bad;
         ctx->texture_unmap(ctx, xfer);
      }
   }

   /* unbind before deleting */
   ctx->set_framebuffer_state(ctx, &(struct pipe_framebuffer_state) { 0 });
   ctx->set_sampler_views(ctx, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL);
   if (heap_slot >= 0)
      iris_nmx_heap_set(ctx, (uint32_t)heap_slot, NULL);   /* before the view goes */
   ctx->set_vertex_buffers(ctx, 0, NULL);
   ctx->bind_vs_state(ctx, NULL);
   ctx->bind_fs_state(ctx, NULL);
   ctx->sampler_view_release(ctx, view);
   ctx->delete_vertex_elements_state(ctx, ve_cso);
   ctx->delete_sampler_state(ctx, samp_cso);
   ctx->delete_depth_stencil_alpha_state(ctx, dsa_cso);
   ctx->delete_rasterizer_state(ctx, rast_cso);
   ctx->delete_blend_state(ctx, blend_cso);
out_shaders:
   if (vs)
      ctx->delete_vs_state(ctx, vs);
   if (fs)
      ctx->delete_fs_state(ctx, fs);
   pipe_resource_reference(&vbuf, NULL);
out_res:
   pipe_resource_reference(&src, NULL);
   pipe_resource_reference(&rt, NULL);
   return rc;
}

NMXI_EXPORT int
nmxi_draw_test(struct nmxi *n, unsigned w, unsigned h, unsigned *bad_pixels, uint64_t *gpu_wait_ns)
{
   return nmxi_quad(n, w, h, -1, bad_pixels, gpu_wait_ns);
}

NMXI_EXPORT int
nmxi_heap_test(struct nmxi *n, unsigned w, unsigned h, uint32_t slot, unsigned *bad_pixels, uint64_t *gpu_wait_ns)
{
   return nmxi_quad(n, w, h, (int)slot, bad_pixels, gpu_wait_ns);
}

NMXI_EXPORT uint32_t
nmxi_heap_slots(struct nmxi *n)
{
   return n && n->screen ? iris_nmx_heap_slots(n->screen) : 0;
}

/* nmxi_be.c's way to the screen */
struct pipe_screen *nmxi_pipe_screen(struct nmxi *n);
struct pipe_screen *
nmxi_pipe_screen(struct nmxi *n)
{
   return n ? n->screen : NULL;
}

/* nmxi_spirv.c's way to the context */
struct pipe_context *nmxi_pipe_context(struct nmxi *n);
struct pipe_context *
nmxi_pipe_context(struct nmxi *n)
{
   return n ? n->ctx : NULL;
}

NMXI_EXPORT void
nmxi_close(struct nmxi *n)
{
   if (!n)
      return;
   if (n->ctx)
      n->ctx->destroy(n->ctx);
   if (n->screen)
      n->screen->destroy(n->screen);
   driDestroyOptionCache(&n->options);
   driDestroyOptionInfo(&n->info);
   free(n);
}
