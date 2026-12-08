/*
 * NullMoth / MateBook 14 (option B1), stage 4.2b: the iris backend's pipelines.
 *
 * nvk_pipeline.pipe holds a struct be_pipeline (nmxi_be_int.h): the shaders translated by nmxi_spirv.c (stage 3) and
 * the fixed state the plugin's render pipeline descriptor carries - colour formats and blending (VkFormat and Vulkan's
 * blend enums, as the Objective-C side fills nvk_rt), the vertex descriptor (Metal's vertex formats), alpha to
 * coverage. What Metal sets per encoder (cull, fill, depth clip, topology, viewport, scissor) is replayed per draw.
 * SPDX-License-Identifier: MIT
 */
#include <stdlib.h>
#include <string.h>

#include "nmxi_be_int.h"

#include "pipe/p_context.h"
#include "pipe/p_state.h"
#include "util/u_inlines.h"
#include "vulkan/util/vk_format.h"

/* Metal's vertex formats, as the Vulkan backend reads them (nvmtl_vertex_vkformat) */
static VkFormat
be_vertex_vkformat(uint32_t mtl)
{
   static const struct { uint8_t mtl; VkFormat vk; } T[] = {
      { 1, VK_FORMAT_R8G8_UINT }, { 2, VK_FORMAT_R8G8B8_UINT }, { 3, VK_FORMAT_R8G8B8A8_UINT },
      { 4, VK_FORMAT_R8G8_SINT }, { 5, VK_FORMAT_R8G8B8_SINT }, { 6, VK_FORMAT_R8G8B8A8_SINT },
      { 7, VK_FORMAT_R8G8_UNORM }, { 8, VK_FORMAT_R8G8B8_UNORM }, { 9, VK_FORMAT_R8G8B8A8_UNORM },
      { 10, VK_FORMAT_R8G8_SNORM }, { 11, VK_FORMAT_R8G8B8_SNORM }, { 12, VK_FORMAT_R8G8B8A8_SNORM },
      { 13, VK_FORMAT_R16G16_UINT }, { 14, VK_FORMAT_R16G16B16_UINT }, { 15, VK_FORMAT_R16G16B16A16_UINT },
      { 16, VK_FORMAT_R16G16_SINT }, { 17, VK_FORMAT_R16G16B16_SINT }, { 18, VK_FORMAT_R16G16B16A16_SINT },
      { 19, VK_FORMAT_R16G16_UNORM }, { 20, VK_FORMAT_R16G16B16_UNORM }, { 21, VK_FORMAT_R16G16B16A16_UNORM },
      { 22, VK_FORMAT_R16G16_SNORM }, { 23, VK_FORMAT_R16G16B16_SNORM }, { 24, VK_FORMAT_R16G16B16A16_SNORM },
      { 25, VK_FORMAT_R16G16_SFLOAT }, { 26, VK_FORMAT_R16G16B16_SFLOAT }, { 27, VK_FORMAT_R16G16B16A16_SFLOAT },
      { 28, VK_FORMAT_R32_SFLOAT }, { 29, VK_FORMAT_R32G32_SFLOAT }, { 30, VK_FORMAT_R32G32B32_SFLOAT },
      { 31, VK_FORMAT_R32G32B32A32_SFLOAT },
      { 32, VK_FORMAT_R32_SINT }, { 33, VK_FORMAT_R32G32_SINT }, { 34, VK_FORMAT_R32G32B32_SINT },
      { 35, VK_FORMAT_R32G32B32A32_SINT },
      { 36, VK_FORMAT_R32_UINT }, { 37, VK_FORMAT_R32G32_UINT }, { 38, VK_FORMAT_R32G32B32_UINT },
      { 39, VK_FORMAT_R32G32B32A32_UINT },
      { 40, VK_FORMAT_A2B10G10R10_SNORM_PACK32 }, { 41, VK_FORMAT_A2B10G10R10_UNORM_PACK32 },
      { 42, VK_FORMAT_B8G8R8A8_UNORM },
      { 45, VK_FORMAT_R8_UINT }, { 46, VK_FORMAT_R8_SINT }, { 47, VK_FORMAT_R8_UNORM }, { 48, VK_FORMAT_R8_SNORM },
      { 49, VK_FORMAT_R16_UINT }, { 50, VK_FORMAT_R16_SINT }, { 51, VK_FORMAT_R16_UNORM }, { 52, VK_FORMAT_R16_SNORM },
      { 53, VK_FORMAT_R16_SFLOAT }, { 54, VK_FORMAT_B10G11R11_UFLOAT_PACK32 }, { 55, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 },
   };
   for (size_t i = 0; i < sizeof T / sizeof T[0]; i++)
      if (T[i].mtl == mtl)
         return T[i].vk;
   return VK_FORMAT_UNDEFINED;
}

