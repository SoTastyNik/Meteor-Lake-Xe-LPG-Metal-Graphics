/*
 * NullMoth / MateBook 14 (option B1), stage 3: the Metal plugin's own shaders on iris.
 *
 * The NullMoth translator turns Metal AIR into Vulkan SPIR-V with a fixed binding map in descriptor set 0
 * (translator/docs/REFLECTION.md): [[buffer(n)]] at binding n (0-31), sampled [[texture(n)]] at 32 + n, [[sampler(n)]]
 * (and constexpr samplers) at 160 + n, writable [[texture(n)]] at 480 + n, the synthesized buffer address table at 640
 * and up. iris takes Gallium shaders: buffers, textures, samplers and images by slot number. This file takes such a
 * SPIR-V module through spirv_to_nir (Vulkan environment, as lavapipe does), the usual clean-up passes, and one pass
 * of its own that turns each set/binding into the Gallium slot, then hands the NIR to iris.
 *
 * Slots:   SSBO n           <- [[buffer(n)]] declared as a storage buffer;   the address table -> SSBO 31
 *          UBO n + 1        <- [[buffer(n)]] declared as a uniform buffer;  push constants    -> UBO 0
 *          sampler view n   <- sampled [[texture(n)]]
 *          image n          <- writable [[texture(n)]]
 *          sampler n        <- [[sampler(n)]] / constexpr sampler binding 160 + n
 *          bindless handle  <- the plugin's texture heap (set 2), indexed by gpuResourceID
 * SPDX-License-Identifier: MIT
 */
#include "nmxi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/spirv/nir_spirv.h"
#include "compiler/glsl_types.h"
#include "util/os_time.h"

#define NMXI_EXPORT __attribute__((visibility("default")))
/* each step on stderr, as nmxi.c does: a module that hangs shows where */
#define STEP(...) fprintf(stderr, "nmxi: " __VA_ARGS__)

/* the translator's binding bands */
#define NMXI_TEXTURE_BASE 32u
#define NMXI_SAMPLER_BASE 160u
#define NMXI_STORAGE_TEXTURE_BASE 480u
#define NMXI_SYNTHETIC_BASE 640u
#define NMXI_TABLE_SSBO 31u
/* the plugin's bindless texture heap (nvmtl_vk.c, NVMTL_BINDLESS_SLOTS) */
#define NMXI_HEAP_SET 2u
#define NMXI_SURFACE_STATE_SIZE 64u

/* VkDescriptorType values the intrinsics carry */
#define NMXI_DESC_UNIFORM_BUFFER 6
#define NMXI_DESC_UNIFORM_BUFFER_DYNAMIC 8

struct nmxi_slots {
   unsigned max_ubo, max_ssbo;   /* highest slot used + 1 */
   unsigned heap;                /* accesses to the bindless heap */
   unsigned bad;                 /* bindings outside every band */
};

static unsigned
nmxi_buffer_slot(struct nmxi_slots *s, unsigned binding, bool ubo)
{
   unsigned slot;
   if (binding < NMXI_TEXTURE_BASE)
      slot = ubo ? binding + 1 : binding;
   else if (binding >= NMXI_SYNTHETIC_BASE)
      slot = ubo ? 31 : NMXI_TABLE_SSBO;
   else {
      s->bad++;
      slot = 0;
   }
   if (ubo && slot + 1 > s->max_ubo)
      s->max_ubo = slot + 1;
   if (!ubo && slot + 1 > s->max_ssbo)
      s->max_ssbo = slot + 1;
   return slot;
}

/* a texture, sampler or image deref: the variable's set and binding, and the array index (constant or not) */
static nir_def *
nmxi_deref_index(nir_builder *b, nir_deref_instr *deref, unsigned *set, unsigned *binding)
{
   nir_def *index = NULL;
   if (deref->deref_type == nir_deref_type_array) {
      index = deref->arr.index.ssa;
      deref = nir_deref_instr_parent(deref);
   }
   nir_variable *var = nir_deref_instr_get_variable(deref);
   *set = var ? var->data.descriptor_set : 0;
   *binding = var ? var->data.binding : 0;
   return index;
}

/* A texture from the plugin's bindless heap (set 2: up to 131072 sampled images, indexed by gpuResourceID & 0x1ffff):
 * a bindless surface handle, the heap slot's SURFACE_STATE offset from Bindless Surface State Base Address. The heap
 * itself (its place in that zone, and iris programming the base) is stage 4; here the heap starts at offset 0. */
