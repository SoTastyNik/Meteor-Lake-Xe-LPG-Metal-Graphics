/*
 * NullMoth / MateBook 14 (option B1), stage 4.2: the Metal plugin's GPU backend on iris - the seam nvmtl_vk.h
 * implemented with Gallium instead of Vulkan, picked per process (NVMTL_BACKEND=iris). The plugin's structs keep
 * their shape; their opaque handles hold Gallium objects here:
 *   nvk_buffer.buf, .mem   struct pipe_resource * (a PIPE_BUFFER); .map its persistent CPU pointer when host-visible
 *   nvk_image.img, .mem    struct pipe_resource * (a texture); .view its default struct pipe_sampler_view *
 *   image views            struct pipe_sampler_view *
 *   nvk_sampler.s          a sampler state CSO
 *   bindless slots         the screen's heap (iris_nmx_heap_set): slot n is handle n * 64 in the translated shaders
 *
 * One iris screen and context per process (nmxi_open on the NullMoth render node). Every function the plugin's
 * Objective-C side may call from any thread takes g_be.lock around the context; screen calls need no lock.
 *
 * 4.2a: the device, buffers; images, views, samplers, image data, the bindless heap; heaps and what is placed
 * in them, imported pages, textures over buffers (IOSurfaces).
 * SPDX-License-Identifier: MIT
 */
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "nmxi_be.h"
#include "nvmtl_desktop_policy.h"
#include "nmxi.h"

#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "drm-uapi/drm_fourcc.h"
#include "util/box.h"
#include "util/u_inlines.h"
#include "vulkan/util/vk_format.h"

/* iris (iris_context.c, NullMoth additions) */
uint64_t iris_nmx_resource_address(struct pipe_resource *res);
struct pipe_resource *iris_nmx_resource_on(struct pipe_screen *pscreen, const struct pipe_resource *templ,
                                           struct pipe_resource *backing, uint64_t offset,
                                           uint64_t modifier, uint32_t row_pitch);
bool iris_nmx_texture_layout(struct pipe_screen *pscreen, const struct pipe_resource *templ,
                             uint64_t *size, uint64_t *align);
void *iris_nmx_buffer_map(struct pipe_resource *res);
uint32_t iris_nmx_heap_slots(struct pipe_screen *pscreen);
bool iris_nmx_heap_set(struct pipe_context *ctx, uint32_t slot, struct pipe_sampler_view *view);

struct pipe_context *nmxi_pipe_context(struct nmxi *n);   /* nmxi.c */
struct pipe_screen *nmxi_pipe_screen(struct nmxi *n);     /* nmxi.c */

#define NMXI_PCI_DEVICE 0x7d55   /* the MateBook 14's Arc (MTL-H); the plugin's policies are keyed on it */

static struct {
   pthread_mutex_t lock;
   int state;                    /* 1 up, -1 down */
   int fd;
   struct nmxi *n;
   struct pipe_screen *screen;
   struct pipe_context *ctx;
   char name[128];
   _Atomic uint64_t alloc_bytes;
} g_be = { .lock = PTHREAD_MUTEX_INITIALIZER };
static pthread_once_t g_be_once = PTHREAD_ONCE_INIT;

#define BE_LOG(...) syslog(LOG_ERR, "NullMoth: iris backend: " __VA_ARGS__)

static void
be_initialize_once(void)
{
   g_be.state = -1;
   g_be.fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
   if (g_be.fd < 0) {
      BE_LOG("cannot open /dev/dri/renderD128");
      return;
   }
   g_be.n = nmxi_open(g_be.fd);
   if (!g_be.n) {
      BE_LOG("iris did not open the render node");
      return;
   }
   g_be.screen = nmxi_pipe_screen(g_be.n);
   g_be.ctx = nmxi_pipe_context(g_be.n);
   snprintf(g_be.name, sizeof g_be.name, "%s", nmxi_device_name(g_be.n));
   g_be.state = 1;
   BE_LOG("up on %s (%s)", g_be.name, getprogname());
}

/* ---------------------------------------------------------------- the device */

int
nmxi_be_vk_init(void)
{
   pthread_once(&g_be_once, be_initialize_once);
   return g_be.state == 1 ? 0 : -1;
}

const char *
nmxi_be_vk_device_name(void)
{
   return nmxi_be_vk_init() == 0 ? g_be.name : "(iris down)";
}

uint16_t
nmxi_be_vk_set_accelerator(mach_port_t accelerator)
{
   (void)accelerator;
   return 0x8086;
}

int
nmxi_be_vk_windowserver_serial(void)
{
   return nvmtl_windowserver_serial_policy(0x8086, NMXI_PCI_DEVICE, getprogname());
}

/* MTL's limits as ANV reports them (the Vulkan backend reads them from VkPhysicalDeviceLimits) */
void
nmxi_be_vk_limits(uint32_t *layers, uint32_t *shared_bytes, uint32_t wg[3], uint32_t *wg_inv, uint32_t *sm)
{
   const int up = nmxi_be_vk_init() == 0;
   if (layers)
      *layers = up ? 2048 : 0;
   if (shared_bytes)
      *shared_bytes = up ? 64 * 1024 : 0;
   if (wg) {
      wg[0] = wg[1] = wg[2] = up ? 1024 : 0;
      if (up)
         wg[2] = 64;
   }
   if (wg_inv)
      *wg_inv = up ? 1024 : 0;
   if (sm)
      *sm = up ? 8 : 0;   /* Xe-cores of the 125H's Arc */
}

