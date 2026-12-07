/*
 * NullMoth / MateBook 14 (option B1), stage 3.5: is iris worth it? CPU per draw for a CoreAnimation-like frame.
 *
 * The Vulkan path costs the plugin 15-19 us of CPU per draw (WindowServer, ~160 draws in ~36 passes per frame). This
 * frame has the same shape: render passes on screen-sized and smaller targets, every second one cleared, and per draw
 * what CA asks of Metal - fresh vertex data (setVertexBuffer/Bytes), fresh vertex and fragment bytes
 * (set*Bytes, here the shaders' storage buffers), a scissor, a new pipeline every second draw and a new blend state
 * every fourth. The shaders are WindowServer's own, from the plugin's cache, translated by nmxi_spirv.c.
 *
 * The vertex data is zero: every vertex of a draw lands on the same point, nothing is rasterised and no fragment
 * shader runs, so no shader reads the bindless heap (which has no place in memory before stage 4). The GPU numbers
 * are therefore submission latency only; the CPU numbers are the point.
 * SPDX-License-Identifier: MIT
 */
#include "nmxi.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "compiler/shader_enums.h"
#include "util/bitscan.h"
#include "util/macros.h"
#include "util/os_time.h"
#include "util/u_draw.h"
#include "util/u_inlines.h"
#include "util/u_upload_mgr.h"

#define NMXI_EXPORT __attribute__((visibility("default")))

#define BENCH_TARGETS 4
#define BENCH_MAX_SHADERS 32
#define BENCH_MAX_ATTRIBS 16
#define BENCH_POOL_SLOT 4096u   /* bytes per storage-buffer slot in the pool */
#define BENCH_SSBO_SLOTS 32u

struct pipe_context *nmxi_pipe_context(struct nmxi *n);   /* nmxi.c */

struct nmxi_bench {
   struct pipe_context *ctx;
   struct pipe_resource *targets[BENCH_TARGETS];
   struct pipe_resource *pool;   /* the storage buffers a draw does not refresh */
   void *blend[2], *rast, *dsa;
   unsigned nvs, nfs;
   void *vs[BENCH_MAX_SHADERS], *fs[BENCH_MAX_SHADERS], *ve[BENCH_MAX_SHADERS];
   struct nmxi_shader_use vs_use[BENCH_MAX_SHADERS], fs_use[BENCH_MAX_SHADERS];
   unsigned vs_stride[BENCH_MAX_SHADERS];
};

static const uint8_t zeros[4096];

static uint64_t
thread_cpu_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

