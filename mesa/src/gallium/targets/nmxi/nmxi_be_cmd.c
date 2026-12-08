/*
 * NullMoth / MateBook 14 (option B1), stage 4.2b: the iris backend's command buffers.
 *
 * Metal encodes command buffers on any thread, concurrently; a Gallium context is single-threaded. So a command buffer
 * (nvk_cmdbuf.cb) is a list of recorded operations, written without a lock, and submission replays it into the one
 * iris context under g_be.lock, then flushes with a fence. (The same split lets the replay move to a worker later.)
 *
 * Replay keeps Metal's binding model as the Vulkan backend lays it out for the translated shaders: per stage (set 0
 * vertex, set 1 fragment; compute uses set 0) buffers 0-31, textures 32-159, samplers 160-191, the address table and
 * storage textures 480+. Before a draw, what changed reaches iris: buffer(n) -> shader buffer n; the address table
 * (1536 bytes: 32 buffer addresses, 32 addresses of those entries, 128 heap slots of the bound textures) uploaded and
 * bound as shader buffer 31 (nmxi_spirv.c's slot for binding 640); samplers -> sampler states; textures bound as
 * sampler views too, for shaders that read them by binding rather than through the heap.
 * SPDX-License-Identifier: MIT
 */
#include <stdlib.h>
#include <string.h>

#include "nmxi_be_int.h"

#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/box.h"
#include "util/format/u_format.h"
#include "util/u_pack_color.h"
#include "util/u_inlines.h"
#include "util/u_upload_mgr.h"

#define NBUF 32
#define NTEX 128
#define NSAMP 32
#define NSTEX 128
#define TABLE_BYTES ((2 * NBUF + NTEX) * 8)

/* the plugin's hooks (nvmtl_vk.c): flush pending uploads into the prologue before a submission; let go of an object
 * the prologue held once its copies are done. Given by the plugin when it picks this backend (nmxi_backend_host). */
static void (**g_pre_submit_hook)(void);
static void (**g_pre_release_hook)(void *);

__attribute__((visibility("default"))) void nmxi_backend_host(void *const hooks[2]);
__attribute__((visibility("default"))) void
nmxi_backend_host(void *const hooks[2])
{
   g_pre_submit_hook = (void (**)(void))hooks[0];
   g_pre_release_hook = (void (**)(void *))hooks[1];
}

/* ---------------------------------------------------------------- the recorded operations */

enum be_op_kind {
   OP_PASS, OP_END_PASS, OP_PIPELINE, OP_BUF, OP_BUF_OFFSET, OP_TEX, OP_STEX, OP_SAMP, OP_VSTRIDES,
   OP_VIEWPORT, OP_SCISSOR, OP_CULL, OP_TOPO, OP_BLENDCOL, OP_LINEW, OP_PROVOKE, OP_POLY, OP_CLIP, OP_STENCILREF,
   OP_DEPTH, OP_DRAW, OP_DRAW_INDEXED, OP_BARRIER, OP_COPY_BUF, OP_FILL, OP_WORD, OP_COPY_IMG, OP_CLEAR_IMG,
   OP_BUF2IMG, OP_IMG2BUF,
};

struct be_pass {
   uint32_t w, h, ncol, load;
   struct pipe_sampler_view *col[NVMTL_NCOL];
   float clear[NVMTL_NCOL][4];
   struct pipe_sampler_view *ds;
   float clear_depth;
   uint32_t clear_stencil;
};

struct be_op {
   uint8_t kind, stage;
   uint16_t index;
   union {
      struct be_pass *pass;
      struct be_pipeline *pipe;
      struct { struct pipe_resource *res; uint64_t off, size, addr; } buf;
      struct { void *view; uint32_t heap; } tex;
      void *samp;
      uint32_t *strides;   /* NVMTL_NVIN, malloc'd */
      float f[6];
      struct { int32_t x, y; uint32_t w, h; } sc;
      int32_t i[4];
      struct { uint32_t first, count, instances, base_instance; } draw;
      struct { struct pipe_resource *res; uint32_t first, count, size, instances, base_instance; int32_t base_vertex; } dix;
      struct { struct pipe_resource *src, *dst; uint64_t soff, doff, size; } copy;
      struct { struct pipe_resource *res; uint64_t off, size; uint32_t value; } fill;
      struct { struct pipe_resource *src, *dst; uint16_t slevel, dlevel; uint32_t sx, sy, sz, dx, dy, dz, w, h, d; } img;
      struct { struct pipe_resource *res; uint32_t level; float rgba[4]; uint32_t layers; } clr;
      struct { struct pipe_resource *buf, *img; uint64_t off; uint32_t row, x, y, w, h, level, layer, bh; } bi;
   } u;
};

struct be_cmd {
   struct be_op *ops;
   uint32_t n, cap;
   void **views;            /* attachment views made for this command buffer, released when it is done */
   uint32_t nviews, capviews;
   void **blocks;           /* pass and stride payloads */
   uint32_t nblocks, capblocks;
   uint32_t bound_vin_set;  /* for vertex_inputs: which buffer indices have a stride */
};

/* what an nvmtl_inflight is here: the submission's fence and the objects its prologue held */
struct nvmtl_inflight {
   nvk_cmdbuf *c;
   struct be_cmd *rec;
   struct pipe_fence_handle *fence;
   void **held;
   uint32_t nheld;
};

static struct {
   pthread_mutex_t lock;
   void **v;
   uint32_t n, cap;
} g_held = { .lock = PTHREAD_MUTEX_INITIALIZER };

static int
grow(void **arr, uint32_t *cap, uint32_t need, size_t elem)
{
   if (need <= *cap)
      return 0;
   uint32_t c = *cap ? *cap * 2 : 64;
   while (c < need)
      c *= 2;
   void *g = realloc(*arr, (size_t)c * elem);
   if (!g)
      return -1;
   *arr = g;
   *cap = c;
   return 0;
}

static struct be_op *
rec_op(nvk_cmdbuf *c, enum be_op_kind kind)
{
   struct be_cmd *r = c ? c->cb : NULL;
   if (!r || grow((void **)&r->ops, &r->cap, r->n + 1, sizeof *r->ops))
      return NULL;
   struct be_op *op = &r->ops[r->n++];
   memset(op, 0, sizeof *op);
   op->kind = (uint8_t)kind;
   return op;
}

static void *
rec_block(nvk_cmdbuf *c, size_t size)
{
   struct be_cmd *r = c->cb;
   if (grow((void **)&r->blocks, &r->capblocks, r->nblocks + 1, sizeof *r->blocks))
      return NULL;
   void *b = calloc(1, size);
   if (b)
      r->blocks[r->nblocks++] = b;
   return b;
}

static void
rec_free(struct be_cmd *r)
{
   if (!r)
      return;
   for (uint32_t i = 0; i < r->nviews; i++)
      nmxi_be_vk_image_view_destroy(r->views[i]);   /* takes the locks itself; forgets a heap slot first */
   for (uint32_t i = 0; i < r->nblocks; i++)
      free(r->blocks[i]);
   free(r->blocks);
   free(r->views);
   free(r->ops);
   free(r);
}

/* ---------------------------------------------------------------- queues, command buffers, submission */

int
nmxi_be_vk_queue_create(nvk_queue *out)
{
   memset(out, 0, sizeof *out);
   if (nmxi_be_vk_init())
      return -1;
   out->pool = &g_be;   /* "a queue": there is one context */
   return 0;
}

void
nmxi_be_vk_queue_destroy(nvk_queue *q)
{
   if (q)
      memset(q, 0, sizeof *q);
}

