#!/usr/bin/env python3
"""Option B1, stage 4.2: the Metal plugin's GPU backend as a table, so a process can run on iris instead of Vulkan.

Takes the global function definitions of NullMoth/plugin/nvmtl_vk.c that the rest of the plugin calls (every function
nvmtl_vk.h declares - its macros included - and every one another plugin source mentions), and writes:
  NullMoth/plugin/nvmtl_be.h                     the table (struct nvmtl_be), its ABI fingerprint, the Vulkan prototypes
  NullMoth/plugin/nvmtl_dispatch.c               the public functions, each calling the process's backend; the iris
                                                 table completed (see below) when NVMTL_BACKEND=iris
  mesa/src/gallium/targets/nmxi/nmxi_be_table.c  libnmx_iris's table: nmxi_be_<name> where nmxi_be_impl.h has
                                                 NMXI_HAVE_<name>, NULL everywhere else
and renames the Vulkan definitions (and nvmtl_vk.c's own calls of them) nvmtl_<x> -> nvmtlv_<x>.

An entry iris leaves NULL becomes, in the plugin: the Vulkan function when it is one of COMMON (it touches no Vulkan
object: censuses, counters, SPIR-V parsing, policies), a stub otherwise (logs once, returns a failure).

Run from the repository root after changing the seam:  python3 huawei-port/tools/gen_backend.py
Idempotent: an nvmtl_vk.c already renamed is read through its nvmtlv_ names.
"""
import hashlib
import re
import sys
from pathlib import Path

R = Path(__file__).resolve().parents[2]
PLUGIN = R / 'NullMoth/plugin'
NMXI = R / 'mesa/src/gallium/targets/nmxi'
VK = PLUGIN / 'nvmtl_vk.c'
GENERATED = ('nvmtl_be.h', 'nvmtl_dispatch.c', 'nvmtl_vk.c')

# functions that touch no Vulkan object or state: the iris backend uses the Vulkan backend's own
COMMON = {
    'core_note', 'core_take', 'image_ident', 'perf_note', 'perf_now', 'spirv_has_index1', 'spirv_tess_info',
    'vk_bind_counts', 'vk_bind_time_take', 'vk_bp_time_take', 'vk_bpt_time_take', 'vk_clear_take', 'vk_cmp_take',
    'vk_cmd_counts', 'vk_counts', 'vk_command_pool_stats', 'vk_ds_time_take', 'vk_fb_time_take', 'vk_rp_time_take',
    'vk_submit_wait_stats', 'vk_gsub_nvk_stats', 'vk_res1_stats', 'vk_res2_stats', 'vk_res3_stats', 'vk_mesa_census',
    'vk_diagnostic_policy', 'vk_srgb_format', 'vk_vendor', 'vk_format_block',
}

src = VK.read_text(encoding='utf-8')
others = ''.join(p.read_text(encoding='utf-8', errors='replace') for p in sorted(PLUGIN.glob('*.[mh]'))
                 if p.name not in GENERATED)


def public(name):   # nvmtlv_x -> nvmtl_x
    return 'nvmtl_' + name[len('nvmtlv_'):] if name.startswith('nvmtlv_') else name


def vulkan(name):   # nvmtl_x -> nvmtlv_x
    return 'nvmtlv_' + name[len('nvmtl_'):]


defn = re.compile(r'^(?!static\b)([A-Za-z_][\w \t\*]*?)\b(nvmtlv?_\w+)\s*\(', re.M)
funcs = []   # (public name, return type, params text)
seen = set()
for m in defn.finditer(src):
    ret, name = m.group(1).strip(), m.group(2)
    if ret in ('return', 'else', 'case') or ret.endswith('return'):
        continue
    i, depth = m.end() - 1, 0
    while i < len(src):
        if src[i] == '(':
            depth += 1
        elif src[i] == ')':
            depth -= 1
            if depth == 0:
                break
        i += 1
    j = i + 1
    while j < len(src) and src[j] in ' \t\r\n':
        j += 1
    if j >= len(src) or src[j] != '{':
        continue
    pub = public(name)
    if pub in seen or not re.search(r'\b' + re.escape(pub) + r'\b', others):
        continue
    seen.add(pub)
    params = ' '.join(src[m.end():i].split())
    ret = re.sub(r'__attribute__\s*\(\(.*?\)\)', '', ret).strip()
    funcs.append((pub, ret, params))

funcs.sort(key=lambda f: f[0])


def arg_names(params):
    if params in ('', 'void'):
        return []
    out, depth, cur = [], 0, ''
    for ch in params:
        if ch == ',' and depth == 0:
            out.append(cur)
            cur = ''
            continue
        if ch in '([':
            depth += 1
        elif ch in ')]':
            depth -= 1
        cur += ch
    out.append(cur)
    names = []
    for p in out:
        p = re.sub(r'\[[^\]]*\]', '', p).strip()
        if '(' in p or p == '...':
            sys.exit('unsupported parameter: ' + p)
        names.append(re.findall(r'[A-Za-z_]\w*', p)[-1])
    return names