void
nmxi_be_vk_pubcaps(uint32_t *color_samples, uint32_t *depth_samples, uint64_t *max_storage_range, uint64_t *linear_align)
{
   const int up = nmxi_be_vk_init() == 0;
   if (color_samples)
      *color_samples = up ? 0x1 | 0x2 | 0x4 | 0x8 | 0x10 : 0;   /* 1, 2, 4, 8, 16 */
   if (depth_samples)
      *depth_samples = up ? 0x1 | 0x2 | 0x4 | 0x8 | 0x10 : 0;
   if (max_storage_range)
      *max_storage_range = up ? (1ull << 30) : 0;
   if (linear_align)
      *linear_align = up ? 128 : 0;
}

int
nmxi_be_vk_has_unified_memory(void)
{
   return nmxi_be_vk_init() == 0;   /* an integrated GPU: all memory is shared */
}

uint64_t
nmxi_be_vk_vram_bytes(void)
{
   if (nmxi_be_vk_init())
      return 0;
   uint64_t total = 0;
   const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
   if (pages > 0 && page > 0)
      total = (uint64_t)pages * (uint64_t)page;
   return total / 4 * 3;   /* what ANV advertises for a shared heap */
}

uint64_t
nmxi_be_vk_working_set(void)
{
   return nmxi_be_vk_vram_bytes() / 10 * 7;   /* the Vulkan backend's shared-heap estimate without a budget */
}

uint64_t
nmxi_be_vk_vram_free_now(void)
{
   const uint64_t total = nmxi_be_vk_vram_bytes(), used = atomic_load(&g_be.alloc_bytes);
   return total > used ? total - used : 0;
}

uint64_t
nmxi_be_vk_vram_headroom(void)
{
   return nmxi_be_vk_vram_free_now();
}

int
nmxi_be_vk_vram_room(uint64_t want)
{
   return nmxi_be_vk_vram_free_now() >= want;
}

size_t
nmxi_be_vk_allocated_bytes(void)
{
   return (size_t)atomic_load(&g_be.alloc_bytes);
}

int nmxi_be_vk_rt_available(void) { return 0; }
int nmxi_be_vk_texel_on(void) { return 0; }
int nmxi_be_vk_dual_src(void) { return nmxi_be_vk_init() == 0; }
int nmxi_be_vk_have_provoking_last(void) { return nmxi_be_vk_init() == 0; }
size_t nmxi_be_vk_host_import_align(void) { return 4096; }

/* ---------------------------------------------------------------- buffers */

/* every use a Metal buffer may have: storage, uniform, vertex, index, indirect, texel, copies */
#define BE_BUFFER_BIND (PIPE_BIND_SHADER_BUFFER | PIPE_BIND_CONSTANT_BUFFER | PIPE_BIND_VERTEX_BUFFER | \
                        PIPE_BIND_INDEX_BUFFER | PIPE_BIND_COMMAND_ARGS_BUFFER | PIPE_BIND_SAMPLER_VIEW | \
                        PIPE_BIND_SHADER_IMAGE)

int
nmxi_be_vk_buffer_create(size_t size, int host_visible, nvk_buffer *out)
{
   memset(out, 0, sizeof *out);
   if (nmxi_be_vk_init() || !size || size > UINT32_MAX)
      return -1;
   const struct pipe_resource templ = {
      .target = PIPE_BUFFER,
      .format = PIPE_FORMAT_R8_UNORM,
      .width0 = (unsigned)size, .height0 = 1, .depth0 = 1, .array_size = 1,
      .bind = BE_BUFFER_BIND,
      .usage = host_visible ? PIPE_USAGE_STAGING : PIPE_USAGE_DEFAULT,
      .flags = host_visible ? PIPE_RESOURCE_FLAG_MAP_PERSISTENT | PIPE_RESOURCE_FLAG_MAP_COHERENT : 0,
   };
   struct pipe_resource *res = g_be.screen->resource_create(g_be.screen, &templ);
   if (!res) {
      BE_LOG("resource_create refused a %zu-byte buffer", size);
      return -1;
   }
   void *map = NULL;
   if (host_visible && !(map = iris_nmx_buffer_map(res))) {
      BE_LOG("a %zu-byte host-visible buffer could not be mapped", size);
      pipe_resource_reference(&res, NULL);
      return -1;
   }
   static _Atomic uint64_t sequence;
   out->buf = res;
   out->mem = res;   /* "has memory of its own" to the plugin */
   out->map = map;
   out->size = size;
   out->alloc = size;
   out->sysmem = 1;
   out->memtype1 = host_visible ? 2 : 1;
   out->trace_id = atomic_fetch_add(&sequence, 1) + 1;
   atomic_fetch_add(&g_be.alloc_bytes, size);
   return 0;
}

void
nmxi_be_vk_buffer_destroy(nvk_buffer *b)
{
   if (!b || !b->buf)
      return;
   struct pipe_resource *res = b->buf;
   if (b->alloc)
      atomic_fetch_sub(&g_be.alloc_bytes, b->alloc);
   pipe_resource_reference(&res, NULL);
   memset(b, 0, sizeof *b);
}

/* the Vulkan backend parks small buffers for reuse; iris's own bucket cache does that here */
void
nmxi_be_vk_buffer_retire(nvk_buffer *b)
{
   nmxi_be_vk_buffer_destroy(b);
}

uint64_t
nmxi_be_vk_buffer_address(nvk_buffer *b)
{
   if (!b || !b->buf)
      return 0;
   if (__atomic_load_n(&b->bda_buf, __ATOMIC_ACQUIRE) == b->buf)
      return __atomic_load_n(&b->bda, __ATOMIC_RELAXED);
   const uint64_t a = iris_nmx_resource_address(b->buf);   /* a placed buffer's offset is in its resource already */
   __atomic_store_n(&b->bda, a, __ATOMIC_RELAXED);
   __atomic_store_n(&b->bda_buf, b->buf, __ATOMIC_RELEASE);
   return a;
}