/* VkBlendFactor 0-18 -> Gallium */
static unsigned
be_blend_factor(uint32_t vk)
{
   static const unsigned T[19] = {
      PIPE_BLENDFACTOR_ZERO, PIPE_BLENDFACTOR_ONE, PIPE_BLENDFACTOR_SRC_COLOR, PIPE_BLENDFACTOR_INV_SRC_COLOR,
      PIPE_BLENDFACTOR_DST_COLOR, PIPE_BLENDFACTOR_INV_DST_COLOR, PIPE_BLENDFACTOR_SRC_ALPHA,
      PIPE_BLENDFACTOR_INV_SRC_ALPHA, PIPE_BLENDFACTOR_DST_ALPHA, PIPE_BLENDFACTOR_INV_DST_ALPHA,
      PIPE_BLENDFACTOR_CONST_COLOR, PIPE_BLENDFACTOR_INV_CONST_COLOR, PIPE_BLENDFACTOR_CONST_ALPHA,
      PIPE_BLENDFACTOR_INV_CONST_ALPHA, PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE, PIPE_BLENDFACTOR_SRC1_COLOR,
      PIPE_BLENDFACTOR_INV_SRC1_COLOR, PIPE_BLENDFACTOR_SRC1_ALPHA, PIPE_BLENDFACTOR_INV_SRC1_ALPHA,
   };
   return vk < 19 ? T[vk] : PIPE_BLENDFACTOR_ONE;
}

/* VkBlendOp ADD, SUBTRACT, REVERSE_SUBTRACT, MIN, MAX share Gallium's order */
static unsigned
be_blend_op(uint32_t vk)
{
   return vk <= 4 ? vk : PIPE_BLEND_ADD;
}

static void
be_pipeline_free(struct be_pipeline *bp)
{
   if (!bp)
      return;
   struct pipe_context *ctx = g_be.ctx;
   pthread_mutex_lock(&g_be.lock);
   if (bp->blend)
      ctx->delete_blend_state(ctx, bp->blend);
   if (bp->ve)
      ctx->delete_vertex_elements_state(ctx, bp->ve);
   pthread_mutex_unlock(&g_be.lock);
   if (bp->vs)
      nmxi_delete_shader(g_be.n, bp->vs, 0);
   if (bp->fs)
      nmxi_delete_shader(g_be.n, bp->fs, 1);
   if (bp->cs)
      nmxi_delete_shader(g_be.n, bp->cs, 2);
   free(bp);
}

/* the vertex elements: one per attribute location the descriptor describes, indexed by location (nmxi_spirv.c gives a
 * vertex shader's input at location L driver location L); the gaps read the zero buffer (vertex buffer slot 31) */
