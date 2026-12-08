/*
 * NullMoth / MateBook 14 (option B1), stage 4.2: what the iris backend's files share.
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <syslog.h>

#include "nmxi.h"
#include "nmxi_be.h"
#include "pipe/p_state.h"

/* the process's iris: one screen and one context; g_be.lock around every use of the context */
struct be_state {
   pthread_mutex_t lock;
   int state;                    /* 1 up, -1 down */
   int fd;
   struct nmxi *n;
   struct pipe_screen *screen;
   struct pipe_context *ctx;
   char name[128];
   _Atomic uint64_t alloc_bytes;
};
extern struct be_state g_be;

#define BE_LOG(...) syslog(LOG_ERR, "NullMoth: iris backend: " __VA_ARGS__)

/* a pipeline (nvk_pipeline.pipe): render (vs, fs) or compute (cs) */
#define BE_ZERO_VB 31   /* the vertex buffer slot a gap in the vertex descriptor reads (zeros) */
struct be_pipeline {
   int compute;
   void *vs, *fs, *cs;
   struct nmxi_shader_use vu, fu, cu;
   void *blend, *ve;
   uint32_t nve;
   struct pipe_vertex_element ve_desc[32];   /* kept for a dynamic-stride rebuild */
   uint32_t vin_mask, vin_dyn, vin_stride[32];
   uint32_t ncol, cfmt[8], dfmt, discard;
};

/* iris, NullMoth additions (iris_context.c, iris_resource.c) */
uint64_t iris_nmx_resource_address(struct pipe_resource *res);
void *iris_nmx_buffer_map(struct pipe_resource *res);
struct pipe_resource *iris_nmx_resource_on(struct pipe_screen *pscreen, const struct pipe_resource *templ,
                                           struct pipe_resource *backing, uint64_t offset,
                                           uint64_t modifier, uint32_t row_pitch);
bool iris_nmx_texture_layout(struct pipe_screen *pscreen, const struct pipe_resource *templ,
                             uint64_t *size, uint64_t *align);
uint32_t iris_nmx_heap_slots(struct pipe_screen *pscreen);
bool iris_nmx_heap_set(struct pipe_context *ctx, uint32_t slot, struct pipe_sampler_view *view);
void iris_nmx_heap_use(struct pipe_context *ctx, bool compute);

/* nmxi_be.c: the view's heap slot, given one if it has none (0: the heap is full) */
uint32_t be_heap_slot_of(void *view);

/* nmxi.c */
struct pipe_context *nmxi_pipe_context(struct nmxi *n);
struct pipe_screen *nmxi_pipe_screen(struct nmxi *n);