static nir_def *
nmxi_heap_handle(nir_builder *b, nir_def *index, unsigned binding, bool non_uniform)
{
   if (!index)
      index = nir_imm_int(b, 0);
   return nir_resource_intel(b, 1, 32, nir_imm_int(b, 0), nir_imul_imm(b, index, NMXI_SURFACE_STATE_SIZE), index,
                             nir_imm_int(b, 0), .desc_set = NMXI_HEAP_SET, .binding = binding,
                             .resource_access_intel = nir_resource_intel_bindless |
                                                      (non_uniform ? nir_resource_intel_non_uniform : 0));
}

static unsigned
nmxi_texture_slot(unsigned binding)
{
   if (binding >= NMXI_STORAGE_TEXTURE_BASE)
      return binding - NMXI_STORAGE_TEXTURE_BASE;
   return binding >= NMXI_TEXTURE_BASE ? binding - NMXI_TEXTURE_BASE : binding;
}

static bool
nmxi_lower_resources(nir_builder *b, nir_instr *instr, void *data)
{
   struct nmxi_slots *s = data;

   if (instr->type == nir_instr_type_tex) {
      nir_tex_instr *tex = nir_instr_as_tex(instr);
      bool progress = false;
      b->cursor = nir_before_instr(instr);
      int ti = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
      if (ti >= 0) {
         unsigned set, binding;
         nir_def *index = nmxi_deref_index(b, nir_src_as_deref(tex->src[ti].src), &set, &binding);
         nir_tex_instr_remove_src(tex, ti);
         if (set == NMXI_HEAP_SET) {
            tex->texture_index = 0;
            nir_tex_instr_add_src(tex, nir_tex_src_texture_handle,
                                  nmxi_heap_handle(b, index, binding, tex->texture_non_uniform));
            s->heap++;
         } else {
            tex->texture_index = nmxi_texture_slot(binding);
            if (index && nir_src_is_const(nir_src_for_ssa(index)))
               tex->texture_index += nir_src_as_uint(nir_src_for_ssa(index));
            else if (index)
               nir_tex_instr_add_src(tex, nir_tex_src_texture_offset, index);
         }
         progress = true;
      }
      int si = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
      if (si >= 0) {
         unsigned set, binding;
         nir_def *index = nmxi_deref_index(b, nir_src_as_deref(tex->src[si].src), &set, &binding);
         tex->sampler_index = binding >= NMXI_SAMPLER_BASE ? binding - NMXI_SAMPLER_BASE : 0;
         nir_tex_instr_remove_src(tex, si);
         if (index) {
            if (nir_src_is_const(nir_src_for_ssa(index)))
               tex->sampler_index += nir_src_as_uint(nir_src_for_ssa(index));
            else
               nir_tex_instr_add_src(tex, nir_tex_src_sampler_offset, index);
         }
         progress = true;
      }
      return progress;
   }

   if (instr->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   b->cursor = nir_before_instr(instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_vulkan_resource_index: {
      const unsigned type = nir_intrinsic_desc_type(intr);
      const bool ubo = type == NMXI_DESC_UNIFORM_BUFFER || type == NMXI_DESC_UNIFORM_BUFFER_DYNAMIC;
      const unsigned slot = nmxi_buffer_slot(s, nir_intrinsic_binding(intr), ubo);
      nir_def *index = nir_iadd_imm(b, intr->src[0].ssa, slot);
      nir_def_replace(&intr->def, nir_vec2(b, index, nir_imm_int(b, 0)));
      return true;
   }
   case nir_intrinsic_vulkan_resource_reindex: {
      nir_def *v = intr->src[0].ssa;
      nir_def *index = nir_iadd(b, nir_channel(b, v, 0), intr->src[1].ssa);
      nir_def_replace(&intr->def, nir_vec2(b, index, nir_channel(b, v, 1)));
      return true;
   }
   case nir_intrinsic_load_vulkan_descriptor:
      nir_def_replace(&intr->def, intr->src[0].ssa);
      return true;
   case nir_intrinsic_load_push_constant: {
      nir_def *offset = nir_iadd_imm(b, intr->src[0].ssa, nir_intrinsic_base(intr));
      nir_def *v = nir_load_ubo(b, intr->def.num_components, intr->def.bit_size, nir_imm_int(b, 0), offset,
                                .align_mul = 4, .align_offset = 0, .range_base = 0, .range = ~0u);
      if (s->max_ubo < 1)
         s->max_ubo = 1;
      nir_def_replace(&intr->def, v);
      return true;
   }
   default:
      break;
   }

   /* image derefs (writable textures): an image index */
   switch (intr->intrinsic) {
   case nir_intrinsic_image_deref_load:
   case nir_intrinsic_image_deref_store:
   case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap:
   case nir_intrinsic_image_deref_size:
   case nir_intrinsic_image_deref_samples: {
      unsigned set, binding;
      nir_def *index = nmxi_deref_index(b, nir_src_as_deref(intr->src[0]), &set, &binding);
      if (set == NMXI_HEAP_SET) {
         const bool non_uniform = nir_intrinsic_has_access(intr) && (nir_intrinsic_access(intr) & ACCESS_NON_UNIFORM);
         nir_def *handle = nmxi_heap_handle(b, index, binding, non_uniform);
         nir_rewrite_image_intrinsic(intr, handle, nir_image_intrinsic_type_bindless);
         s->heap++;
         return true;
      }
      nir_def *slot = nir_imm_int(b, (int)nmxi_texture_slot(binding));
      if (index)
         slot = nir_iadd(b, slot, index);
      nir_rewrite_image_intrinsic(intr, slot, nir_image_intrinsic_type_default);
      return true;
   }
   default:
      return false;
   }
}

/* the first OpEntryPoint of this execution model, for spirv_to_nir */
static bool
nmxi_entry_point(const uint32_t *w, size_t n, mesa_shader_stage stage, char *name, size_t cap)
{
   const uint32_t model = stage == MESA_SHADER_VERTEX ? 0 : stage == MESA_SHADER_FRAGMENT ? 4 : 5;
   if (n < 5 || w[0] != 0x07230203u)
      return false;
   for (size_t i = 5; i < n;) {
      const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
      if (!len || i + len > n)
         return false;
      if (op == 15 /* OpEntryPoint */ && len > 3 && w[i + 1] == model) {
         const char *s = (const char *)&w[i + 3];
         const size_t max = (len - 3) * 4;
         size_t l = strnlen(s, max);
         if (l >= cap)
            l = cap - 1;
         memcpy(name, s, l);
         name[l] = 0;
         return true;
      }
      i += len;
   }
   return false;
}

struct pipe_context *nmxi_pipe_context(struct nmxi *n);   /* nmxi.c */

#define NMXI_FAIL(code) do { use->rc = (code); return NULL; } while (0)

/* The shader is kept: iris may compile variants of it later (another framebuffer or blend), from its NIR, so the
 * GLSL type singleton spirv_to_nir took stays referenced until nmxi_delete_shader. */
NMXI_EXPORT void *
nmxi_spirv_shader(struct nmxi *n, const uint32_t *words, size_t nwords, int which, unsigned flags, char *info,
                  size_t infolen, struct nmxi_shader_use *use)
{
   struct nmxi_shader_use spare;
   if (!use)
      use = &spare;
   memset(use, 0, sizeof *use);
   if (info && infolen)
      info[0] = 0;
   struct pipe_context *ctx = nmxi_pipe_context(n);
   if (!ctx)
      NMXI_FAIL(-1);
   struct pipe_screen *screen = ctx->screen;
   const mesa_shader_stage stage = which == 0 ? MESA_SHADER_VERTEX : which == 1 ? MESA_SHADER_FRAGMENT : MESA_SHADER_COMPUTE;
   char entry[256];
   if (!nmxi_entry_point(words, nwords, stage, entry, sizeof entry)) {
      snprintf(info, infolen, "no entry point for this stage");
      NMXI_FAIL(-1);
   }

   const struct spirv_to_nir_options spirv_options = {
      .environment = NIR_SPIRV_VULKAN,
      .ubo_addr_format = nir_address_format_32bit_index_offset,
      .ssbo_addr_format = nir_address_format_32bit_index_offset,
      .phys_ssbo_addr_format = nir_address_format_64bit_global,
      .push_const_addr_format = nir_address_format_32bit_offset,
      .shared_addr_format = nir_address_format_32bit_offset,
      .global_addr_format = nir_address_format_64bit_global,
      .constant_addr_format = nir_address_format_64bit_global,
   };
   STEP("spirv_to_nir, entry %s\n", entry);
   glsl_type_singleton_init_or_ref();
   nir_shader *nir = spirv_to_nir(words, nwords, NULL, stage, entry, &spirv_options, screen->nir_options[stage]);
   if (!nir) {
      glsl_type_singleton_decref();
      snprintf(info, infolen, "spirv_to_nir failed (entry %s)", entry);
      NMXI_FAIL(-2);
   }

   /* one function: the entry point */
   NIR_PASS(_, nir, nir_lower_variable_initializers, nir_var_function_temp);
   NIR_PASS(_, nir, nir_lower_returns);
   NIR_PASS(_, nir, nir_inline_functions);
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_deref);
   nir_remove_non_entrypoints(nir);
   NIR_PASS(_, nir, nir_lower_variable_initializers, ~nir_var_function_temp);
   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_split_per_member_structs);
   NIR_PASS(_, nir, nir_remove_dead_variables,
            nir_var_shader_in | nir_var_shader_out | nir_var_system_value, NULL);
   /* [[point_coord]] (and the primitive id) are system values in SPIR-V but varyings to brw, which has no
    * load_point_coord: as ANV does. Left as is, the census's largest fragment shader reached brw's "unknown
    * intrinsic", which a release build turns into an endless loop. */
   const struct nir_lower_sysvals_to_varyings_options sysvals_to_varyings = {
      .point_coord = true,
      .primitive_id = stage == MESA_SHADER_FRAGMENT,
   };
   NIR_PASS(_, nir, nir_lower_sysvals_to_varyings, &sysvals_to_varyings);
   NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries, nir_shader_get_entrypoint(nir),
            nir_var_shader_out | nir_var_shader_in);
   /* the inputs now reach the shader through copy_deref(temporary, input), which nir_shader_gather_info counts only
    * for its destination: left as copies, a fragment shader's inputs_read stayed 0 and brw read its varyings from an
    * unset URB slot (the census crashed in 13 of 14 fragment shaders). Plain loads and stores from here on. */
   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_lower_system_values);
   NIR_PASS(_, nir, nir_lower_compute_system_values, NULL);
   NIR_PASS(_, nir, nir_lower_memcpy);

   STEP("resources\n");
   /* resources: push constants, then every set/binding to its Gallium slot, then the buffer accesses */
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const, nir_address_format_32bit_offset);
   struct nmxi_slots slots = { 0 };
   NIR_PASS(_, nir, nir_shader_instructions_pass, nmxi_lower_resources, nir_metadata_none, &slots);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo | nir_var_mem_ssbo, nir_address_format_32bit_index_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global | nir_var_mem_constant, nir_address_format_64bit_global);
   if (stage == MESA_SHADER_COMPUTE) {
      NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared, glsl_get_cl_type_size_align);
      NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared, nir_address_format_32bit_offset);
   }
   /* heap textures the SPIR-V marks NonUniform: a loop over the distinct handles (GL never needs it, so iris does not) */
   if (slots.heap) {
      const nir_lower_non_uniform_access_options nu = {
         .types = nir_lower_non_uniform_texture_access | nir_lower_non_uniform_image_access |
                  nir_lower_non_uniform_texture_query | nir_lower_non_uniform_image_query,
      };
      NIR_PASS(_, nir, nir_opt_non_uniform_access);
      NIR_PASS(_, nir, nir_lower_non_uniform_access, &nu);
   }
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_uniform | nir_var_image | nir_var_mem_ubo | nir_var_mem_ssbo, NULL);

   /* stage interfaces: vertex attributes by their location, the rest packed */
   if (stage == MESA_SHADER_VERTEX) {
      nir_foreach_shader_in_variable(var, nir)
         var->data.driver_location = var->data.location >= VERT_ATTRIB_GENERIC0 ?
            var->data.location - VERT_ATTRIB_GENERIC0 : var->data.location;
   } else if (stage == MESA_SHADER_FRAGMENT) {
      nir_assign_io_var_locations(nir, nir_var_shader_in);
   }
   nir_assign_io_var_locations(nir, nir_var_shader_out);

   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   nir->info.num_ubos = MAX2(nir->info.num_ubos, slots.max_ubo);
   nir->info.num_ssbos = MAX2(nir->info.num_ssbos, slots.max_ssbo);
   use->ubos = slots.max_ubo;
   use->ssbos = slots.max_ssbo;
   use->textures = BITSET_LAST_BIT(nir->info.textures_used);
   use->samplers = BITSET_LAST_BIT(nir->info.samplers_used);
   use->images = nir->info.num_images;
   use->heap = slots.heap;
   use->inputs = nir->info.inputs_read;
   use->outputs = nir->info.outputs_written;

   /* what the shader uses, before iris takes the NIR over */
   snprintf(info, infolen, "entry %s: %u UBO, %u SSBO, %u textures, %u samplers, %u images, %u heap, in 0x%llx out 0x%llx%s",
            entry, slots.max_ubo, slots.max_ssbo, (unsigned)BITSET_LAST_BIT(nir->info.textures_used),
            (unsigned)BITSET_LAST_BIT(nir->info.samplers_used), (unsigned)nir->info.num_images, slots.heap,
            (unsigned long long)nir->info.inputs_read, (unsigned long long)nir->info.outputs_written,
            slots.bad ? ", BINDINGS OUTSIDE THE MAP" : "");

   if (slots.bad || ((flags & NMXI_SHADER_NO_HEAP) && slots.heap)) {
      ralloc_free(nir);
      glsl_type_singleton_decref();
      NMXI_FAIL(slots.bad ? -4 : -5);
   }

   STEP("finalize_nir\n");
   if (screen->finalize_nir)
      screen->finalize_nir(screen, nir, true);

   STEP("create state\n");
   /* iris compiles the first variant before create_*_state returns (its own fence wait), so this is the compile */
   const int64_t t0 = os_time_get_nano();
   void *cso;
   if (stage == MESA_SHADER_COMPUTE) {
      const struct pipe_compute_state cs = { .ir_type = PIPE_SHADER_IR_NIR, .prog = nir };
      cso = ctx->create_compute_state(ctx, &cs);
   } else {
      struct pipe_shader_state ss = { .type = PIPE_SHADER_IR_NIR };
      ss.ir.nir = nir;
      cso = stage == MESA_SHADER_VERTEX ? ctx->create_vs_state(ctx, &ss) : ctx->create_fs_state(ctx, &ss);
   }
   if (!cso) {
      glsl_type_singleton_decref();
      NMXI_FAIL(-3);
   }
   /* and in case a background job is still running: deleting the state does not wait for it (the first run of the
    * census freed shaders under the compiler) */
   STEP("waiting for the compile\n");
   if (screen->is_parallel_shader_compilation_finished)
      while (!screen->is_parallel_shader_compilation_finished(screen, cso, stage))
         os_time_sleep(50);
   const size_t used = strlen(info);
   if (used < infolen)
      snprintf(info + used, infolen - used, ", compiled in %.1f ms", (os_time_get_nano() - t0) / 1e6);
   return cso;
}