def field(pub):
    return pub[len('nvmtl_'):]


def failure(name, ret):
    """what a stub returns: -1 for an int that reports success with 0, 0 for a predicate, a count or a size"""
    r = ret.replace('const ', '').strip()
    if r == 'void':
        return ''
    if r == 'char *':
        return ' return "";'
    if r.endswith('*'):
        return ' return NULL;'
    if r == 'int' and not re.search(r'(_on|_available|_serial|_dual_src|_policy|_backend|_same|_fits|_kind)$|_have_|_has_|_is_',
                                    name):
        return ' return -1;'
    return ' return 0;'


missing = sorted(COMMON - {field(n) for n, r, p in funcs})
if missing:
    sys.exit('COMMON names no table function: ' + ' '.join(missing))

abi = hashlib.sha256('\n'.join('%s %s(%s)' % (r, n, p) for n, r, p in funcs).encode()).hexdigest()[:16]

# --- nvmtl_be.h
h = ['/*',
     ' * The Metal plugin\'s GPU backend as a table (option B1, stage 4.2): every function of nvmtl_vk.c the rest of',
     ' * the plugin calls. Generated by huawei-port/tools/gen_backend.py - do not edit.',
     ' * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0',
     ' */',
     '#pragma once',
     '#include <mach/mach.h>',
     '#include "nvmtl_vk.h"',
     '',
     '#define NVMTL_BE_ABI 0x%sull   /* the signatures below: a backend made for others is refused */' % abi,
     '#define NVMTL_BE_N %d' % len(funcs),
     '',
     'struct nvmtl_be {']
for n, r, p in funcs:
    h.append('    %s (*%s)(%s);' % (r, field(n), p or 'void'))
h += ['};', '',
      '/* the Vulkan backend (nvmtl_vk.c) */',
      'extern const struct nvmtl_be nvmtl_be_vulkan;']
for n, r, p in funcs:
    h.append('%s %s(%s);' % (r, vulkan(n), p or 'void'))
h += ['',
      '/* the backend this process runs on: NVMTL_BACKEND=iris picks iris (libnmx_iris), anything else Vulkan */',
      'const struct nvmtl_be *nvmtl_backend(void);',
      'int nvmtl_backend_is_iris(void);',
      '']
(PLUGIN / 'nvmtl_be.h').write_text('\n'.join(h), encoding='utf-8', newline='\n')

# --- nvmtl_dispatch.c
d = ['/*',
     ' * The public nvmtl_vk_* functions: each calls the backend this process runs on (option B1, stage 4.2).',
     ' * Generated by huawei-port/tools/gen_backend.py - do not edit. Included by NVMTLDevice.m after nvmtl_vk.c.',
     ' * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0',
     ' */',
     '#include <dlfcn.h>',
     '#include <pthread.h>',
     '#include <stdlib.h>',
     '#include <string.h>',
     '#include <syslog.h>',
     '#include "nvmtl_be.h"',
     '',
     'const struct nvmtl_be nvmtl_be_vulkan = {']
for n, r, p in funcs:
    d.append('    .%s = %s,' % (field(n), vulkan(n)))
d += ['};',
      '',
      '/* what the iris backend does not have yet: logged once, a failure returned */',
      '#define NVMTL_BE_STUB(what) do { static int said; if (!said) { said = 1; \\',
      '        syslog(LOG_ERR, "NullMoth: %s: iris backend: %s not implemented", getprogname(), what); } } while (0)']
for n, r, p in funcs:
    if field(n) not in COMMON:
        d.append('static %s nvmtl_stub_%s(%s) { NVMTL_BE_STUB("%s");%s }' % (r, field(n), p or 'void', field(n),
                                                                              failure(n, r)))
d += ['',
      'static const struct nvmtl_be *g_nvmtl_be = &nvmtl_be_vulkan;',
      'static struct nvmtl_be g_nvmtl_be_iris_table;',
      'static int g_nvmtl_be_iris;',
      'static pthread_once_t g_nvmtl_be_once = PTHREAD_ONCE_INIT;',
      '',
      '/* iris lives in libnmx_iris (Mesa built from this tree); a library made for another table is refused. Its NULL',
      ' * entries are filled here: the Vulkan backend\'s own where the function touches no Vulkan object, a stub elsewhere. */',
      'static void nvmtl_backend_pick(void)',
      '{',
      '    const char *want = getenv("NVMTL_BACKEND");',
      '    if (!want || strcmp(want, "iris")) return;',
      '    void *lib = dlopen("/Library/GPUBundles/nvmtl/libnmx_iris.dylib", RTLD_NOW | RTLD_LOCAL);',
      '    typedef const struct nvmtl_be *(*table_fn)(uint64_t abi);',
      '    table_fn fn = lib ? (table_fn)dlsym(lib, "nmxi_backend") : NULL;',
      '    const struct nvmtl_be *iris = fn ? fn(NVMTL_BE_ABI) : NULL;',
      '    if (!iris) {',
      '        syslog(LOG_ERR, "NullMoth: %s: NVMTL_BACKEND=iris but no iris backend (%s) - staying on Vulkan", getprogname(),',
      '               !lib ? dlerror() : !fn ? "libnmx_iris has no nmxi_backend" : "libnmx_iris was made for another table");',
      '        return;',
      '    }',
      '    struct nvmtl_be *t = &g_nvmtl_be_iris_table;',
      '    unsigned own = 0;']