int
nmxi_be_vk_buffer_size_align(size_t size, size_t *out_size, size_t *out_align)
{
   if (nmxi_be_vk_init())
      return -1;
   *out_size = (size + 63) & ~(size_t)63;
   *out_align = 64;
   return 0;
}

/* ---------------------------------------------------------------- formats */

/* the plugin speaks VkFormat; Mesa's own table maps it */
static enum pipe_format
be_format(uint32_t vkfmt)
{
   return vk_format_to_pipe_format((VkFormat)vkfmt);
}

int
nmxi_be_vk_format_is_storage(uint32_t vkfmt)
{
   const enum pipe_format f = be_format(vkfmt);
   return nmxi_be_vk_init() == 0 && f != PIPE_FORMAT_NONE &&
          g_be.screen->is_format_supported(g_be.screen, f, PIPE_TEXTURE_2D, 0, 0, PIPE_BIND_SHADER_IMAGE);
}

/* the BC formats the plugin knows (VkFormat 131-146): 4x4 blocks of 8 or 16 bytes, as nvmtl_vk_format_block */
static int
be_format_block(uint32_t f, uint32_t *bw, uint32_t *bh, uint32_t *block_bytes)
{
   if (f >= 131 && f <= 146) {
      *bw = *bh = 4;
      *block_bytes = (f <= 134 || f == 139 || f == 140) ? 8 : 16;
      return 1;
   }
   *bw = *bh = 1;
   *block_bytes = 0;
   return 0;
}

/* ---------------------------------------------------------------- images */

static enum pipe_texture_target
be_target(uint32_t mtl_type)
{
   switch (mtl_type) {
   case 0: return PIPE_TEXTURE_1D;
   case 1: return PIPE_TEXTURE_1D_ARRAY;
   case 3: return PIPE_TEXTURE_2D_ARRAY;
   case 5: return PIPE_TEXTURE_CUBE;
   case 6: return PIPE_TEXTURE_CUBE_ARRAY;
   case 7: return PIPE_TEXTURE_3D;
   default: return PIPE_TEXTURE_2D;
   }
}

/* a sampler view; a8: the R8 data of an A8 texture read as alpha (0, 0, 0, R), as the Vulkan backend swizzles it.
 * swz: Metal's MTLTextureSwizzle (zero, one, red, green, blue, alpha), NULL for identity. Called with g_be.lock. */
static struct pipe_sampler_view *
be_view_locked(struct pipe_resource *res, enum pipe_format format, enum pipe_texture_target target, int a8,
               uint32_t base_level, uint32_t levels, uint32_t base_layer, uint32_t layers, const uint8_t swz[4])
{
   static const unsigned char from_mtl[6] = { PIPE_SWIZZLE_0, PIPE_SWIZZLE_1, PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y,
                                              PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W };
   struct pipe_sampler_view templ;
   memset(&templ, 0, sizeof templ);
   templ.format = format;
   templ.target = target;
   templ.u.tex.first_level = base_level;
   templ.u.tex.last_level = base_level + levels - 1;
   templ.u.tex.first_layer = target == PIPE_TEXTURE_3D ? 0 : base_layer;
   templ.u.tex.last_layer = target == PIPE_TEXTURE_3D ? 0 : base_layer + layers - 1;
   unsigned char s[4] = { PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W };
   if (a8) {
      s[0] = s[1] = s[2] = PIPE_SWIZZLE_0;
      s[3] = PIPE_SWIZZLE_X;
   }
   if (swz) {
      unsigned char c[4];
      for (int i = 0; i < 4; i++) {
         const unsigned char want = swz[i] < 6 ? from_mtl[swz[i]] : (unsigned char)(PIPE_SWIZZLE_X + i);
         c[i] = want <= PIPE_SWIZZLE_W ? s[want] : want;   /* composed with the A8 swizzle */
      }
      memcpy(s, c, sizeof s);
   }
   templ.swizzle_r = s[0];
   templ.swizzle_g = s[1];
   templ.swizzle_b = s[2];
   templ.swizzle_a = s[3];
   return g_be.ctx->create_sampler_view(g_be.ctx, res, &templ);
}

static void be_view_forget(void *view);

