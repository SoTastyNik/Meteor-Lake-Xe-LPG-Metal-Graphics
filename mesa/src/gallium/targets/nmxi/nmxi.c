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