for n, r, p in funcs:
    f = field(n)
    fallback = 'nvmtl_be_vulkan.%s' % f if f in COMMON else 'nvmtl_stub_%s' % f
    d.append('    t->%s = iris->%s ? (own++, iris->%s) : %s;' % (f, f, f, fallback))
d += ['    /* the prologue hooks iris calls around a submission (they are set later, so their addresses) */',
      '    typedef void (*host_fn)(void *const hooks[2]);',
      '    host_fn host = (host_fn)dlsym(lib, "nmxi_backend_host");',
      '    if (host) { void *const hooks[2] = { (void *)&nvmtl_pre_submit_hook, (void *)&nvmtl_pre_release_hook }; host(hooks); }',
      '    g_nvmtl_be = t;',
      '    g_nvmtl_be_iris = 1;',
      '    syslog(LOG_ERR, "NullMoth: %s: GPU backend iris (libnmx_iris): %u of %d functions its own, %d shared with Vulkan",',
      '           getprogname(), own, NVMTL_BE_N, %d);' % len(COMMON),
      '}',
      '',
      'const struct nvmtl_be *nvmtl_backend(void)',
      '{',
      '    pthread_once(&g_nvmtl_be_once, nvmtl_backend_pick);',
      '    return g_nvmtl_be;',
      '}',
      '',
      'int nvmtl_backend_is_iris(void)',
      '{',
      '    nvmtl_backend();',
      '    return g_nvmtl_be_iris;',
      '}',
      '']
for n, r, p in funcs:
    call = 'nvmtl_backend()->%s(%s)' % (field(n), ', '.join(arg_names(p)))
    d.append('%s %s(%s) { %s%s; }' % (r, n, p or 'void', '' if r == 'void' else 'return ', call))
d.append('')
(PLUGIN / 'nvmtl_dispatch.c').write_text('\n'.join(d), encoding='utf-8', newline='\n')

# --- the Vulkan definitions renamed (and nvmtl_vk.c's own calls)
for n, r, p in funcs:
    src = re.sub(r'\b' + re.escape(n) + r'\b', vulkan(n), src)
VK.write_text(src, encoding='utf-8', newline='\n')

# --- libnmx_iris's prototypes (nmxi_be.c defines the ones nmxi_be_impl.h lists)
ph = ['/*',
      ' * The iris backend\'s functions (option B1, stage 4.2): nmxi_be_<name> for each table entry, defined in nmxi_be.c',
      ' * where nmxi_be_impl.h has NMXI_HAVE_<name>. Generated by huawei-port/tools/gen_backend.py - do not edit.',
      ' * SPDX-License-Identifier: MIT',
      ' */',
      '#pragma once',
      '#include "nvmtl_be.h"',
      '']
for n, r, p in funcs:
    ph.append('%s nmxi_be_%s(%s);' % (r, field(n), p or 'void'))
ph.append('')
(NMXI / 'nmxi_be.h').write_text('\n'.join(ph), encoding='utf-8', newline='\n')

# --- libnmx_iris's table
t = ['/*',
     ' * The iris backend\'s table (option B1, stage 4.2): nmxi_be_<name> where nmxi_be_impl.h has NMXI_HAVE_<name>,',
     ' * NULL everywhere else (the plugin fills those). Generated by huawei-port/tools/gen_backend.py - do not edit.',
     ' * SPDX-License-Identifier: MIT',
     ' */',
     '#include <stddef.h>',
     '#include "nmxi_be.h"',
     '#include "nmxi_be_impl.h"',
     '',
     'static const struct nvmtl_be nmxi_be = {']
for n, r, p in funcs:
    f = field(n)
    t.append('#ifdef NMXI_HAVE_%s' % f)
    t.append('    .%s = nmxi_be_%s,' % (f, f))
    t.append('#endif')
t += ['};', '',
      '__attribute__((visibility("default"))) const struct nvmtl_be *nmxi_backend(uint64_t abi);',
      '__attribute__((visibility("default"))) const struct nvmtl_be *',
      'nmxi_backend(uint64_t abi)',
      '{',
      '   return abi == NVMTL_BE_ABI ? &nmxi_be : NULL;',
      '}',
      '']
(NMXI / 'nmxi_be_table.c').write_text('\n'.join(t), encoding='utf-8', newline='\n')

print('%d functions (%d common), ABI %s' % (len(funcs), len(COMMON), abi))