NMXI_EXPORT struct nmxi_bench *
nmxi_bench_create(struct nmxi *n, unsigned w, unsigned h, void *const *vs, const struct nmxi_shader_use *vs_use,
                  unsigned nvs, void *const *fs, const struct nmxi_shader_use *fs_use, unsigned nfs)
{
   struct pipe_context *ctx = nmxi_pipe_context(n);
   if (!ctx || !nvs || !nfs)
      return NULL;
   struct pipe_screen *screen = ctx->screen;
   struct nmxi_bench *b = calloc(1, sizeof *b);
   if (!b)
      return NULL;
   b->ctx = ctx;

   /* the screen, a second full-screen target, and the smaller offscreen ones CA renders layers into */
   const unsigned sizes[BENCH_TARGETS][2] = { { w, h }, { w, h }, { w / 2, h / 2 }, { w / 4, h / 4 } };
   for (unsigned i = 0; i < BENCH_TARGETS; i++) {
      const struct pipe_resource templ = {
         .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM,
         .width0 = sizes[i][0], .height0 = sizes[i][1], .depth0 = 1, .array_size = 1,
         .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW, .usage = PIPE_USAGE_DEFAULT,
      };
      b->targets[i] = screen->resource_create(screen, &templ);
   }
   b->pool = pipe_buffer_create(screen, PIPE_BIND_SHADER_BUFFER, PIPE_USAGE_DEFAULT, BENCH_SSBO_SLOTS * BENCH_POOL_SLOT);
   for (unsigned i = 0; i < BENCH_TARGETS; i++)
      if (!b->targets[i])
         goto fail;
   if (!b->pool)
      goto fail;
   pipe_buffer_write(ctx, b->pool, 0, sizeof zeros, zeros);   /* the rest of a new buffer is zero too */

   /* opaque, and premultiplied source-over (CA's two common blends) */
   struct pipe_blend_state blend = { 0 };
   blend.rt[0].colormask = PIPE_MASK_RGBA;
   b->blend[0] = ctx->create_blend_state(ctx, &blend);
   blend.rt[0].blend_enable = 1;
   blend.rt[0].rgb_func = blend.rt[0].alpha_func = PIPE_BLEND_ADD;
   blend.rt[0].rgb_src_factor = blend.rt[0].alpha_src_factor = PIPE_BLENDFACTOR_ONE;
   blend.rt[0].rgb_dst_factor = blend.rt[0].alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA;
   b->blend[1] = ctx->create_blend_state(ctx, &blend);
   struct pipe_rasterizer_state rast = { 0 };
   rast.half_pixel_center = 1;
   rast.bottom_edge_rule = 1;
   rast.cull_face = PIPE_FACE_NONE;
   rast.fill_front = rast.fill_back = PIPE_POLYGON_MODE_FILL;
   rast.depth_clip_near = rast.depth_clip_far = 1;
   rast.scissor = 1;
   b->rast = ctx->create_rasterizer_state(ctx, &rast);
   const struct pipe_depth_stencil_alpha_state dsa = { 0 };
   b->dsa = ctx->create_depth_stencil_alpha_state(ctx, &dsa);

   b->nvs = MIN2(nvs, BENCH_MAX_SHADERS);
   b->nfs = MIN2(nfs, BENCH_MAX_SHADERS);
   for (unsigned i = 0; i < b->nvs; i++) {
      b->vs[i] = vs[i];
      b->vs_use[i] = vs_use[i];
      /* a vec4 per generic attribute the shader reads, all from vertex buffer 0 (CA's vertex descriptors) */
      const uint64_t generic = vs_use[i].inputs >> VERT_ATTRIB_GENERIC0;
      unsigned count = generic ? util_last_bit64(generic) : 0;
      count = MIN2(count, BENCH_MAX_ATTRIBS);
      struct pipe_vertex_element ve[BENCH_MAX_ATTRIBS];
      for (unsigned a = 0; a < count; a++)
         ve[a] = (struct pipe_vertex_element) {
            .src_offset = 16 * a, .vertex_buffer_index = 0, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
            .src_stride = (uint16_t)(16 * count),
         };
      b->vs_stride[i] = 16 * count;
      b->ve[i] = ctx->create_vertex_elements_state(ctx, count, ve);
   }
   for (unsigned i = 0; i < b->nfs; i++) {
      b->fs[i] = fs[i];
      b->fs_use[i] = fs_use[i];
   }
   return b;

fail:
   nmxi_bench_destroy(b);
   return NULL;
}

/* a shader's storage buffers: slot 0 fresh from the upload buffer (CA's per-draw bytes), and for a fragment shader
 * the plugin's address table (slot 31) fresh too; the rest from the pool */