/* a texture, its own memory or placed in a heap at offset (heap NULL: its own) */
static int
be_image_make(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type,
              uint32_t layers, nvk_heap *heap, size_t offset, nvk_image *out)
{
   memset(out, 0, sizeof *out);
   if (!layers || (mtl_type < 2 && h != 1) || mtl_type == 4 || mtl_type > 7 ||
       ((mtl_type == 0 || mtl_type == 2) && layers != 1) || (mtl_type == 5 && layers != 6) || (mtl_type == 6 && layers % 6)) {
      BE_LOG("image_create: textureType %u with %u layer(s) is not carried", mtl_type, layers);
      return -1;
   }
   if (nmxi_be_vk_init())
      return -1;
   const enum pipe_format format = be_format(vkfmt);
   if (format == PIPE_FORMAT_NONE) {
      BE_LOG("image_create: VkFormat %u has no Gallium format", vkfmt);
      return -1;
   }
   if (!mips)
      mips = 1;
   uint32_t bw = 1, bh = 1, block = 0;
   const int compressed = be_format_block(vkfmt, &bw, &bh, &block);
   storage = storage && !a8 && !compressed && nmxi_be_vk_format_is_storage(vkfmt);
   const enum pipe_texture_target target = be_target(mtl_type);
   const struct pipe_resource templ = {
      .target = target, .format = format,
      .width0 = w, .height0 = h, .depth0 = mtl_type == 7 ? layers : 1,
      .array_size = mtl_type == 7 ? 1 : layers,
      .last_level = mips - 1,
      .bind = PIPE_BIND_SAMPLER_VIEW | (compressed ? 0 : PIPE_BIND_RENDER_TARGET) | (storage ? PIPE_BIND_SHADER_IMAGE : 0),
      .usage = PIPE_USAGE_DEFAULT,
   };
   struct pipe_resource *res;
   if (heap) {
      uint64_t need = 0, align = 0;
      if (!heap->mem || !iris_nmx_texture_layout(g_be.screen, &templ, &need, &align) || offset % align ||
          offset + need > heap->size) {
         BE_LOG("image_create(placed): %ux%u VkFormat %u needs %llu B aligned %llu at %zu of a %zu-byte heap - refused",
                w, h, vkfmt, (unsigned long long)need, (unsigned long long)align, offset, heap->size);
         return -1;
      }
      res = iris_nmx_resource_on(g_be.screen, &templ, heap->mem, offset, DRM_FORMAT_MOD_INVALID, 0);
   } else {
      res = g_be.screen->resource_create(g_be.screen, &templ);
   }
   if (!res) {
      BE_LOG("image_create: no resource for %ux%u x%u, VkFormat %u, %u level(s)", w, h, layers, vkfmt, mips);
      return -1;
   }
   pthread_mutex_lock(&g_be.lock);
   struct pipe_sampler_view *view = be_view_locked(res, format, target, a8, 0, mips, 0, mtl_type == 7 ? 1 : layers, NULL);
   pthread_mutex_unlock(&g_be.lock);
   if (!view) {
      pipe_resource_reference(&res, NULL);
      return -1;
   }
   const uint64_t bytes = (uint64_t)w * h * (bpp ? bpp : 4) * layers * (mips > 1 ? 4 : 3) / 3;
   out->img = res;
   out->mem = res;
   out->view = view;
   out->w = w;
   out->h = h;
   out->mips = mips;
   out->fmt = vkfmt;
   out->bpp = compressed ? block : (bpp ? bpp : 4);
   out->bw = bw;
   out->bh = bh;
   out->storage = storage ? 1 : 0;
   out->mtl_type = mtl_type;
   out->layers = layers;
   out->samples = 1;
   out->sysmem = 1;
   if (heap) {
      out->placed = 1;   /* the heap owns the memory */
      out->mem = heap->mem;
   } else {
      out->alloc = (size_t)bytes;
      atomic_fetch_add(&g_be.alloc_bytes, bytes);
   }
   return 0;
}

int
nmxi_be_vk_image_create_typed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage,
                              uint32_t mtl_type, uint32_t layers, nvk_image *out)
{
   return be_image_make(w, h, vkfmt, bpp, a8, mips, storage, mtl_type, layers, NULL, 0, out);
}

int
nmxi_be_vk_image_create_typed_placed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips,
                                     int storage, uint32_t mtl_type, uint32_t layers, nvk_heap *heap, size_t offset,
                                     nvk_image *out)
{
   if (!heap)
      return -1;
   return be_image_make(w, h, vkfmt, bpp, a8, mips, storage, mtl_type, layers, heap, offset, out);
}

void
nmxi_be_vk_image_destroy(nvk_image *i)
{
   if (!i || !i->img)
      return;
   struct pipe_resource *res = i->img;
   if (i->view) {
      be_view_forget(i->view);
      pthread_mutex_lock(&g_be.lock);
      g_be.ctx->sampler_view_release(g_be.ctx, i->view);
      pthread_mutex_unlock(&g_be.lock);
   }
   if (!i->placed && i->alloc)
      atomic_fetch_sub(&g_be.alloc_bytes, i->alloc);
   pipe_resource_reference(&res, NULL);
   memset(i, 0, sizeof *i);
}

/* uploads here are synchronous: nothing is left in flight to wait for */
void
nmxi_be_vk_image_upload_barrier(nvk_image *img)
{
   (void)img;
}

static int
be_view_range(nvk_image *img, uint32_t vkfmt, int a8, uint32_t base_level, uint32_t levels, uint32_t base_layer,
              uint32_t layers, uint32_t mtl_view_type, const uint8_t swz[4], void **out_view)
{
   if (!img || !img->img || !out_view || nmxi_be_vk_init())
      return -1;
   const uint32_t mips = img->mips ? img->mips : 1, have = img->layers ? img->layers : 1;
   if (base_level >= mips || base_layer >= have)
      return -1;
   if (!levels)
      levels = mips - base_level;
   if (!layers)
      layers = have - base_layer;
   if (levels > mips - base_level || layers > have - base_layer)
      return -1;
   enum pipe_texture_target target;
   switch (mtl_view_type) {
   case 0: target = PIPE_TEXTURE_1D; break;
   case 1: target = PIPE_TEXTURE_1D_ARRAY; break;
   case 2: if (layers != 1) return -1; target = PIPE_TEXTURE_2D; break;
   case 3: target = PIPE_TEXTURE_2D_ARRAY; break;
   case 5: if (layers != 6) return -1; target = PIPE_TEXTURE_CUBE; break;
   case 6: if (layers % 6) return -1; target = PIPE_TEXTURE_CUBE_ARRAY; break;
   case 7: if (img->mtl_type != 7) return -1; target = PIPE_TEXTURE_3D; layers = 1; break;
   default:
      BE_LOG("image_view_create: view textureType %u is not carried", mtl_view_type);
      return -1;
   }
   const enum pipe_format format = be_format(vkfmt);
   if (format == PIPE_FORMAT_NONE)
      return -1;
   pthread_mutex_lock(&g_be.lock);
   struct pipe_sampler_view *v = be_view_locked(img->img, format, target, a8, base_level, levels, base_layer, layers, swz);
   pthread_mutex_unlock(&g_be.lock);
   *out_view = v;
   return v ? 0 : -1;
}

int
nmxi_be_vk_image_view_create_range(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount,
                                   uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type, void **out_view)
{
   return be_view_range(img, vkfmt, a8, baseLevel, levelCount, baseLayer, layerCount, mtl_view_type, NULL, out_view);
}

