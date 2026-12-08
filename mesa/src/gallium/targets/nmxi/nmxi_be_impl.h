/*
 * The functions of the plugin's backend table (nvmtl_be.h) the iris backend has (option B1, stage 4.2): one
 * NMXI_HAVE_<name> per function nmxi_be.c defines as nmxi_be_<name>. The others are stubs (nmxi_be_table.c).
 * SPDX-License-Identifier: MIT
 */
#pragma once

/* 4.2a: the device */
#define NMXI_HAVE_vk_init 1
#define NMXI_HAVE_vk_device_name 1
#define NMXI_HAVE_vk_set_accelerator 1
#define NMXI_HAVE_vk_windowserver_serial 1
#define NMXI_HAVE_vk_limits 1
#define NMXI_HAVE_vk_pubcaps 1
#define NMXI_HAVE_vk_has_unified_memory 1
#define NMXI_HAVE_vk_vram_bytes 1
#define NMXI_HAVE_vk_working_set 1
#define NMXI_HAVE_vk_vram_free_now 1
#define NMXI_HAVE_vk_vram_headroom 1
#define NMXI_HAVE_vk_vram_room 1
#define NMXI_HAVE_vk_allocated_bytes 1
#define NMXI_HAVE_vk_rt_available 1
#define NMXI_HAVE_vk_texel_on 1
#define NMXI_HAVE_vk_dual_src 1
#define NMXI_HAVE_vk_have_provoking_last 1
#define NMXI_HAVE_vk_host_import_align 1

/* 4.2a: buffers */
#define NMXI_HAVE_vk_buffer_create 1
#define NMXI_HAVE_vk_buffer_destroy 1
#define NMXI_HAVE_vk_buffer_retire 1
#define NMXI_HAVE_vk_buffer_address 1
#define NMXI_HAVE_vk_buffer_size_align 1

/* 4.2a: images, views, samplers, image data, the bindless heap */
#define NMXI_HAVE_vk_format_is_storage 1
#define NMXI_HAVE_vk_image_create_typed 1
#define NMXI_HAVE_vk_image_destroy 1
#define NMXI_HAVE_vk_image_upload_barrier 1
#define NMXI_HAVE_vk_image_view_create_range 1
#define NMXI_HAVE_vk_image_view_create_range_aspect 1
#define NMXI_HAVE_vk_image_view_create_range_swz 1
#define NMXI_HAVE_vk_image_view_destroy 1
#define NMXI_HAVE_vk_image_write_region_level_layer 1
#define NMXI_HAVE_vk_image_read_region_level_layer 1
#define NMXI_HAVE_vk_image_write 1
#define NMXI_HAVE_vk_image_read 1
#define NMXI_HAVE_vk_sampler_create 1
#define NMXI_HAVE_vk_sampler_create_desc 1
#define NMXI_HAVE_vk_sampler_destroy 1
#define NMXI_HAVE_vk_bindless_put 1
#define NMXI_HAVE_vk_bindless_drop 1
#define NMXI_HAVE_vk_bindless_rewrite 1

/* 4.2a: heaps, placed buffers and textures, imported pages, textures over buffers */
#define NMXI_HAVE_vk_heap_create 1
#define NMXI_HAVE_vk_heap_destroy 1
#define NMXI_HAVE_vk_buffer_create_placed 1
#define NMXI_HAVE_vk_buffer_import_host 1
#define NMXI_HAVE_vk_image_create_buffer_alias_mod 1
#define NMXI_HAVE_vk_image_create_buffer_alias 1
#define NMXI_HAVE_vk_image_size_align 1
#define NMXI_HAVE_vk_image_placed_fits 1
#define NMXI_HAVE_vk_image_create_typed_placed 1

/* 4.2b: pipelines */
#define NMXI_HAVE_vk_pipeline_create_rt 1
#define NMXI_HAVE_vk_compute_pipeline_create 1
#define NMXI_HAVE_vk_pipeline_destroy 1
#define NMXI_HAVE_vk_pipeline_sig 1
#define NMXI_HAVE_vk_pipeline_compatible 1
#define NMXI_HAVE_vk_pipeline_stats 1