static void
bench_bind_buffers(struct nmxi_bench *b, mesa_shader_stage stage, const struct nmxi_shader_use *use, bool fresh)
{
   struct pipe_context *ctx = b->ctx;
   const unsigned count = MIN2(use->ssbos, BENCH_SSBO_SLOTS);
   if (!count)
      return;
   struct pipe_shader_buffer sb[BENCH_SSBO_SLOTS];
   struct pipe_resource *uploaded[2] = { NULL, NULL };
   for (unsigned s = 0; s < count; s++)
      sb[s] = (struct pipe_shader_buffer) { .buffer = b->pool, .buffer_offset = s * BENCH_POOL_SLOT,
                                            .buffer_size = BENCH_POOL_SLOT };
   if (fresh) {
      unsigned off = 0;
      u_upload_data_ref(ctx->stream_uploader, 0, 256, 256, zeros, &off, &uploaded[0]);
      sb[0] = (struct pipe_shader_buffer) { .buffer = uploaded[0], .buffer_offset = off, .buffer_size = 256 };
      if (stage == MESA_SHADER_FRAGMENT && count == BENCH_SSBO_SLOTS) {
         u_upload_data_ref(ctx->stream_uploader, 0, 256, 256, zeros, &off, &uploaded[1]);
         sb[31] = (struct pipe_shader_buffer) { .buffer = uploaded[1], .buffer_offset = off, .buffer_size = 256 };
      }
   }
   ctx->set_shader_buffers(ctx, stage, 0, count, sb, 0);
   pipe_resource_reference(&uploaded[0], NULL);
   pipe_resource_reference(&uploaded[1], NULL);
   if (use->ubos) {
      const struct pipe_constant_buffer cb = { .user_buffer = zeros, .buffer_size = 64 };
      ctx->set_constant_buffer(ctx, stage, 0, &cb);
   }
}

static void
bench_vertices(struct nmxi_bench *b, unsigned vs)
{
   struct pipe_context *ctx = b->ctx;
   struct pipe_vertex_buffer vb = { .is_user_buffer = false };
   if (b->vs_stride[vs]) {
      unsigned off = 0;
      /* set_vertex_buffers takes over this reference */
      u_upload_data_ref(ctx->stream_uploader, 0, 4 * b->vs_stride[vs], 64, zeros, &off, &vb.buffer.resource);
      vb.buffer_offset = off;
      ctx->set_vertex_buffers(ctx, 1, &vb);
   } else {
      ctx->set_vertex_buffers(ctx, 0, NULL);
   }
}

NMXI_EXPORT int
nmxi_bench_frame(struct nmxi_bench *b, unsigned passes, unsigned draws, int vary, struct nmxi_bench_frame *out)
{
   if (!b || !passes || draws < passes || !out)
      return -1;
   struct pipe_context *ctx = b->ctx;
   struct pipe_screen *screen = ctx->screen;
   memset(out, 0, sizeof *out);

   const int64_t t0 = os_time_get_nano();
   const uint64_t c0 = thread_cpu_ns();
   unsigned g = 0, cur_vs = 0, cur_fs = 0;
   for (unsigned p = 0; p < passes; p++) {
      /* the first and the last pass on the screen, the others on CA's layer targets */
      struct pipe_resource *rt = p == 0 || p + 1 == passes ? b->targets[0] : b->targets[1 + p % (BENCH_TARGETS - 1)];
      struct pipe_framebuffer_state fb = { 0 };
      fb.width = rt->width0;
      fb.height = rt->height0;
      fb.nr_cbufs = 1;
      fb.cbufs[0].texture = rt;
      fb.cbufs[0].format = rt->format;
      ctx->set_framebuffer_state(ctx, &fb);
      const struct pipe_viewport_state vp = {
         .scale = { rt->width0 / 2.0f, rt->height0 / 2.0f, 1.0f },
         .translate = { rt->width0 / 2.0f, rt->height0 / 2.0f, 0.0f },
      };
      ctx->set_viewport_states(ctx, 0, 1, &vp);
      if (p % 2 == 1) {
         const union pipe_color_union clear = { .f = { 0, 0, 0, 0 } };
         ctx->clear(ctx, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &clear, 0, 0);
      }

      const unsigned in_pass = draws / passes + (p == 0 ? draws % passes : 0);
      for (unsigned d = 0; d < in_pass; d++, g++) {
         const bool first = g == 0;
         if (first || (vary && g % 2 == 0)) {
            cur_vs = (g / 2) % b->nvs;
            cur_fs = (g / 2 * 7) % b->nfs;
            ctx->bind_vs_state(ctx, b->vs[cur_vs]);
            ctx->bind_fs_state(ctx, b->fs[cur_fs]);
            ctx->bind_vertex_elements_state(ctx, b->ve[cur_vs]);
            out->pipeline_changes++;
         }
         if (first) {
            ctx->bind_rasterizer_state(ctx, b->rast);
            ctx->bind_depth_stencil_alpha_state(ctx, b->dsa);
         }
         if (first || (vary && g % 4 == 0))
            ctx->bind_blend_state(ctx, b->blend[(g / 4) & 1]);
         if (first || vary) {
            const struct pipe_scissor_state sc = {
               .minx = (g * 37) % (rt->width0 / 2), .miny = (g * 53) % (rt->height0 / 2),
               .maxx = rt->width0 - (g * 11) % (rt->width0 / 4), .maxy = rt->height0 - (g * 13) % (rt->height0 / 4),
            };
            ctx->set_scissor_states(ctx, 0, 1, &sc);
            bench_vertices(b, cur_vs);
            bench_bind_buffers(b, MESA_SHADER_VERTEX, &b->vs_use[cur_vs], true);
            bench_bind_buffers(b, MESA_SHADER_FRAGMENT, &b->fs_use[cur_fs], true);
         }
         util_draw_arrays(ctx, MESA_PRIM_TRIANGLE_STRIP, 0, 4);
      }
   }
   out->encode_cpu_ns = thread_cpu_ns() - c0;
   const int64_t t1 = os_time_get_nano();
   out->encode_ns = (uint64_t)(t1 - t0);

   struct pipe_fence_handle *fence = NULL;
   ctx->flush(ctx, &fence, 0);
   const int64_t t2 = os_time_get_nano();
   out->flush_ns = (uint64_t)(t2 - t1);
   const bool done = fence && screen->fence_finish(screen, NULL, fence, OS_TIMEOUT_INFINITE);
   out->wait_ns = (uint64_t)(os_time_get_nano() - t2);
   screen->fence_reference(screen, &fence, NULL);
   out->draws = g;
   out->passes = passes;
   return done ? 0 : -2;
}

