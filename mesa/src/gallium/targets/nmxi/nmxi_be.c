/*
 * NullMoth / MateBook 14 (option B1), stage 4.2: the Metal plugin's GPU backend on iris - the seam nvmtl_vk.h
 * implemented with Gallium instead of Vulkan, picked per process (NVMTL_BACKEND=iris). The plugin's structs keep
 * their shape; their opaque handles hold Gallium objects here:
 *   nvk_buffer.buf, .mem   struct pipe_resource * (a PIPE_BUFFER); .map its persistent CPU pointer when host-visible
 *
 * One iris screen and context per process (nmxi_open on the NullMoth render node). Every function the plugin's
 * Objective-C side may call from any thread takes g_be.lock around the context; screen calls need no lock.
 *
 * 4.2a, first group: the device, and buffers.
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
#include "util/u_inlines.h"

/* iris (iris_context.c, NullMoth additions) */
uint64_t iris_nmx_resource_address(struct pipe_resource *res);
void *iris_nmx_buffer_map(struct pipe_resource *res);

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
   const uint64_t a = iris_nmx_resource_address(b->buf) + b->moff;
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