int
nmxi_be_vk_cmd_begin(nvk_queue *q, nvk_cmdbuf *out)
{
   (void)q;
   memset(out, 0, sizeof *out);
   if (nmxi_be_vk_init())
      return -1;
   out->cb = calloc(1, sizeof(struct be_cmd));
   return out->cb ? 0 : -1;
}

int
nmxi_be_vk_cmd_abandon(nvk_cmdbuf *c)
{
   if (!c)
      return -1;
   rec_free(c->cb);
   c->cb = NULL;
   c->in_rp = 0;
   return 0;
}

nvmtl_inflight *
nmxi_be_vk_inflight_new(void)
{
   return calloc(1, sizeof(struct nvmtl_inflight));
}

void
nmxi_be_vk_inflight_free(nvmtl_inflight *f)
{
   free(f);
}

static void replay_locked(struct be_cmd *r);

int
nmxi_be_vk_submit_begin_at(nvk_cmdbuf *c, nvmtl_inflight *f, const char *who)
{
   (void)who;
   memset(f, 0, sizeof *f);
   f->c = c;
   if (g_be.state != 1 || !c || !c->cb)
      return -2;
   /* the plugin moves pending uploads into the prologue (pre_copy, pre_fill: run on the context at once, so they land
    * in the batch ahead of this command buffer) */
   if (g_pre_submit_hook && *g_pre_submit_hook)
      (*g_pre_submit_hook)();
   struct be_cmd *r = c->cb;
   pthread_mutex_lock(&g_be.lock);
   replay_locked(r);
   g_be.ctx->flush(g_be.ctx, &f->fence, 0);
   pthread_mutex_unlock(&g_be.lock);
   /* what the prologue held is let go once this submission is done */
   pthread_mutex_lock(&g_held.lock);
   f->held = g_held.v;
   f->nheld = g_held.n;
   g_held.v = NULL;
   g_held.n = g_held.cap = 0;
   pthread_mutex_unlock(&g_held.lock);
   f->rec = r;
   c->cb = NULL;
   c->in_rp = 0;
   return f->fence ? 0 : -1;
}

int
nmxi_be_vk_submit_finish(nvmtl_inflight *f)
{
   if (!f || !f->rec)
      return -1;
   int rc = 0;
   if (f->fence) {
      if (!g_be.screen->fence_finish(g_be.screen, NULL, f->fence, OS_TIMEOUT_INFINITE))
         rc = -2;
      g_be.screen->fence_reference(g_be.screen, &f->fence, NULL);
   }
   for (uint32_t i = 0; i < f->nheld; i++)
      if (g_pre_release_hook && *g_pre_release_hook)
         (*g_pre_release_hook)(f->held[i]);
   free(f->held);
   f->held = NULL;
   rec_free(f->rec);
   f->rec = NULL;
   return rc;
}

int
nmxi_be_vk_submit_wait_at(nvk_cmdbuf *c, const char *who)
{
   struct nvmtl_inflight f;
   const int rc = nmxi_be_vk_submit_begin_at(c, &f, who);
   if (rc) {
      nmxi_be_vk_cmd_abandon(c);
      return rc;
   }
   return nmxi_be_vk_submit_finish(&f);
}

/* the prologue: copies and fills that must land before the next submission - run on the context now */
int
nmxi_be_vk_pre_open(void)
{
   return nmxi_be_vk_init();
}

int
nmxi_be_vk_pre_copy(nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size)
{
   if (!src || !src->buf || !dst || !dst->buf || !size || nmxi_be_vk_init())
      return -1;
   struct pipe_box box;
   u_box_1d((int)srcOff, (int)size, &box);
   pthread_mutex_lock(&g_be.lock);
   g_be.ctx->resource_copy_region(g_be.ctx, dst->buf, 0, (unsigned)dstOff, 0, 0, src->buf, 0, &box);
   pthread_mutex_unlock(&g_be.lock);
   return 0;
}

int
nmxi_be_vk_pre_fill(nvk_buffer *b, size_t offset, size_t size, uint32_t word)
{
   if (!b || !b->buf || !size || nmxi_be_vk_init())
      return -1;
   pthread_mutex_lock(&g_be.lock);
   g_be.ctx->clear_buffer(g_be.ctx, b->buf, (unsigned)offset, (unsigned)size, &word, 4);
   pthread_mutex_unlock(&g_be.lock);
   return 0;
}

void
nmxi_be_vk_pre_hold(void *retained)
{
   if (!retained)
      return;
   pthread_mutex_lock(&g_held.lock);
   if (!grow((void **)&g_held.v, &g_held.cap, g_held.n + 1, sizeof *g_held.v))
      g_held.v[g_held.n++] = retained;
   pthread_mutex_unlock(&g_held.lock);
}

/* ---------------------------------------------------------------- passes */

int
nmxi_be_vk_cmd_retire_view(nvk_cmdbuf *c, void *view)
{
   struct be_cmd *r = c ? c->cb : NULL;
   if (!r || grow((void **)&r->views, &r->capviews, r->nviews + 1, sizeof *r->views))
      return -1;
   r->views[r->nviews++] = view;
   return 0;
}

int
nmxi_be_vk_cmd_attachment_view_n(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice,
                                 uint32_t nlayers, uint32_t vkfmt, int a8, void **out, uint32_t *w, uint32_t *h)
{
   *out = NULL;
   if (!img || !img->img)
      return -1;
   const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
   if (level >= mips || slice >= layers)
      return -1;
   if (!nlayers)
      nlayers = 1;
   *w = img->w >> level ? img->w >> level : 1u;
   *h = img->h >> level ? img->h >> level : 1u;
   if (!level && !slice && nlayers == layers && (!vkfmt || vkfmt == img->fmt) && !a8 && img->view) {
      *out = img->view;   /* the image's own view */
      return 0;
   }
   if (depth) {
      BE_LOG("a depth/stencil attachment at level %u slice %u is not carried", level, slice);
      return -1;
   }
   void *v = NULL;
   const uint32_t vt = img->mtl_type <= 1 ? 0u : nlayers > 1 ? 3u : 2u;
   if (nmxi_be_vk_image_view_create_range(img, vkfmt ? vkfmt : img->fmt, a8, level, 1, slice, nlayers, vt, &v))
      return -1;
   if (nmxi_be_vk_cmd_retire_view(c, v))
      return -1;
   *out = v;
   return 0;
}

int
nmxi_be_vk_cmd_attachment_view(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, void **out,
                               uint32_t *w, uint32_t *h)
{
   return nmxi_be_vk_cmd_attachment_view_n(c, img, depth, level, slice, 1, 0, 0, out, w, h);
}

int
nmxi_be_vk_cmd_attachment_view_fmt(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice,
                                   uint32_t vkfmt, int a8, void **out, uint32_t *w, uint32_t *h)
{
   return nmxi_be_vk_cmd_attachment_view_n(c, img, depth, level, slice, 1, vkfmt, a8, out, w, h);
}

static int
be_fmt_stencil(uint32_t f)
{
   return f == 127 || f == 128 || f == 129 || f == 130;
}