/* colour views only so far: an aspect other than colour (1) is a depth/stencil view */
int
nmxi_be_vk_image_view_create_range_aspect(nvk_image *img, uint32_t vkfmt, int a8, uint32_t aspect, uint32_t baseLevel,
                                          uint32_t levelCount, uint32_t baseLayer, uint32_t layerCount,
                                          uint32_t mtl_view_type, void **out_view)
{
   if (aspect != 1) {
      BE_LOG("image_view_create: aspect 0x%x (depth/stencil) is not carried yet", aspect);
      return -1;
   }
   return be_view_range(img, vkfmt, a8, baseLevel, levelCount, baseLayer, layerCount, mtl_view_type, NULL, out_view);
}

int
nmxi_be_vk_image_view_create_range_swz(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount,
                                       uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type,
                                       const uint8_t mtl_swz[4], void **out_view)
{
   return be_view_range(img, vkfmt, a8, baseLevel, levelCount, baseLayer, layerCount, mtl_view_type, mtl_swz, out_view);
}

void
nmxi_be_vk_image_view_destroy(void *view)
{
   if (!view)
      return;
   be_view_forget(view);
   pthread_mutex_lock(&g_be.lock);
   g_be.ctx->sampler_view_release(g_be.ctx, view);
   pthread_mutex_unlock(&g_be.lock);
}

/* the box of a level/layer region; a 1D array's layer is its y */
static void
be_region_box(const nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t layer, struct pipe_box *box)
{
   u_box_3d(x, y, layer, w, h, 1, box);
   if (img->mtl_type == 1) {
      box->y = layer;
      box->z = 0;
      box->height = 1;
   }
}

/* image data: through the context, synchronous (iris waits for the GPU where it has to) */
int
nmxi_be_vk_image_write_region_level_layer(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes, uint32_t x,
                                          uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer)
{
   (void)q;
   if (!img || !img->img || !src || nmxi_be_vk_init())
      return -1;
   struct pipe_box box;
   be_region_box(img, x, y, w, h, layer, &box);
   pthread_mutex_lock(&g_be.lock);
   g_be.ctx->texture_subdata(g_be.ctx, img->img, level, PIPE_MAP_WRITE, &box, src, (unsigned)row_bytes,
                             (uintptr_t)row_bytes * h);
   pthread_mutex_unlock(&g_be.lock);
   return 0;
}

int
nmxi_be_vk_image_read_region_level_layer(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes, uint32_t x,
                                         uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer)
{
   (void)q;
   if (!img || !img->img || !dst || nmxi_be_vk_init())
      return -1;
   struct pipe_box box;
   be_region_box(img, x, y, w, h, layer, &box);
   const uint32_t bh = img->bh ? img->bh : 1, rows = (h + bh - 1) / bh;
   pthread_mutex_lock(&g_be.lock);
   struct pipe_transfer *xfer = NULL;
   const uint8_t *p = g_be.ctx->texture_map(g_be.ctx, img->img, level, PIPE_MAP_READ, &box, &xfer);
   if (p) {
      for (uint32_t r = 0; r < rows; r++)
         memcpy((uint8_t *)dst + (size_t)r * row_bytes, p + (size_t)r * xfer->stride, row_bytes);
      g_be.ctx->texture_unmap(g_be.ctx, xfer);
   }
   pthread_mutex_unlock(&g_be.lock);
   return p ? 0 : -1;
}

int
nmxi_be_vk_image_write(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes)
{
   return img ? nmxi_be_vk_image_write_region_level_layer(q, img, src, row_bytes, 0, 0, img->w, img->h, 0, 0) : -1;
}

int
nmxi_be_vk_image_read(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes)
{
   return img ? nmxi_be_vk_image_read_region_level_layer(q, img, dst, row_bytes, 0, 0, img->w, img->h, 0, 0) : -1;
}

/* ---------------------------------------------------------------- samplers */

static int
be_sampler(const nvmtl_sampler_desc *d, nvk_sampler *out)
{
   static const unsigned wrap[6] = { PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE, PIPE_TEX_WRAP_REPEAT,
                                     PIPE_TEX_WRAP_MIRROR_REPEAT, PIPE_TEX_WRAP_CLAMP_TO_BORDER,
                                     PIPE_TEX_WRAP_CLAMP_TO_BORDER };
   if (d->min_filter > 1 || d->mag_filter > 1 || d->mip_filter > 2 || d->compare_function > 7 || d->border_color > 2 ||
       d->address_s > 5 || d->address_t > 5 || d->address_r > 5 || d->max_anisotropy > 16 || d->lod_max < d->lod_min)
      return -1;
   struct pipe_sampler_state s;
   memset(&s, 0, sizeof s);
   s.wrap_s = wrap[d->address_s];
   s.wrap_t = wrap[d->address_t];
   s.wrap_r = wrap[d->address_r];
   s.min_img_filter = d->min_filter ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
   s.mag_img_filter = d->mag_filter ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
   s.min_mip_filter = d->mip_filter == 0 ? PIPE_TEX_MIPFILTER_NONE :
                      d->mip_filter == 1 ? PIPE_TEX_MIPFILTER_NEAREST : PIPE_TEX_MIPFILTER_LINEAR;
   s.compare_mode = d->compare_function ? PIPE_TEX_COMPARE_R_TO_TEXTURE : PIPE_TEX_COMPARE_NONE;
   s.compare_func = d->compare_function;   /* MTLCompareFunction and PIPE_FUNC share the order */
   s.max_anisotropy = d->max_anisotropy > 1 ? d->max_anisotropy : 0;
   s.min_lod = d->lod_min < 0 ? 0.0f : d->lod_min;
   s.max_lod = d->lod_max < s.min_lod ? s.min_lod : d->lod_max;
   if (d->border_color == 1)
      s.border_color.f[3] = 1.0f;
   else if (d->border_color == 2)
      s.border_color.f[0] = s.border_color.f[1] = s.border_color.f[2] = s.border_color.f[3] = 1.0f;
   pthread_mutex_lock(&g_be.lock);
   out->s = g_be.ctx->create_sampler_state(g_be.ctx, &s);
   pthread_mutex_unlock(&g_be.lock);
   return out->s ? 0 : -1;
}