NMXI_EXPORT void
nmxi_delete_shader(struct nmxi *n, void *shader, int which)
{
   struct pipe_context *ctx = nmxi_pipe_context(n);
   if (!ctx || !shader)
      return;
   STEP("delete\n");
   if (which == 2)
      ctx->delete_compute_state(ctx, shader);
   else if (which == 0)
      ctx->delete_vs_state(ctx, shader);
   else
      ctx->delete_fs_state(ctx, shader);
   glsl_type_singleton_decref();
}

NMXI_EXPORT int
nmxi_compile_spirv(struct nmxi *n, const uint32_t *words, size_t nwords, int which, char *info, size_t infolen)
{
   struct nmxi_shader_use use;
   void *cso = nmxi_spirv_shader(n, words, nwords, which, 0, info, infolen, &use);
   if (!cso)
      return use.rc;
   nmxi_delete_shader(n, cso, which);
   return 0;
}

/* Stage 4.1: a fragment shader that samples one slot of the bindless heap through its handle, the way the translated
 * heap shaders do (nmxi_heap_handle), at the texture coordinate Gallium's pass-through vertex shader hands on
 * (GENERIC 0 = VARYING_SLOT_VAR0), with sampler 0. */
void *nmxi_heap_fs(struct pipe_context *ctx, uint32_t slot);
void *
nmxi_heap_fs(struct pipe_context *ctx, uint32_t slot)
{
   struct pipe_screen *screen = ctx->screen;
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, screen->nir_options[MESA_SHADER_FRAGMENT],
                                                  "nmxi heap fs");
   nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "texcoord");
   in->data.location = VARYING_SLOT_VAR0;
   in->data.interpolation = INTERP_MODE_SMOOTH;
   nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "color");
   out->data.location = FRAG_RESULT_DATA0;

   nir_def *coord = nir_trim_vector(&b, nir_load_var(&b, in), 2);
   nir_tex_instr *tex = nir_tex_instr_create(b.shader, 2);
   tex->op = nir_texop_tex;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->dest_type = nir_type_float32;
   tex->coord_components = 2;
   tex->texture_index = 0;
   tex->sampler_index = 0;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, nmxi_heap_handle(&b, nir_imm_int(&b, (int)slot), 0, false));
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(&b, &tex->instr);
   nir_store_var(&b, out, &tex->def, 0xf);

   nir_assign_io_var_locations(b.shader, nir_var_shader_in);
   nir_assign_io_var_locations(b.shader, nir_var_shader_out);
   nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
   if (screen->finalize_nir)
      screen->finalize_nir(screen, b.shader, true);
   struct pipe_shader_state ss = { .type = PIPE_SHADER_IR_NIR };
   ss.ir.nir = b.shader;
   return ctx->create_fs_state(ctx, &ss);
}