/* as the Vulkan backend classifies a pass: 0 a plain one-target pass, 1 nothing to clear, 2 anything else */
int
nmxi_be_vk_pass_kind(const nvk_pass *ps)
{
   int legacy = ps->col[0] && ps->colview[0] == ps->col[0]->view && !ps->res[0] && !ps->ds && !ps->dsview;
   int all_load = 1, any_res = 0, any = 0;
   for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
      if (!ps->col[i])
         continue;
      if (i)
         legacy = 0;
      any = 1;
      if (!(ps->load & NVMTL_LOAD_COLOUR(i)))
         all_load = 0;
      if (ps->res[i])
         any_res = 1;
   }
   if (ps->ds) {
      any = 1;
      if (!(ps->load & NVMTL_LOAD_DEPTH) || (be_fmt_stencil(ps->ds->fmt) && !(ps->load & NVMTL_LOAD_STENCIL)))
         all_load = 0;
   }
   if (ps->dres || ps->layers > 1) {
      legacy = 0;
      any_res |= ps->dres != NULL;
   }
   if (legacy)
      return 0;
   if (!any || (all_load && !any_res))
      return 1;
   return 2;
}

static int
rec_pass(nvk_cmdbuf *c, const nvk_pass *ps)
{
   struct be_pass *bp = rec_block(c, sizeof *bp);
   struct be_op *op = bp ? rec_op(c, OP_PASS) : NULL;
   if (!op)
      return -1;
   bp->w = ps->w;
   bp->h = ps->h;
   bp->load = ps->load;
   for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
      if (!ps->col[i] || !ps->colview[i])
         continue;
      bp->col[i] = ps->colview[i];
      memcpy(bp->clear[i], ps->clear[i], sizeof bp->clear[i]);
      bp->ncol = i + 1;
   }
   bp->ds = ps->dsview;
   bp->clear_depth = ps->clear_depth;
   bp->clear_stencil = ps->clear_stencil;
   op->u.pass = bp;
   c->in_rp = 1;
   return 0;
}

int
nmxi_be_vk_cmd_begin_pass(nvk_cmdbuf *c, const nvk_pass *ps, nvk_pipeline *p)
{
   if (!c || !c->cb || !ps || !ps->w || !ps->h)
      return -1;
   if (p && p->pipe && ((struct be_pipeline *)p->pipe)->compute)
      return -1;
   return rec_pass(c, ps);
}

/* a pass with no draws: its clears and nothing else */
int
nmxi_be_vk_cmd_empty_pass(nvk_cmdbuf *c, const nvk_pass *ps)
{
   if (!c || !c->cb || !ps)
      return -1;
   if (rec_pass(c, ps))
      return -1;
   nmxi_be_vk_cmd_end_render(c);
   return 0;
}

void
nmxi_be_vk_cmd_end_render(nvk_cmdbuf *c)
{
   if (!c || !c->cb)
      return;
   rec_op(c, OP_END_PASS);
   c->in_rp = 0;
}

/* ---------------------------------------------------------------- binding */

int
nmxi_be_vk_bind_buffer(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_buffer *b, size_t offset)
{
   if (set > 1 || index >= NBUF || !b || !b->buf || offset >= b->size)
      return -1;
   struct be_op *op = rec_op(c, OP_BUF);
   if (!op)
      return -1;
   op->stage = (uint8_t)set;
   op->index = (uint16_t)index;
   op->u.buf.res = b->buf;
   op->u.buf.off = offset;
   op->u.buf.size = b->size;
   op->u.buf.addr = nmxi_be_vk_buffer_address(b);
   return 0;
}

int
nmxi_be_vk_bind_buffer_offset(nvk_cmdbuf *c, uint32_t set, uint32_t index, size_t offset)
{
   if (set > 1 || index >= NBUF)
      return -1;
   struct be_op *op = rec_op(c, OP_BUF_OFFSET);
   if (!op)
      return -1;
   op->stage = (uint8_t)set;
   op->index = (uint16_t)index;
   op->u.buf.off = offset;
   return 0;
}

int
nmxi_be_vk_bind_texture_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view)
{
   if (set > 1 || index >= NTEX)
      return -1;
   struct be_op *op = rec_op(c, OP_TEX);
   if (!op)
      return -1;
   op->stage = (uint8_t)set;
   op->index = (uint16_t)index;
   op->u.tex.view = view;
   op->u.tex.heap = view ? be_heap_slot_of(view) : 0;
   return 0;
}

int
nmxi_be_vk_bind_storage_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view)
{
   if (set > 1 || index >= NSTEX)
      return -1;
   struct be_op *op = rec_op(c, OP_STEX);
   if (!op)
      return -1;
   op->stage = (uint8_t)set;
   op->index = (uint16_t)index;
   op->u.tex.view = view;
   return 0;
}

int
nmxi_be_vk_bind_sampler(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_sampler *s)
{
   if (set > 1 || index >= NSAMP)
      return -1;
   struct be_op *op = rec_op(c, OP_SAMP);
   if (!op)
      return -1;
   op->stage = (uint8_t)set;
   op->index = (uint16_t)index;
   op->u.samp = s ? s->s : NULL;
   return 0;
}

/* a sampler the plugin parks in a slot for a shader's constexpr sampler: bound like any other here (a Gallium sampler
 * slot costs nothing to rebind), and nothing to hand back afterwards */
int
nmxi_be_vk_bind_parked_sampler(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_sampler *s)
{
   return nmxi_be_vk_bind_sampler(c, set, index, s);
}

void
nmxi_be_vk_parked_samplers_keep(nvk_cmdbuf *c, uint32_t set, uint32_t keep)
{
   (void)c;
   (void)set;
   (void)keep;
}

/* the bindings are taken at each draw: nothing to snapshot */
void
nmxi_be_vk_cmd_bind_set(nvk_cmdbuf *c, nvk_pipeline *p)
{
   (void)c;
   (void)p;
}

void
nmxi_be_vk_cmd_bind_pipeline(nvk_cmdbuf *c, nvk_pipeline *p)
{
   struct be_op *op = p && p->pipe ? rec_op(c, OP_PIPELINE) : NULL;
   if (op)
      op->u.pipe = p->pipe;
}

int
nmxi_be_vk_cmd_vertex_inputs(nvk_cmdbuf *c, const nvk_pipeline *p, const uint32_t *vstride, uint32_t vset)
{
   if (!p || !p->vin_dyn || !vstride)
      return 0;
   uint32_t *s = rec_block(c, NVMTL_NVIN * sizeof *s);
   struct be_op *op = s ? rec_op(c, OP_VSTRIDES) : NULL;
   if (!op)
      return -1;
   for (uint32_t i = 0; i < NVMTL_NVIN; i++)
      s[i] = (vset & (1u << i)) ? vstride[i] : 0;
   op->u.strides = s;
   return 0;
}

/* ---------------------------------------------------------------- dynamic state */

void
nmxi_be_vk_cmd_set_viewport(nvk_cmdbuf *c, float x, float y, float w, float h, float zn, float zf)
{
   struct be_op *op = rec_op(c, OP_VIEWPORT);
   if (!op)
      return;
   if (!(zn >= 0.0f))
      zn = 0.0f;
   else if (zn > 1.0f)
      zn = 1.0f;
   if (!(zf >= 0.0f))
      zf = zf != zf ? 1.0f : 0.0f;
   else if (zf > 1.0f)
      zf = 1.0f;
   const float v[6] = { x, y, w, h, zn, zf };
   memcpy(op->u.f, v, sizeof v);
}

void
nmxi_be_vk_cmd_set_scissor(nvk_cmdbuf *c, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
   struct be_op *op = rec_op(c, OP_SCISSOR);
   if (op) {
      op->u.sc.x = x;
      op->u.sc.y = y;
      op->u.sc.w = w;
      op->u.sc.h = h;
   }
}