int
nmxi_be_vk_sampler_create(int linear, int repeat, nvk_sampler *out)
{
   if (!out)
      return -1;
   memset(out, 0, sizeof *out);
   if (nmxi_be_vk_init())
      return -1;
   const nvmtl_sampler_desc d = {
      .min_filter = linear ? 1 : 0, .mag_filter = linear ? 1 : 0, .mip_filter = linear ? 2 : 1,
      .address_s = repeat ? 2 : 0, .address_t = repeat ? 2 : 0, .address_r = repeat ? 2 : 0,
      .max_anisotropy = 1, .lod_min = 0, .lod_max = 1000,
   };
   if (be_sampler(&d, out))
      return -1;
   out->linear = linear;
   out->repeat = repeat;
   out->lod_max = 1000;
   return 0;
}

int
nmxi_be_vk_sampler_create_desc(const nvmtl_sampler_desc *desc, nvk_sampler *out)
{
   if (!out)
      return -1;
   memset(out, 0, sizeof *out);
   if (!desc || nmxi_be_vk_init())
      return -1;
   if (be_sampler(desc, out)) {
      BE_LOG("sampler descriptor unsupported or invalid - refused");
      return -1;
   }
   out->desc = *desc;
   out->full_state = 1;
   out->lod_min = desc->lod_min;
   out->lod_max = desc->lod_max;
   out->linear = desc->min_filter || desc->mag_filter;
   out->repeat = desc->address_s == 2;
   return 0;
}

void
nmxi_be_vk_sampler_destroy(nvk_sampler *s)
{
   if (!s || !s->s)
      return;
   pthread_mutex_lock(&g_be.lock);
   g_be.ctx->delete_sampler_state(g_be.ctx, s->s);
   pthread_mutex_unlock(&g_be.lock);
   s->s = NULL;
}

/* ---------------------------------------------------------------- the bindless heap (set 2) */

/* as the Vulkan backend: slot 0 stays empty, slots are handed out once in order, then reused after a quarantine
 * (a dropped slot may still be read by work in flight); a view remembers its slot so destroying it frees the slot */
#define BE_HEAP_SLOTS 131072   /* the plugin's NVMTL_BINDLESS_SLOTS */
#define BE_HEAP_QUARANTINE 4096
#define BE_VIEWMAP_CAP (1u << 18)

static struct {
   pthread_mutex_t lock;
   uint32_t next, live;
   uint32_t *fifo, head, n;
   void **key;
   uint32_t *val, count;
   void **slot_view;   /* the view each slot holds, to find its map entry on a drop */
} g_heap = { .lock = PTHREAD_MUTEX_INITIALIZER, .next = 1 };

static uint32_t
be_view_hash(const void *p)
{
   uint64_t x = (uint64_t)(uintptr_t)p;
   x ^= x >> 33;
   x *= 0xff51afd7ed558ccdull;
   x ^= x >> 33;
   return (uint32_t)x & (BE_VIEWMAP_CAP - 1);
}

static int
be_viewmap_find_locked(const void *v)
{
   if (!g_heap.key)
      return -1;
   uint32_t h = be_view_hash(v);
   while (g_heap.key[h]) {
      if (g_heap.key[h] == v)
         return (int)h;
      h = (h + 1) & (BE_VIEWMAP_CAP - 1);
   }
   return -1;
}

static void
be_viewmap_remove_locked(uint32_t i)
{
   uint32_t j = i;
   g_heap.key[i] = NULL;
   g_heap.count--;
   for (;;) {
      j = (j + 1) & (BE_VIEWMAP_CAP - 1);
      if (!g_heap.key[j])
         break;
      const uint32_t k = be_view_hash(g_heap.key[j]);
      if ((j > i && (k <= i || k > j)) || (j < i && (k <= i && k > j))) {
         g_heap.key[i] = g_heap.key[j];
         g_heap.val[i] = g_heap.val[j];
         g_heap.key[j] = NULL;
         i = j;
      }
   }
}

/* called with g_heap.lock: the slot back to a null surface, into the quarantine */
static void
be_heap_free_locked(uint32_t slot)
{
   if (g_heap.slot_view)
      g_heap.slot_view[slot] = NULL;
   pthread_mutex_lock(&g_be.lock);
   iris_nmx_heap_set(g_be.ctx, slot, NULL);
   pthread_mutex_unlock(&g_be.lock);
   if (g_heap.fifo && g_heap.n < BE_HEAP_SLOTS) {
      g_heap.fifo[(g_heap.head + g_heap.n) % BE_HEAP_SLOTS] = slot;
      g_heap.n++;
   }
   if (g_heap.live)
      g_heap.live--;
}