NMXI_EXPORT void
nmxi_bench_destroy(struct nmxi_bench *b)
{
   if (!b)
      return;
   struct pipe_context *ctx = b->ctx;
   /* unbind before deleting; the shaders belong to the caller */
   ctx->set_framebuffer_state(ctx, &(struct pipe_framebuffer_state) { 0 });
   ctx->set_vertex_buffers(ctx, 0, NULL);
   ctx->set_shader_buffers(ctx, MESA_SHADER_VERTEX, 0, BENCH_SSBO_SLOTS, NULL, 0);
   ctx->set_shader_buffers(ctx, MESA_SHADER_FRAGMENT, 0, BENCH_SSBO_SLOTS, NULL, 0);
   ctx->set_constant_buffer(ctx, MESA_SHADER_VERTEX, 0, NULL);
   ctx->set_constant_buffer(ctx, MESA_SHADER_FRAGMENT, 0, NULL);
   ctx->bind_vs_state(ctx, NULL);
   ctx->bind_fs_state(ctx, NULL);
   ctx->bind_vertex_elements_state(ctx, NULL);
   ctx->bind_blend_state(ctx, NULL);
   ctx->bind_rasterizer_state(ctx, NULL);
   ctx->bind_depth_stencil_alpha_state(ctx, NULL);
   for (unsigned i = 0; i < b->nvs; i++)
      if (b->ve[i])
         ctx->delete_vertex_elements_state(ctx, b->ve[i]);
   for (unsigned i = 0; i < 2; i++)
      if (b->blend[i])
         ctx->delete_blend_state(ctx, b->blend[i]);
   if (b->rast)
      ctx->delete_rasterizer_state(ctx, b->rast);
   if (b->dsa)
      ctx->delete_depth_stencil_alpha_state(ctx, b->dsa);
   for (unsigned i = 0; i < BENCH_TARGETS; i++)
      pipe_resource_reference(&b->targets[i], NULL);
   pipe_resource_reference(&b->pool, NULL);
   free(b);
}