static void *
be_vertex_elements_locked(const nvk_vertex_input *vin, struct be_pipeline *bp)
{
   struct pipe_vertex_element ve[NVMTL_NVIN];
   uint32_t count = 0;
   memset(ve, 0, sizeof ve);
   for (uint32_t k = 0; vin && k < vin->nattr && k < NVMTL_NVIN; k++) {
      const uint32_t loc = vin->attr[k].location, buf = vin->attr[k].buffer;
      if (loc >= NVMTL_NVIN || buf >= NVMTL_NVIN)
         return NULL;
      const enum pipe_format f = vk_format_to_pipe_format(be_vertex_vkformat(vin->attr[k].mtlfmt));
      if (f == PIPE_FORMAT_NONE) {
         BE_LOG("pipeline: MTLVertexFormat %u at attribute %u is not carried", vin->attr[k].mtlfmt, loc);
         return NULL;
      }
      const uint32_t step = vin->layout[buf].step;
      uint32_t stride = step == 0 ? 0 : vin->layout[buf].stride;
      if (stride == NVMTL_STRIDE_DYNAMIC) {
         bp->vin_dyn |= 1u << buf;
         stride = 0;
      }
      if (step > 2) {
         BE_LOG("pipeline: vertex step function %u (per patch) is tessellation - not carried", step);
         return NULL;
      }
      ve[loc] = (struct pipe_vertex_element) {
         .src_offset = (uint16_t)vin->attr[k].offset,
         .vertex_buffer_index = (uint8_t)buf,
         .src_format = f,
         .src_stride = (uint16_t)stride,
         .instance_divisor = step == 2 ? (vin->layout[buf].rate ? vin->layout[buf].rate : 1) : 0,
      };
      bp->vin_mask |= 1u << buf;
      bp->vin_stride[buf] = stride;
      if (loc + 1 > count)
         count = loc + 1;
   }
   for (uint32_t l = 0; l < count; l++)
      if (ve[l].src_format == PIPE_FORMAT_NONE) {
         ve[l].src_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
         ve[l].vertex_buffer_index = BE_ZERO_VB;
      }
   bp->nve = count;
   memcpy(bp->ve_desc, ve, sizeof ve);
   return g_be.ctx->create_vertex_elements_state(g_be.ctx, count, ve);
}

int
nmxi_be_vk_pipeline_create_rt(const void *vs, size_t vn, const void *fs, size_t fn, const nvk_rt *rt, const void *vin,
                              uint32_t samples, const nvk_tess_desc *td, void *out)
{
   nvk_pipeline *p = out;
   if (!p)
      return -1;
   memset(p, 0, sizeof *p);
   if (nmxi_be_vk_init() || !vs || !fs || !rt)
      return -1;
   if (td && td->n) {
      BE_LOG("pipeline: tessellation is not carried yet");
      return -1;
   }
   struct be_pipeline *bp = calloc(1, sizeof *bp);
   if (!bp)
      return -1;
   char info[512];
   bp->vs = nmxi_spirv_shader(g_be.n, vs, vn / 4, 0, 0, info, sizeof info, &bp->vu);
   if (!bp->vs) {
      BE_LOG("pipeline: the vertex shader did not compile (step %d): %s", bp->vu.rc, info);
      be_pipeline_free(bp);
      return -1;
   }
   bp->fs = nmxi_spirv_shader(g_be.n, fs, fn / 4, 1, 0, info, sizeof info, &bp->fu);
   if (!bp->fs) {
      BE_LOG("pipeline: the fragment shader did not compile (step %d): %s", bp->fu.rc, info);
      be_pipeline_free(bp);
      return -1;
   }

   struct pipe_blend_state blend;
   memset(&blend, 0, sizeof blend);
   blend.independent_blend_enable = 1;
   blend.alpha_to_coverage = rt->a2c ? 1 : 0;
   blend.alpha_to_one = rt->a2one ? 1 : 0;
   blend.max_rt = rt->ncol ? rt->ncol - 1 : 0;
   for (uint32_t i = 0; i < rt->ncol && i < NVMTL_NCOL; i++) {
      const nvk_blend_state *b = &rt->blend[i];
      blend.rt[i].colormask = b->write_mask & 0xf;   /* VK_COLOR_COMPONENT_* and PIPE_MASK_* agree */
      blend.rt[i].blend_enable = b->enabled ? 1 : 0;
      blend.rt[i].rgb_func = be_blend_op(b->op_rgb);
      blend.rt[i].rgb_src_factor = be_blend_factor(b->src_rgb);
      blend.rt[i].rgb_dst_factor = be_blend_factor(b->dst_rgb);
      blend.rt[i].alpha_func = be_blend_op(b->op_alpha);
      blend.rt[i].alpha_src_factor = be_blend_factor(b->src_alpha);
      blend.rt[i].alpha_dst_factor = be_blend_factor(b->dst_alpha);
      bp->cfmt[i] = rt->cfmt[i];
   }
   bp->ncol = rt->ncol;
   bp->dfmt = rt->dfmt;
   bp->discard = rt->discard;
   pthread_mutex_lock(&g_be.lock);
   bp->blend = g_be.ctx->create_blend_state(g_be.ctx, &blend);
   bp->ve = be_vertex_elements_locked(vin, bp);
   pthread_mutex_unlock(&g_be.lock);
   if (!bp->blend || (!bp->ve && vin && ((const nvk_vertex_input *)vin)->nattr)) {
      be_pipeline_free(bp);
      return -1;
   }

   /* what the Objective-C side reads */
   p->pipe = bp;
   p->rp = bp;   /* "has its render-target shape" */
   p->ncol = rt->ncol;
   for (uint32_t i = 0; i < NVMTL_NCOL; i++)
      p->cfmts[i] = rt->cfmt[i];
   p->cfmt = rt->cfmt[0];
   p->dfmt = rt->dfmt;
   p->has_depth = rt->dfmt != 0;
   p->has_stencil = rt->dfmt == 127 /* D16_UNORM_S8_UINT */ || rt->dfmt == 129 /* D24_UNORM_S8_UINT */ ||
                    rt->dfmt == 130 /* D32_SFLOAT_S8_UINT */ || rt->dfmt == 128 /* S8_UINT */;
   p->samples = samples ? samples : 1;
   p->vin_mask = bp->vin_mask;
   p->vin_dyn = bp->vin_dyn;
   memcpy(p->vin_stride, bp->vin_stride, sizeof p->vin_stride);
   p->dynr = 1;
   return 0;
}