uint32_t
nmxi_be_vk_bindless_put(void *view)
{
   if (!view || nmxi_be_vk_init())
      return 0;
   const uint32_t cap = iris_nmx_heap_slots(g_be.screen);
   uint32_t slot = 0;
   pthread_mutex_lock(&g_heap.lock);
   if (!g_heap.fifo) {
      g_heap.fifo = calloc(BE_HEAP_SLOTS, sizeof *g_heap.fifo);
      g_heap.key = calloc(BE_VIEWMAP_CAP, sizeof *g_heap.key);
      g_heap.val = calloc(BE_VIEWMAP_CAP, sizeof *g_heap.val);
      g_heap.slot_view = calloc(BE_HEAP_SLOTS, sizeof *g_heap.slot_view);
   }
   if (g_heap.next < cap)
      slot = g_heap.next++;
   else if (g_heap.n > BE_HEAP_QUARANTINE) {
      slot = g_heap.fifo[g_heap.head];
      g_heap.head = (g_heap.head + 1) % BE_HEAP_SLOTS;
      g_heap.n--;
   }
   if (slot) {
      pthread_mutex_lock(&g_be.lock);
      iris_nmx_heap_set(g_be.ctx, slot, view);
      pthread_mutex_unlock(&g_be.lock);
      g_heap.live++;
      if (g_heap.slot_view)
         g_heap.slot_view[slot] = view;
      if (g_heap.key && g_heap.count < BE_VIEWMAP_CAP / 2 && be_viewmap_find_locked(view) < 0) {
         uint32_t h = be_view_hash(view);
         while (g_heap.key[h])
            h = (h + 1) & (BE_VIEWMAP_CAP - 1);
         g_heap.key[h] = view;
         g_heap.val[h] = slot;
         g_heap.count++;
      }
   }
   pthread_mutex_unlock(&g_heap.lock);
   if (!slot) {
      static int said;
      if (!said++)
         BE_LOG("bindless heap FULL (%u slots) - this texture gets no slot", cap);
   }
   return slot;
}

void
nmxi_be_vk_bindless_drop(uint32_t slot)
{
   if (!slot || slot >= BE_HEAP_SLOTS || g_be.state != 1)
      return;
   pthread_mutex_lock(&g_heap.lock);
   /* the view that held it no longer does */
   const int at = g_heap.slot_view && g_heap.slot_view[slot] ? be_viewmap_find_locked(g_heap.slot_view[slot]) : -1;
   if (at >= 0 && g_heap.val[at] == slot)
      be_viewmap_remove_locked((uint32_t)at);
   be_heap_free_locked(slot);
   pthread_mutex_unlock(&g_heap.lock);
}

void
nmxi_be_vk_bindless_rewrite(uint32_t slot, void *view)
{
   if (!slot || slot >= BE_HEAP_SLOTS || !view || g_be.state != 1)
      return;
   pthread_mutex_lock(&g_be.lock);
   iris_nmx_heap_set(g_be.ctx, slot, view);
   pthread_mutex_unlock(&g_be.lock);
}

/* a view going away: its slot back to a null surface first (the heap only borrows it) */
static void
be_view_forget(void *view)
{
   if (!view)
      return;
   pthread_mutex_lock(&g_heap.lock);
   const int at = be_viewmap_find_locked(view);
   if (at >= 0) {
      const uint32_t slot = g_heap.val[at];
      be_viewmap_remove_locked((uint32_t)at);
      be_heap_free_locked(slot);
   }
   pthread_mutex_unlock(&g_heap.lock);
}

/* ---------------------------------------------------------------- heaps and what is placed in them */

/* a Metal heap: one buffer the size of the heap; nvk_heap.mem is its resource, .map its CPU pointer when host-visible */
int
nmxi_be_vk_heap_create(size_t size, int host_visible, nvk_heap *out)
{
   memset(out, 0, sizeof *out);
   nvk_buffer b;
   if (nmxi_be_vk_buffer_create(size, host_visible, &b))
      return -1;
   out->mem = b.buf;
   out->map = b.map;
   out->size = size;
   out->memtype = host_visible ? 1 : 0;
   out->host_visible = host_visible;
   return 0;
}

void
nmxi_be_vk_heap_destroy(nvk_heap *h)
{
   if (!h || !h->mem)
      return;
   nvk_buffer b = { .buf = h->mem, .mem = h->mem, .map = h->map, .size = h->size, .alloc = h->size };
   nmxi_be_vk_buffer_destroy(&b);   /* what is placed in it holds its own reference to the memory */
   memset(h, 0, sizeof *h);
}

int
nmxi_be_vk_buffer_create_placed(size_t size, nvk_heap *heap, size_t offset, nvk_buffer *out)
{
   memset(out, 0, sizeof *out);
   if (nmxi_be_vk_init() || !heap || !heap->mem || !size || offset + size > heap->size || size > UINT32_MAX)
      return -1;
   const struct pipe_resource templ = {
      .target = PIPE_BUFFER, .format = PIPE_FORMAT_R8_UNORM,
      .width0 = (unsigned)size, .height0 = 1, .depth0 = 1, .array_size = 1,
      .bind = BE_BUFFER_BIND, .usage = PIPE_USAGE_DEFAULT,
   };
   struct pipe_resource *res = iris_nmx_resource_on(g_be.screen, &templ, heap->mem, offset, DRM_FORMAT_MOD_INVALID, 0);
   if (!res)
      return -1;
   out->buf = res;
   out->mem = heap->mem;
   out->placed = 1;
   out->moff = offset;
   out->size = size;
   out->sysmem = 1;
   out->memtype1 = heap->memtype + 1;
   out->map = heap->map ? (char *)heap->map + offset : NULL;
   return 0;
}

/* the caller's own pages as a buffer (userptr): Metal's newBufferWithBytesNoCopy */
int
nmxi_be_vk_buffer_import_host(void *ptr, size_t size, nvk_buffer *out)
{
   memset(out, 0, sizeof *out);
   if (nmxi_be_vk_init() || !ptr || !size || size > UINT32_MAX || ((uintptr_t)ptr & 4095) || (size & 4095))
      return -1;
   const struct pipe_resource templ = {
      .target = PIPE_BUFFER, .format = PIPE_FORMAT_R8_UNORM,
      .width0 = (unsigned)size, .height0 = 1, .depth0 = 1, .array_size = 1,
      .bind = BE_BUFFER_BIND, .usage = PIPE_USAGE_STAGING,
   };
   struct pipe_resource *res = g_be.screen->resource_from_user_memory(g_be.screen, &templ, ptr);
   if (!res) {
      static int said;
      if (!said++)
         BE_LOG("the caller's pages at %p (%zu bytes) could not be imported", ptr, size);
      return -1;
   }
   out->buf = res;
   out->mem = res;
   out->map = ptr;
   out->size = size;
   out->alloc = size;
   out->imported = 1;
   out->sysmem = 1;
   out->memtype1 = 2;
   atomic_fetch_add(&g_be.alloc_bytes, size);
   return 0;
}