void
nmxi_be_vk_cmd_set_cull(nvk_cmdbuf *c, int mode)
{
   struct be_op *op = rec_op(c, OP_CULL);
   if (op)
      op->u.i[0] = mode;
}

int
nmxi_be_vk_cmd_set_topology_restart(nvk_cmdbuf *c, unsigned mtlType, int restart)
{
   if (mtlType > 4)
      return -1;
   struct be_op *op = rec_op(c, OP_TOPO);
   if (!op)
      return -1;
   op->u.i[0] = (int32_t)mtlType;
   op->u.i[1] = restart;
   return 0;
}

void
nmxi_be_vk_cmd_set_blend_color(nvk_cmdbuf *c, const float rgba[4])
{
   struct be_op *op = rgba ? rec_op(c, OP_BLENDCOL) : NULL;
   if (op)
      memcpy(op->u.f, rgba, 4 * sizeof(float));
}

void
nmxi_be_vk_cmd_set_line_width(nvk_cmdbuf *c, float w)
{
   struct be_op *op = rec_op(c, OP_LINEW);
   if (op)
      op->u.f[0] = w;
}

int
nmxi_be_vk_cmd_set_provoking(nvk_cmdbuf *c, int last)
{
   struct be_op *op = rec_op(c, OP_PROVOKE);
   if (op)
      op->u.i[0] = last;
   return op ? 0 : -1;
}

int
nmxi_be_vk_cmd_set_polygon_mode(nvk_cmdbuf *c, int line)
{
   struct be_op *op = rec_op(c, OP_POLY);
   if (op)
      op->u.i[0] = line;
   return op ? 0 : -1;
}

int
nmxi_be_vk_cmd_set_depth_clip(nvk_cmdbuf *c, int clip)
{
   struct be_op *op = rec_op(c, OP_CLIP);
   if (op)
      op->u.i[0] = clip;
   return op ? 0 : -1;
}

void
nmxi_be_vk_cmd_set_stencil_ref(nvk_cmdbuf *c, uint32_t front, uint32_t back)
{
   struct be_op *op = rec_op(c, OP_STENCILREF);
   if (op) {
      op->u.i[0] = (int32_t)front;
      op->u.i[1] = (int32_t)back;
   }
}

void
nmxi_be_vk_cmd_set_depth(nvk_cmdbuf *c, int test, int write, int compare)
{
   struct be_op *op = rec_op(c, OP_DEPTH);
   if (op) {
      op->u.i[0] = test;
      op->u.i[1] = write;
      op->u.i[2] = compare;
   }
}

/* ---------------------------------------------------------------- draws */

void
nmxi_be_vk_cmd_draw(nvk_cmdbuf *c, uint32_t first, uint32_t count, uint32_t instances, uint32_t baseInstance)
{
   struct be_op *op = count ? rec_op(c, OP_DRAW) : NULL;
   if (op) {
      op->u.draw.first = first;
      op->u.draw.count = count;
      op->u.draw.instances = instances ? instances : 1;
      op->u.draw.base_instance = baseInstance;
   }
}

void
nmxi_be_vk_cmd_draw_indexed(nvk_cmdbuf *c, nvk_buffer *idx, size_t offset, uint32_t count, int is32,
                            uint32_t instances, int32_t baseVertex, uint32_t baseInstance)
{
   const uint32_t size = is32 ? 4 : 2;
   if (!idx || !idx->buf || !count || offset % size || offset >= idx->size)
      return;
   struct be_op *op = rec_op(c, OP_DRAW_INDEXED);
   if (op) {
      op->u.dix.res = idx->buf;
      op->u.dix.first = (uint32_t)(offset / size);
      op->u.dix.count = count;
      op->u.dix.size = size;
      op->u.dix.instances = instances ? instances : 1;
      op->u.dix.base_vertex = baseVertex;
      op->u.dix.base_instance = baseInstance;
   }
}

void
nmxi_be_vk_cmd_barrier(nvk_cmdbuf *c)
{
   rec_op(c, OP_BARRIER);
}

void
nmxi_be_vk_cmd_barrier_c2c(nvk_cmdbuf *c)
{
   rec_op(c, OP_BARRIER);
}

/* occlusion queries are not carried yet: nothing to retire */
void
nmxi_be_vk_cmd_retire_occlusion(nvk_cmdbuf *c)
{
   (void)c;
}

/* iris resolves a texture for sampling itself (at each pass for the heap's textures) */
int
nmxi_be_vk_cmd_prepare_sampled_image(nvk_cmdbuf *c, nvk_image *img, int storage)
{
   (void)c;
   (void)img;
   (void)storage;
   return 0;
}

/* ---------------------------------------------------------------- copies and fills */

int
nmxi_be_vk_cmd_copy_buffer(nvk_cmdbuf *c, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size)
{
   if (!src || !src->buf || !dst || !dst->buf || !size || srcOff + size > src->size || dstOff + size > dst->size)
      return -1;
   struct be_op *op = rec_op(c, OP_COPY_BUF);
   if (!op)
      return -1;
   op->u.copy.src = src->buf;
   op->u.copy.dst = dst->buf;
   op->u.copy.soff = srcOff;
   op->u.copy.doff = dstOff;
   op->u.copy.size = size;
   return 0;
}

int
nmxi_be_vk_cmd_fill_buffer(nvk_cmdbuf *c, nvk_buffer *b, size_t offset, size_t size, uint8_t value)
{
   if (!b || !b->buf || !size || offset + size > b->size)
      return -1;
   struct be_op *op = rec_op(c, OP_FILL);
   if (!op)
      return -1;
   op->u.fill.res = b->buf;
   op->u.fill.off = offset;
   op->u.fill.size = size;
   op->u.fill.value = value * 0x01010101u;
   return 0;
}

int
nmxi_be_vk_cmd_write_word(nvk_cmdbuf *c, nvk_buffer *b, size_t offset, uint32_t word)
{
   if (!b || !b->buf || offset + 4 > b->size)
      return -1;
   struct be_op *op = rec_op(c, OP_WORD);
   if (!op)
      return -1;
   op->u.fill.res = b->buf;
   op->u.fill.off = offset;
   op->u.fill.size = 4;
   op->u.fill.value = word;
   return 0;
}

int
nmxi_be_vk_cmd_copy_image_sub3(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy,
                               uint32_t sz, nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy,
                               uint32_t dz, uint32_t w, uint32_t h, uint32_t depth)
{
   if (!src || !src->img || !dst || !dst->img || !w || !h)
      return -1;
   struct be_op *op = rec_op(c, OP_COPY_IMG);
   if (!op)
      return -1;
   op->u.img.src = src->img;
   op->u.img.dst = dst->img;
   op->u.img.slevel = (uint16_t)sl;
   op->u.img.dlevel = (uint16_t)dl;
   op->u.img.sx = sx;
   op->u.img.sy = src->mtl_type == 1 ? ss : sy;
   op->u.img.sz = src->mtl_type == 7 ? sz : (src->mtl_type == 1 ? 0 : ss);
   op->u.img.dx = dx;
   op->u.img.dy = dst->mtl_type == 1 ? ds : dy;
   op->u.img.dz = dst->mtl_type == 7 ? dz : (dst->mtl_type == 1 ? 0 : ds);
   op->u.img.w = w;
   op->u.img.h = h;
   op->u.img.d = depth ? depth : 1;
   return 0;
}

int
nmxi_be_vk_cmd_copy_image_sub(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy,
                              nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
   return nmxi_be_vk_cmd_copy_image_sub3(c, src, sl, ss, sx, sy, 0, dst, dl, ds, dx, dy, 0, w, h, 1);
}