int
nmxi_be_vk_compute_pipeline_create(const void *cs, size_t n, nvk_pipeline *out)
{
   if (!out)
      return -1;
   memset(out, 0, sizeof *out);
   if (nmxi_be_vk_init() || !cs)
      return -1;
   struct be_pipeline *bp = calloc(1, sizeof *bp);
   if (!bp)
      return -1;
   char info[512];
   bp->cs = nmxi_spirv_shader(g_be.n, cs, n / 4, 2, 0, info, sizeof info, &bp->cu);
   if (!bp->cs) {
      BE_LOG("compute pipeline: the kernel did not compile (step %d): %s", bp->cu.rc, info);
      free(bp);
      return -1;
   }
   bp->compute = 1;
   out->pipe = bp;
   return 0;
}

void
nmxi_be_vk_pipeline_destroy(nvk_pipeline *p)
{
   if (!p || !p->pipe)
      return;
   be_pipeline_free(p->pipe);
   memset(p, 0, sizeof *p);
}

void
nmxi_be_vk_pipeline_sig(const nvk_pipeline *p, nvk_rtsig *out)
{
   memset(out, 0, sizeof *out);
   if (!p)
      return;
   out->ncol = p->ncol;
   memcpy(out->cfmts, p->cfmts, sizeof out->cfmts);
   out->has_depth = p->has_depth;
   out->dfmt = p->dfmt;
   out->samples = p->samples;
   out->dynr = 1;
}

/* a pass begun for one pipeline takes another with the same render-target shape */
int
nmxi_be_vk_pipeline_compatible(const nvk_rtsig *sig, const nvk_pipeline *p)
{
   if (!sig || !p)
      return 0;
   nvk_rtsig mine;
   nmxi_be_vk_pipeline_sig(p, &mine);
   return mine.ncol == sig->ncol && !memcmp(mine.cfmts, sig->cfmts, sizeof mine.cfmts) &&
          mine.has_depth == sig->has_depth && (!mine.has_depth || mine.dfmt == sig->dfmt) &&
          mine.samples == sig->samples;
}

int
nmxi_be_vk_pipeline_stats(void *pipe, char *out, size_t n)
{
   (void)pipe;
   if (out && n)
      snprintf(out, n, "iris");
   return 0;
}
