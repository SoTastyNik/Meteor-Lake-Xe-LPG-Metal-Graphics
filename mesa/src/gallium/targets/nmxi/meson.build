# NullMoth / MateBook 14 (option B1): the Metal plugin's future Gallium backend on iris, without the Vulkan API.
# Stage 1: libnmx_iris (open, clear, wait, read back) and nmxi-test to run it on the Mac.
# SPDX-License-Identifier: MIT

libnmx_iris = shared_library(
  'nmx_iris',
  files('nmxi.c', 'nmxi_spirv.c', 'nmxi_bench.c'),
  include_directories : [
    inc_src, inc_include, inc_util, inc_gallium, inc_gallium_aux, inc_gallium_drivers, inc_gallium_winsys,
  ],
  link_with : [libgallium],
  dependencies : [driver_iris, idep_mesautil, idep_nir, idep_vtn, idep_xmlconfig, dep_libdrm],
  gnu_symbol_visibility : 'hidden',
  install : false,
)

nmxi_test = executable(
  'nmxi-test',
  files('nmxi-test.c'),
  link_with : [libnmx_iris],
  install : false,
)