int
nmxi_be_vk_cmd_copy_image(nvk_cmdbuf *c, nvk_image *src, uint32_t sx, uint32_t sy, nvk_image *dst, uint32_t dx,
                          uint32_t dy, uint32_t w, uint32_t h)
{
   return nmxi_be_vk_cmd_copy_image_sub3(c, src, 0, 0, sx, sy, 0, dst, 0, 0, dx, dy, 0, w, h, 1);
}

int
nmxi_be_vk_cmd_clear_image(nvk_cmdbuf *c, nvk_image *img, const float clear[4])
{
   if (!img || !img->img || !clear)
      return -1;
   struct be_op *op = rec_op(c, OP_CLEAR_IMG);
   if (!op)
      return -1;
   op->u.clr.res = img->img;
   op->u.clr.level = 0;
   op->u.clr.layers = img->mtl_type == 7 ? 1 : (img->layers ? img->layers : 1);
   memcpy(op->u.clr.rgba, clear, sizeof op->u.clr.rgba);
   return 0;
}

int
nmxi_be_vk_cmd_copy_buffer_to_image_level_layer(nvk_cmdbuf *c, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                                nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                                uint32_t level, uint32_t layer)
{
   if (!b || !b->buf || !img || !img->img || !w || !h)
      return -1;
   struct be_op *op = rec_op(c, OP_BUF2IMG);
   if (!op)
      return -1;
   op->u.bi = (__typeof__(op->u.bi)) { .buf = b->buf, .img = img->img, .off = off, .row = row_bytes, .x = x, .y = y,
                                   .w = w, .h = h, .level = level, .layer = layer, .bh = img->bh ? img->bh : 1 };
   return 0;
}

int
nmxi_be_vk_cmd_copy_image_to_buffer_level_layer(nvk_cmdbuf *c, nvk_image *img, uint32_t x, uint32_t y, uint32_t w,
                                                uint32_t h, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                                uint32_t level, uint32_t layer)
{
   if (!b || !b->buf || !img || !img->img || !w || !h)
      return -1;
   struct be_op *op = rec_op(c, OP_IMG2BUF);
   if (!op)
      return -1;
   op->u.bi = (__typeof__(op->u.bi)) { .buf = b->buf, .img = img->img, .off = off, .row = row_bytes, .x = x, .y = y,
                                   .w = w, .h = h, .level = level, .layer = layer, .bh = img->bh ? img->bh : 1 };
   return 0;
}

/* the queue-level copies: a command buffer of one, waited for */
int
nmxi_be_vk_copy_buffer(nvk_queue *q, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size)
{
   nvk_cmdbuf c;
   if (nmxi_be_vk_cmd_begin(q, &c))
      return -1;
   if (nmxi_be_vk_cmd_copy_buffer(&c, src, srcOff, dst, dstOff, size)) {
      nmxi_be_vk_cmd_abandon(&c);
      return -1;
   }
   return nmxi_be_vk_submit_wait_at(&c, "copy_buffer");
}

int
nmxi_be_vk_copy_image(nvk_queue *q, nvk_image *src, uint32_t sx, uint32_t sy, nvk_image *dst, uint32_t dx, uint32_t dy,
                      uint32_t w, uint32_t h)
{
   nvk_cmdbuf c;
   if (nmxi_be_vk_cmd_begin(q, &c))
      return -1;
   if (nmxi_be_vk_cmd_copy_image(&c, src, sx, sy, dst, dx, dy, w, h)) {
      nmxi_be_vk_cmd_abandon(&c);
      return -1;
   }
   return nmxi_be_vk_submit_wait_at(&c, "copy_image");
}

/* the aspect of the next depth/stencil copy: colour copies only so far */
void
nmxi_be_vk_copy_aspect_override(uint32_t aspect, uint32_t bpp)
{
   (void)aspect;
   (void)bpp;
}

int
nmxi_be_vk_trace_buffers(nvk_cmdbuf *c, char *out, size_t cap)
{
   (void)c;
   if (out && cap)
      out[0] = 0;
   return 0;
}

/* ---------------------------------------------------------------- replay */

struct be_stage {
   struct { struct pipe_resource *res; uint64_t off, size, addr; } buf[NBUF];
   struct pipe_sampler_view *tex[NTEX];
   uint32_t heap[NTEX];
   struct pipe_sampler_view *stex[NSTEX];
   void *samp[NSAMP];
   bool dirty;
};

struct be_raster {
   int cull, poly, clip, provoke;
   float line_width;
};

static struct {
   struct be_pipeline *pipe, *bound;
   struct be_stage st[2];
   struct be_raster rast;
   int topo, restart;
   int depth_test, depth_write, depth_func;
   uint32_t stencil_ref[2];
   float blend_color[4];
   struct pipe_viewport_state vp;
   struct pipe_scissor_state sc;
   uint32_t fb_w, fb_h;
   uint32_t strides[NVMTL_NVIN];
   bool strides_set;
   bool vp_dirty, sc_dirty, rast_dirty, dsa_dirty, vb_dirty, ve_dirty;
   void *rast_cso, *dsa_cso, *dyn_ve;
   struct pipe_resource *zero;   /* the zero buffer: unbound addresses and the vertex descriptor's gaps */
   uint64_t zero_addr;
   void *default_sampler;
} R;

/* rasterizer and depth CSOs by key, made once */
#define BE_RAST_CACHE 64
static struct { struct be_raster k; void *cso; } g_rast[BE_RAST_CACHE];
static uint32_t g_nrast;
#define BE_DSA_CACHE 32
static struct { int test, write, func; void *cso; } g_dsa[BE_DSA_CACHE];
static uint32_t g_ndsa;

static void *
rast_cso_locked(const struct be_raster *k)
{
   for (uint32_t i = 0; i < g_nrast; i++)
      if (!memcmp(&g_rast[i].k, k, sizeof *k))
         return g_rast[i].cso;
   struct pipe_rasterizer_state rs;
   memset(&rs, 0, sizeof rs);
   const int m = k->cull & 3;
   rs.cull_face = m == 1 ? PIPE_FACE_FRONT : m == 2 ? PIPE_FACE_BACK : PIPE_FACE_NONE;
   rs.front_ccw = (k->cull & 4) ? 1 : 0;
   rs.fill_front = rs.fill_back = k->poly ? PIPE_POLYGON_MODE_LINE : PIPE_POLYGON_MODE_FILL;
   rs.depth_clip_near = rs.depth_clip_far = k->clip ? 1 : 0;
   rs.depth_clamp = k->clip ? 0 : 1;
   rs.flatshade_first = k->provoke ? 0 : 1;
   rs.line_width = k->line_width > 0 ? k->line_width : 1.0f;
   rs.half_pixel_center = 1;
   rs.bottom_edge_rule = 1;
   rs.clip_halfz = 1;   /* Metal's depth range is [0, 1] */
   rs.scissor = 1;
   rs.point_size = 1.0f;
   rs.point_size_per_vertex = 1;
   void *cso = g_be.ctx->create_rasterizer_state(g_be.ctx, &rs);
   if (cso && g_nrast < BE_RAST_CACHE) {
      g_rast[g_nrast].k = *k;
      g_rast[g_nrast++].cso = cso;
   }
   return cso;
}