/* 4.2b: command buffers - recording, passes, binding, draws, copies, submission */
#define NMXI_HAVE_vk_queue_create 1
#define NMXI_HAVE_vk_queue_destroy 1
#define NMXI_HAVE_vk_cmd_begin 1
#define NMXI_HAVE_vk_cmd_abandon 1
#define NMXI_HAVE_vk_inflight_new 1
#define NMXI_HAVE_vk_inflight_free 1
#define NMXI_HAVE_vk_submit_begin_at 1
#define NMXI_HAVE_vk_submit_finish 1
#define NMXI_HAVE_vk_submit_wait_at 1
#define NMXI_HAVE_vk_pre_open 1
#define NMXI_HAVE_vk_pre_copy 1
#define NMXI_HAVE_vk_pre_fill 1
#define NMXI_HAVE_vk_pre_hold 1
#define NMXI_HAVE_vk_cmd_retire_view 1
#define NMXI_HAVE_vk_cmd_attachment_view_n 1
#define NMXI_HAVE_vk_cmd_attachment_view 1
#define NMXI_HAVE_vk_cmd_attachment_view_fmt 1
#define NMXI_HAVE_vk_pass_kind 1
#define NMXI_HAVE_vk_cmd_begin_pass 1
#define NMXI_HAVE_vk_cmd_empty_pass 1
#define NMXI_HAVE_vk_cmd_end_render 1
#define NMXI_HAVE_vk_bind_buffer 1
#define NMXI_HAVE_vk_bind_buffer_offset 1
#define NMXI_HAVE_vk_bind_texture_view 1
#define NMXI_HAVE_vk_bind_storage_view 1
#define NMXI_HAVE_vk_bind_sampler 1
#define NMXI_HAVE_vk_bind_parked_sampler 1
#define NMXI_HAVE_vk_parked_samplers_keep 1
#define NMXI_HAVE_vk_cmd_bind_set 1
#define NMXI_HAVE_vk_cmd_bind_pipeline 1
#define NMXI_HAVE_vk_cmd_vertex_inputs 1
#define NMXI_HAVE_vk_cmd_set_viewport 1
#define NMXI_HAVE_vk_cmd_set_scissor 1
#define NMXI_HAVE_vk_cmd_set_cull 1
#define NMXI_HAVE_vk_cmd_set_topology_restart 1
#define NMXI_HAVE_vk_cmd_set_blend_color 1
#define NMXI_HAVE_vk_cmd_set_line_width 1
#define NMXI_HAVE_vk_cmd_set_provoking 1
#define NMXI_HAVE_vk_cmd_set_polygon_mode 1
#define NMXI_HAVE_vk_cmd_set_depth_clip 1
#define NMXI_HAVE_vk_cmd_set_stencil_ref 1
#define NMXI_HAVE_vk_cmd_set_depth 1
#define NMXI_HAVE_vk_cmd_draw 1
#define NMXI_HAVE_vk_cmd_draw_indexed 1
#define NMXI_HAVE_vk_cmd_barrier 1
#define NMXI_HAVE_vk_cmd_barrier_c2c 1
#define NMXI_HAVE_vk_cmd_retire_occlusion 1
#define NMXI_HAVE_vk_cmd_prepare_sampled_image 1
#define NMXI_HAVE_vk_cmd_copy_buffer 1
#define NMXI_HAVE_vk_cmd_fill_buffer 1
#define NMXI_HAVE_vk_cmd_write_word 1
#define NMXI_HAVE_vk_cmd_copy_image_sub3 1
#define NMXI_HAVE_vk_cmd_copy_image_sub 1
#define NMXI_HAVE_vk_cmd_copy_image 1
#define NMXI_HAVE_vk_cmd_clear_image 1
#define NMXI_HAVE_vk_cmd_copy_buffer_to_image_level_layer 1
#define NMXI_HAVE_vk_cmd_copy_image_to_buffer_level_layer 1
#define NMXI_HAVE_vk_copy_buffer 1
#define NMXI_HAVE_vk_copy_image 1
#define NMXI_HAVE_vk_copy_aspect_override 1
#define NMXI_HAVE_vk_trace_buffers 1