/* a 2D texture over a buffer's memory: linear (modifier 0) or the given DRM layout (Tile4: WindowServer's surfaces) */
int
nmxi_be_vk_image_create_buffer_alias_mod(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage,
                                         int render, const nvk_buffer *b, size_t offset, size_t row_pitch,
                                         uint64_t modifier, nvk_image *out)
{
   memset(out, 0, sizeof *out);
   if (nmxi_be_vk_init() || !b || !b->buf || !w || !h)
      return -1;
   uint32_t bw, bh, block;
   if (be_format_block(vkfmt, &bw, &bh, &block))
      return -1;
   if (!bpp)
      bpp = 4;
   const int tiled = modifier != 0;
   if (row_pitch < (size_t)w * bpp || row_pitch > UINT32_MAX || row_pitch % bpp || row_pitch % (tiled ? 128 : 32) ||
       offset > b->size || (size_t)row_pitch * (tiled ? ((h + 31u) & ~31u) : h) > b->size - offset) {
      BE_LOG("buffer texture: %ux%u at offset %zu pitch %zu does not fit the %zu-byte buffer", w, h, offset, row_pitch,
             b->size);
      return -1;
   }
   const enum pipe_format format = be_format(vkfmt);
   if (format == PIPE_FORMAT_NONE)
      return -1;
   storage = storage && !a8 && nmxi_be_vk_format_is_storage(vkfmt);
   const struct pipe_resource templ = {
      .target = PIPE_TEXTURE_2D, .format = format,
      .width0 = w, .height0 = h, .depth0 = 1, .array_size = 1,
      .bind = PIPE_BIND_SAMPLER_VIEW | (render ? PIPE_BIND_RENDER_TARGET : 0) | (storage ? PIPE_BIND_SHADER_IMAGE : 0) |
              (tiled ? 0 : PIPE_BIND_LINEAR),
      .usage = PIPE_USAGE_DEFAULT,
   };
   struct pipe_resource *res = iris_nmx_resource_on(g_be.screen, &templ, b->buf, offset,
                                                    tiled ? modifier : DRM_FORMAT_MOD_LINEAR, (uint32_t)row_pitch);
   if (!res) {
      BE_LOG("buffer texture: iris refused %ux%u VkFormat %u modifier 0x%llx pitch %zu", w, h, vkfmt,
             (unsigned long long)modifier, row_pitch);
      return -1;
   }
   pthread_mutex_lock(&g_be.lock);
   struct pipe_sampler_view *view = be_view_locked(res, format, PIPE_TEXTURE_2D, a8, 0, 1, 0, 1, NULL);
   pthread_mutex_unlock(&g_be.lock);
   if (!view) {
      pipe_resource_reference(&res, NULL);
      return -1;
   }
   out->img = res;
   out->mem = b->mem;
   out->view = view;
   out->placed = 1;   /* the buffer owns the memory */
   out->w = w;
   out->h = h;
   out->mips = 1;
   out->layers = 1;
   out->fmt = vkfmt;
   out->bpp = bpp;
   out->bw = out->bh = 1;
   out->storage = storage ? 1 : 0;
   out->mtl_type = 2;
   out->samples = 1;
   out->sysmem = 1;
   out->tiling = tiled ? 2 : 1;
   return 0;
}

int
nmxi_be_vk_image_create_buffer_alias(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage,
                                     int render, const nvk_buffer *b, size_t offset, size_t row_pitch, nvk_image *out)
{
   return nmxi_be_vk_image_create_buffer_alias_mod(w, h, vkfmt, bpp, a8, storage, render, b, offset, row_pitch, 0, out);
}

/* what a texture placed in a heap takes, as iris lays it out */
int
nmxi_be_vk_image_size_align(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t mips, uint32_t mtl_type, uint32_t layers,
                            int depth_attachment, int storage, size_t *out_size, size_t *out_align)
{
   if (nmxi_be_vk_init())
      return -1;
   const enum pipe_format format = be_format(vkfmt);
   if (format == PIPE_FORMAT_NONE || !layers)
      return -1;
   uint32_t bw, bh, block;
   const int compressed = be_format_block(vkfmt, &bw, &bh, &block);
   const struct pipe_resource templ = {
      .target = be_target(mtl_type), .format = format,
      .width0 = w, .height0 = h, .depth0 = mtl_type == 7 ? layers : 1,
      .array_size = mtl_type == 7 ? 1 : layers,
      .last_level = mips ? mips - 1 : 0,
      .bind = PIPE_BIND_SAMPLER_VIEW | (depth_attachment ? PIPE_BIND_DEPTH_STENCIL : compressed ? 0 : PIPE_BIND_RENDER_TARGET) |
              (storage && !compressed ? PIPE_BIND_SHADER_IMAGE : 0),
      .usage = PIPE_USAGE_DEFAULT,
   };
   uint64_t size = 0, align = 0;
   if (!iris_nmx_texture_layout(g_be.screen, &templ, &size, &align))
      return -1;
   *out_size = (size_t)size;
   *out_align = (size_t)(align ? align : 4096);
   return 0;
}

/* a placed texture already checked its size against the heap when it was made */
int
nmxi_be_vk_image_placed_fits(const nvk_image *img, size_t len)
{
   (void)len;
   return img && img->img;
}