static void *
dsa_cso_locked(int test, int write, int func)
{
   for (uint32_t i = 0; i < g_ndsa; i++)
      if (g_dsa[i].test == test && g_dsa[i].write == write && g_dsa[i].func == func)
         return g_dsa[i].cso;
   struct pipe_depth_stencil_alpha_state dsa;
   memset(&dsa, 0, sizeof dsa);
   dsa.depth_enabled = test ? 1 : 0;
   dsa.depth_writemask = write ? 1 : 0;
   dsa.depth_func = (unsigned)func;   /* VkCompareOp and PIPE_FUNC share the order */
   void *cso = g_be.ctx->create_depth_stencil_alpha_state(g_be.ctx, &dsa);
   if (cso && g_ndsa < BE_DSA_CACHE) {
      g_dsa[g_ndsa].test = test;
      g_dsa[g_ndsa].write = write;
      g_dsa[g_ndsa].func = func;
      g_dsa[g_ndsa++].cso = cso;
   }
   return cso;
}

static void
replay_init_locked(void)
{
   if (!R.zero) {
      R.zero = pipe_buffer_create(g_be.screen, PIPE_BIND_SHADER_BUFFER | PIPE_BIND_VERTEX_BUFFER, PIPE_USAGE_DEFAULT,
                                  64 * 1024);
      if (R.zero) {
         static const uint32_t zeros[256];
         for (unsigned o = 0; o < 64 * 1024; o += sizeof zeros)
            pipe_buffer_write(g_be.ctx, R.zero, o, sizeof zeros, zeros);
         R.zero_addr = iris_nmx_resource_address(R.zero);
      }
   }
   if (!R.default_sampler) {
      struct pipe_sampler_state s;
      memset(&s, 0, sizeof s);
      s.wrap_s = s.wrap_t = s.wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
      s.min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
      R.default_sampler = g_be.ctx->create_sampler_state(g_be.ctx, &s);
   }
}

/* a command buffer starts from Metal's defaults */
static void
replay_reset_locked(void)
{
   R.pipe = R.bound = NULL;
   memset(R.st, 0, sizeof R.st);
   R.rast = (struct be_raster) { .cull = 0, .poly = 0, .clip = 1, .provoke = 0, .line_width = 1.0f };
   R.topo = 3;
   R.restart = 0;
   R.depth_test = R.depth_write = 0;
   R.depth_func = 7;
   memset(R.stencil_ref, 0, sizeof R.stencil_ref);
   memset(R.blend_color, 0, sizeof R.blend_color);
   R.strides_set = false;
   R.rast_dirty = R.dsa_dirty = R.vb_dirty = R.ve_dirty = true;
   R.vp_dirty = R.sc_dirty = false;
}

static void
replay_viewport(float x, float y, float w, float h, float zn, float zf)
{
   R.vp.scale[0] = w / 2;
   R.vp.scale[1] = -h / 2;   /* Metal's y points up in NDC, down in the framebuffer */
   R.vp.scale[2] = zf - zn;
   R.vp.translate[0] = x + w / 2;
   R.vp.translate[1] = y + h / 2;
   R.vp.translate[2] = zn;
   R.vp.swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X;
   R.vp.swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y;
   R.vp.swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z;
   R.vp.swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W;
   R.vp_dirty = true;
}

static void
replay_pass_locked(const struct be_pass *bp)
{
   struct pipe_context *ctx = g_be.ctx;
   struct pipe_framebuffer_state fb;
   memset(&fb, 0, sizeof fb);
   fb.width = bp->w;
   fb.height = bp->h;
   fb.nr_cbufs = (uint8_t)bp->ncol;
   for (uint32_t i = 0; i < bp->ncol; i++) {
      const struct pipe_sampler_view *v = bp->col[i];
      if (!v)
         continue;
      fb.cbufs[i].texture = v->texture;
      fb.cbufs[i].format = v->format;
      fb.cbufs[i].level = v->u.tex.first_level;
      fb.cbufs[i].first_layer = v->u.tex.first_layer;
      fb.cbufs[i].last_layer = v->u.tex.last_layer;
   }
   if (bp->ds) {
      fb.zsbuf.texture = bp->ds->texture;
      fb.zsbuf.format = bp->ds->format;
      fb.zsbuf.level = bp->ds->u.tex.first_level;
      fb.zsbuf.first_layer = bp->ds->u.tex.first_layer;
      fb.zsbuf.last_layer = bp->ds->u.tex.last_layer;
   }
   ctx->set_framebuffer_state(ctx, &fb);
   R.fb_w = bp->w;
   R.fb_h = bp->h;
   /* the heap's textures resolved for sampling and resident, with the barriers their last writes need */
   iris_nmx_heap_use(ctx, false);
   /* Metal's clear load action: the whole attachment, as Apple clears it */
   for (uint32_t i = 0; i < bp->ncol; i++) {
      if (!bp->col[i] || (bp->load & NVMTL_LOAD_COLOUR(i)))
         continue;
      union pipe_color_union cv;
      memcpy(cv.f, bp->clear[i], sizeof cv.f);
      ctx->clear(ctx, PIPE_CLEAR_COLOR0 << i, 0xffffffffu, 0, NULL, &cv, 0, 0);
   }
   if (bp->ds) {
      unsigned zs = 0;
      if (!(bp->load & NVMTL_LOAD_DEPTH))
         zs |= PIPE_CLEAR_DEPTH;
      if (util_format_has_stencil(util_format_description(bp->ds->format)) && !(bp->load & NVMTL_LOAD_STENCIL))
         zs |= PIPE_CLEAR_STENCIL;
      if (zs)
         ctx->clear(ctx, zs, 0, 0xff, NULL, NULL, bp->clear_depth, bp->clear_stencil);
   }
   /* the pass's default viewport and scissor: the whole render area */
   replay_viewport(0, 0, (float)bp->w, (float)bp->h, 0, 1);
   R.sc = (struct pipe_scissor_state) { 0, 0, bp->w, bp->h };
   R.sc_dirty = true;
}

/* a stage's bindings into iris, for the shader that reads them (use) */
static void
replay_stage_locked(mesa_shader_stage stage, struct be_stage *st, const struct nmxi_shader_use *use)
{
   struct pipe_context *ctx = g_be.ctx;
   /* storage buffers: buffer(n), and the address table at 31 */
   const unsigned nsb = use->ssbos < NBUF ? use->ssbos : NBUF;
   if (nsb) {
      struct pipe_shader_buffer sb[NBUF];
      struct pipe_resource *table_res = NULL;
      memset(sb, 0, sizeof sb);
      for (unsigned i = 0; i < nsb; i++) {
         if (st->buf[i].res) {
            sb[i].buffer = st->buf[i].res;
            sb[i].buffer_offset = (unsigned)st->buf[i].off;
            sb[i].buffer_size = (unsigned)(st->buf[i].size - st->buf[i].off);
         } else {
            sb[i].buffer = R.zero;
            sb[i].buffer_size = 64 * 1024;
         }
      }
      if (nsb == NBUF) {
         unsigned off = 0;
         uint64_t *t = NULL;
         u_upload_alloc_ref(ctx->stream_uploader, 0, TABLE_BYTES, 256, &off, &table_res, (void **)&t);
         if (t) {
            const uint64_t self = iris_nmx_resource_address(table_res) + off;
            for (unsigned i = 0; i < NBUF; i++) {
               t[i] = st->buf[i].res ? st->buf[i].addr + st->buf[i].off : R.zero_addr;
               t[NBUF + i] = self + i * 8;
            }
            for (unsigned i = 0; i < NTEX; i++)
               t[2 * NBUF + i] = st->tex[i] ? st->heap[i] : 0;
            sb[NBUF - 1].buffer = table_res;
            sb[NBUF - 1].buffer_offset = off;
            sb[NBUF - 1].buffer_size = TABLE_BYTES;
         }
      }
      ctx->set_shader_buffers(ctx, stage, 0, nsb, sb, 0);
      pipe_resource_reference(&table_res, NULL);
   }
   if (use->samplers) {
      void *s[NSAMP];
      const unsigned n = use->samplers < NSAMP ? use->samplers : NSAMP;
      for (unsigned i = 0; i < n; i++)
         s[i] = st->samp[i] ? st->samp[i] : R.default_sampler;
      ctx->bind_sampler_states(ctx, stage, 0, n, s);
   }
   if (use->textures) {
      const unsigned n = use->textures < NTEX ? use->textures : NTEX;
      ctx->set_sampler_views(ctx, stage, 0, n, 0, st->tex);
   }
   if (use->images) {
      struct pipe_image_view iv[16];
      const unsigned n = use->images < 16 ? use->images : 16;
      memset(iv, 0, sizeof iv);
      for (unsigned i = 0; i < n; i++) {
         const struct pipe_sampler_view *v = st->stex[i];
         if (!v)
            continue;
         iv[i].resource = v->texture;
         iv[i].format = v->format;
         iv[i].access = iv[i].shader_access = PIPE_IMAGE_ACCESS_READ_WRITE;
         iv[i].u.tex.level = v->u.tex.first_level;
         iv[i].u.tex.first_layer = v->u.tex.first_layer;
         iv[i].u.tex.last_layer = v->u.tex.last_layer;
      }
      ctx->set_shader_images(ctx, stage, 0, n, 0, iv);
   }
   st->dirty = false;
}

/* everything a draw needs that changed since the last one */
static bool
replay_prepare_draw_locked(void)
{
   struct pipe_context *ctx = g_be.ctx;
   struct be_pipeline *p = R.pipe;
   if (!p || p->compute)
      return false;
   if (R.bound != p) {
      ctx->bind_vs_state(ctx, p->vs);
      ctx->bind_fs_state(ctx, p->fs);
      ctx->bind_blend_state(ctx, p->blend);
      R.bound = p;
      R.st[0].dirty = R.st[1].dirty = true;
      R.vb_dirty = R.ve_dirty = true;
   }
   if (R.ve_dirty) {
      void *ve = p->ve;
      if (p->vin_dyn && R.strides_set && p->nve) {
         struct pipe_vertex_element e[32];
         memcpy(e, p->ve_desc, p->nve * sizeof e[0]);
         for (uint32_t i = 0; i < p->nve; i++)
            if (e[i].vertex_buffer_index < NVMTL_NVIN && (p->vin_dyn & (1u << e[i].vertex_buffer_index)))
               e[i].src_stride = (uint16_t)R.strides[e[i].vertex_buffer_index];
         if (R.dyn_ve)
            ctx->delete_vertex_elements_state(ctx, R.dyn_ve);
         R.dyn_ve = ctx->create_vertex_elements_state(ctx, p->nve, e);
         ve = R.dyn_ve;
      }
      if (ve)
         ctx->bind_vertex_elements_state(ctx, ve);
      R.ve_dirty = false;
   }
   if (R.rast_dirty) {
      void *cso = rast_cso_locked(&R.rast);
      if (cso != R.rast_cso)
         ctx->bind_rasterizer_state(ctx, cso);
      R.rast_cso = cso;
      R.rast_dirty = false;
   }
   if (R.dsa_dirty) {
      void *cso = dsa_cso_locked(R.depth_test, R.depth_write, R.depth_func);
      if (cso != R.dsa_cso)
         ctx->bind_depth_stencil_alpha_state(ctx, cso);
      R.dsa_cso = cso;
      R.dsa_dirty = false;
   }
   if (R.vp_dirty) {
      ctx->set_viewport_states(ctx, 0, 1, &R.vp);
      R.vp_dirty = false;
   }
   if (R.sc_dirty) {
      ctx->set_scissor_states(ctx, 0, 1, &R.sc);
      R.sc_dirty = false;
   }
   if (R.st[0].dirty)
      replay_stage_locked(MESA_SHADER_VERTEX, &R.st[0], &p->vu);
   if (R.st[1].dirty)
      replay_stage_locked(MESA_SHADER_FRAGMENT, &R.st[1], &p->fu);
   if (R.vb_dirty) {
      struct pipe_vertex_buffer vb[32];
      unsigned n = 0;
      memset(vb, 0, sizeof vb);
      for (unsigned i = 0; i < NVMTL_NVIN; i++)
         if (p->vin_mask & (1u << i)) {
            struct pipe_resource *res = R.st[0].buf[i].res ? R.st[0].buf[i].res : R.zero;
            pipe_resource_reference(&vb[i].buffer.resource, res);   /* set_vertex_buffers takes the references */
            vb[i].buffer_offset = R.st[0].buf[i].res ? (unsigned)R.st[0].buf[i].off : 0;
            n = i + 1;
         }
      pipe_resource_reference(&vb[BE_ZERO_VB].buffer.resource, R.zero);
      n = BE_ZERO_VB + 1;
      for (unsigned i = 0; i < n; i++)
         if (!vb[i].buffer.resource)
            pipe_resource_reference(&vb[i].buffer.resource, R.zero);
      ctx->set_vertex_buffers(ctx, n, vb);
      R.vb_dirty = false;
   }
   return true;
}

static enum mesa_prim
be_prim(int mtl)
{
   static const enum mesa_prim T[5] = { MESA_PRIM_POINTS, MESA_PRIM_LINES, MESA_PRIM_LINE_STRIP, MESA_PRIM_TRIANGLES,
                                        MESA_PRIM_TRIANGLE_STRIP };
   return mtl >= 0 && mtl < 5 ? T[mtl] : MESA_PRIM_TRIANGLES;
}

static void
replay_locked(struct be_cmd *r)
{
   struct pipe_context *ctx = g_be.ctx;
   replay_init_locked();
   replay_reset_locked();
   for (uint32_t k = 0; k < r->n; k++) {
      const struct be_op *op = &r->ops[k];
      switch (op->kind) {
      case OP_PASS:
         replay_pass_locked(op->u.pass);
         break;
      case OP_END_PASS:
         break;
      case OP_PIPELINE:
         R.pipe = op->u.pipe;
         break;
      case OP_BUF: {
         struct be_stage *st = &R.st[op->stage];
         st->buf[op->index].res = op->u.buf.res;
         st->buf[op->index].off = op->u.buf.off;
         st->buf[op->index].size = op->u.buf.size;
         st->buf[op->index].addr = op->u.buf.addr;
         st->dirty = true;
         if (op->stage == 0)
            R.vb_dirty = true;
         break;
      }
      case OP_BUF_OFFSET:
         R.st[op->stage].buf[op->index].off = op->u.buf.off;
         R.st[op->stage].dirty = true;
         if (op->stage == 0)
            R.vb_dirty = true;
         break;
      case OP_TEX:
         R.st[op->stage].tex[op->index] = op->u.tex.view;
         R.st[op->stage].heap[op->index] = op->u.tex.heap;
         R.st[op->stage].dirty = true;
         break;
      case OP_STEX:
         R.st[op->stage].stex[op->index] = op->u.tex.view;
         R.st[op->stage].dirty = true;
         break;
      case OP_SAMP:
         R.st[op->stage].samp[op->index] = op->u.samp;
         R.st[op->stage].dirty = true;
         break;
      case OP_VSTRIDES:
         memcpy(R.strides, op->u.strides, sizeof R.strides);
         R.strides_set = true;
         R.ve_dirty = true;
         break;
      case OP_VIEWPORT:
         replay_viewport(op->u.f[0], op->u.f[1], op->u.f[2], op->u.f[3], op->u.f[4], op->u.f[5]);
         break;
      case OP_SCISSOR: {
         int32_t x0 = op->u.sc.x < 0 ? 0 : op->u.sc.x, y0 = op->u.sc.y < 0 ? 0 : op->u.sc.y;
         int64_t x1 = (int64_t)op->u.sc.x + op->u.sc.w, y1 = (int64_t)op->u.sc.y + op->u.sc.h;
         if (x1 > R.fb_w)
            x1 = R.fb_w;
         if (y1 > R.fb_h)
            y1 = R.fb_h;
         R.sc = (struct pipe_scissor_state) { (unsigned)x0, (unsigned)y0, (unsigned)(x1 > x0 ? x1 : x0),
                                              (unsigned)(y1 > y0 ? y1 : y0) };
         R.sc_dirty = true;
         break;
      }
      case OP_CULL:
         R.rast.cull = op->u.i[0];
         R.rast_dirty = true;
         break;
      case OP_TOPO:
         R.topo = op->u.i[0];
         R.restart = op->u.i[1];
         break;
      case OP_BLENDCOL: {
         struct pipe_blend_color bc;
         memcpy(bc.color, op->u.f, sizeof bc.color);
         ctx->set_blend_color(ctx, &bc);
         break;
      }
      case OP_LINEW:
         R.rast.line_width = op->u.f[0];
         R.rast_dirty = true;
         break;
      case OP_PROVOKE:
         R.rast.provoke = op->u.i[0];
         R.rast_dirty = true;
         break;
      case OP_POLY:
         R.rast.poly = op->u.i[0];
         R.rast_dirty = true;
         break;
      case OP_CLIP:
         R.rast.clip = op->u.i[0];
         R.rast_dirty = true;
         break;
      case OP_STENCILREF: {
         struct pipe_stencil_ref sr = { { (uint8_t)op->u.i[0], (uint8_t)op->u.i[1] } };
         ctx->set_stencil_ref(ctx, sr);
         break;
      }
      case OP_DEPTH:
         R.depth_test = op->u.i[0];
         R.depth_write = op->u.i[1];
         R.depth_func = op->u.i[2];
         R.dsa_dirty = true;
         break;
      case OP_DRAW: {
         if (!replay_prepare_draw_locked())
            break;
         struct pipe_draw_info info;
         memset(&info, 0, sizeof info);
         info.mode = be_prim(R.topo);
         info.start_instance = op->u.draw.base_instance;
         info.instance_count = op->u.draw.instances;
         const struct pipe_draw_start_count_bias d = { op->u.draw.first, op->u.draw.count, 0 };
         ctx->draw_vbo(ctx, &info, 0, NULL, &d, 1);
         break;
      }
      case OP_DRAW_INDEXED: {
         if (!replay_prepare_draw_locked())
            break;
         struct pipe_draw_info info;
         memset(&info, 0, sizeof info);
         info.mode = be_prim(R.topo);
         info.index_size = (uint16_t)op->u.dix.size;
         info.index.resource = op->u.dix.res;
         const int strip = R.topo == 2 || R.topo == 4;
         info.primitive_restart = strip && R.restart != 1;
         info.restart_index = op->u.dix.size == 4 ? 0xffffffffu : 0xffffu;
         info.start_instance = op->u.dix.base_instance;
         info.instance_count = op->u.dix.instances;
         const struct pipe_draw_start_count_bias d = { op->u.dix.first, op->u.dix.count, op->u.dix.base_vertex };
         ctx->draw_vbo(ctx, &info, 0, NULL, &d, 1);
         break;
      }
      case OP_BARRIER:
         ctx->memory_barrier(ctx, PIPE_BARRIER_ALL);
         break;
      case OP_COPY_BUF: {
         struct pipe_box box;
         u_box_1d((int)op->u.copy.soff, (int)op->u.copy.size, &box);
         ctx->resource_copy_region(ctx, op->u.copy.dst, 0, (unsigned)op->u.copy.doff, 0, 0, op->u.copy.src, 0, &box);
         break;
      }
      case OP_FILL:
      case OP_WORD:
         ctx->clear_buffer(ctx, op->u.fill.res, (unsigned)op->u.fill.off, (unsigned)op->u.fill.size, &op->u.fill.value, 4);
         break;
      case OP_COPY_IMG: {
         struct pipe_box box;
         u_box_3d((int)op->u.img.sx, (int)op->u.img.sy, (int)op->u.img.sz, (int)op->u.img.w, (int)op->u.img.h,
                  (int)op->u.img.d, &box);
         ctx->resource_copy_region(ctx, op->u.img.dst, op->u.img.dlevel, op->u.img.dx, op->u.img.dy, op->u.img.dz,
                                   op->u.img.src, op->u.img.slevel, &box);
         break;
      }
      case OP_CLEAR_IMG: {
         struct pipe_resource *res = op->u.clr.res;
         struct pipe_box box;
         u_box_3d(0, 0, 0, (int)res->width0, (int)res->height0,
                  (int)(res->target == PIPE_TEXTURE_3D ? res->depth0 : op->u.clr.layers), &box);
         union pipe_color_union cv;
         memcpy(cv.f, op->u.clr.rgba, sizeof cv.f);
         uint8_t packed[16];
         util_pack_color_union(res->format, (union util_color *)packed, &cv);
         ctx->clear_texture(ctx, res, op->u.clr.level, &box, packed);
         break;
      }
      case OP_BUF2IMG:
      case OP_IMG2BUF: {
         /* through the CPU: rare (texture uploads from a buffer, readbacks into one) */
         struct pipe_box box;
         u_box_3d((int)op->u.bi.x, (int)op->u.bi.y, (int)op->u.bi.layer, (int)op->u.bi.w, (int)op->u.bi.h, 1, &box);
         struct pipe_transfer *bx = NULL, *ix = NULL;
         const uint32_t rows = (op->u.bi.h + op->u.bi.bh - 1) / op->u.bi.bh;
         const unsigned span = op->u.bi.row * rows;
         uint8_t *bm = pipe_buffer_map_range(ctx, op->u.bi.buf, (unsigned)op->u.bi.off, span,
                                             op->kind == OP_BUF2IMG ? PIPE_MAP_READ : PIPE_MAP_WRITE, &bx);
         if (!bm)
            break;
         if (op->kind == OP_BUF2IMG) {
            ctx->texture_subdata(ctx, op->u.bi.img, op->u.bi.level, PIPE_MAP_WRITE, &box, bm, op->u.bi.row,
                                 (uintptr_t)span);
         } else {
            const uint8_t *im = ctx->texture_map(ctx, op->u.bi.img, op->u.bi.level, PIPE_MAP_READ, &box, &ix);
            if (im) {
               for (uint32_t y = 0; y < rows; y++)
                  memcpy(bm + (size_t)y * op->u.bi.row, im + (size_t)y * ix->stride,
                         ix->stride < op->u.bi.row ? ix->stride : op->u.bi.row);
               ctx->texture_unmap(ctx, ix);
            }
         }
         pipe_buffer_unmap(ctx, bx);
         break;
      }
      default:
         break;
      }
   }
   /* nothing of this command buffer stays bound into the next one's replay */
   ctx->set_framebuffer_state(ctx, &(struct pipe_framebuffer_state) { 0 });
}
