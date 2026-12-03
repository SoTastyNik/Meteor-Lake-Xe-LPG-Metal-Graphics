"""Build libdrm and Mesa's Intel Vulkan driver (ANV) for x86_64 macOS.

On an arm64 host (the original build, build-tree/x86_64-macos.ini) it cross-builds with the project's arm64 CLC tools
in build-tree/tools (mesa_clc, vtn_bindgen2, llvm-spirv). GitHub's arm64 runners are capacity-starved (2026-12-03:
the job was twice "not acquired by Runner of type hosted"), so on an x86_64 host (macos-15-intel) it first builds
mesa_clc and vtn_bindgen2 from this tree against Homebrew's LLVM and SPIRV-LLVM-Translator, then the driver with the
same options as before: the tools run only on the build host, and ANV links nothing new.
The only Huawei change inside Mesa is anv_latitude_heap.h (pci_id 0x7d55), applied beforehand
by huawei-port/apply_identity.py.

Usage (repository root):  python3 huawei-port/build_mesa.py <out dir>
"""
import hashlib
import os
import shutil
import subprocess
import sys
from pathlib import Path

R = Path(__file__).resolve().parent.parent
OUT = Path(sys.argv[1]).resolve()
WORK = OUT / 'work'
PREFIX = WORK / 'sysroot'
TOOLS = R / 'build-tree/tools'
LOGS = OUT / 'logs'


def run(name, cmd, env):
    log = LOGS / f'{name}.log'
    with log.open('w') as f:
        p = subprocess.run(cmd, cwd=R, env=env, stdout=f, stderr=subprocess.STDOUT)
    if p.returncode:
        print(log.read_text()[-12000:])
        raise SystemExit(f'{name} failed ({p.returncode})')


def native_tools(brew, env):
    # x86_64 host: mesa_clc and vtn_bindgen2 built from this tree (Homebrew llvm + spirv-llvm-translator + spirv-tools)
    llvm = brew / 'opt/llvm'
    tenv = dict(env)
    tenv['PATH'] = os.pathsep.join([str(llvm / 'bin'), tenv['PATH']])
    tenv['PKG_CONFIG_PATH'] = os.pathsep.join(str(brew / f'opt/{f}/lib/pkgconfig') for f in
                                              ('spirv-llvm-translator', 'spirv-tools', 'llvm', 'zstd'))
    nat = WORK / 'clc-native.ini'
    nat.write_text("[binaries]\n"
                   f"llvm-config = '{llvm / 'bin/llvm-config'}'\n"
                   f"ar = '{llvm / 'bin/llvm-ar'}'\n")
    run('clc-setup', ['meson', 'setup', str(WORK / 'clc'), 'mesa', '--native-file', str(nat), '--buildtype=release',
                      '-Dvulkan-drivers=', '-Dgallium-drivers=', '-Dplatforms=', '-Dopengl=false', '-Dgles1=disabled',
                      '-Dgles2=disabled', '-Degl=disabled', '-Dglx=disabled', '-Dgbm=disabled', '-Dglvnd=disabled',
                      '-Dllvm=enabled', '-Dshared-llvm=enabled', '-Dmesa-clc=enabled', '-Dinstall-mesa-clc=true',
                      '-Dprecomp-compiler=auto', '-Dmicrosoft-clc=disabled', '-Dspirv-tools=enabled', '-Dtools=',
                      '-Dbuild-tests=false', '-Dxmlconfig=disabled', '-Dexpat=disabled', '-Dzstd=disabled',
                      '-Dvalgrind=disabled', '-Dlibunwind=disabled', '-Dlmsensors=disabled', '-Dvideo-codecs=',
                      '-Dvulkan-layers='], tenv)
    run('clc-build', ['ninja', '-C', str(WORK / 'clc'), 'src/compiler/clc/mesa_clc', 'src/compiler/spirv/vtn_bindgen2'], tenv)
    bin_dir = WORK / 'tools-bin'
    bin_dir.mkdir(exist_ok=True)
    for t in ('src/compiler/clc/mesa_clc', 'src/compiler/spirv/vtn_bindgen2'):
        shutil.copy2(WORK / 'clc' / t, bin_dir / Path(t).name)
    glslang = shutil.which('glslangValidator', path=tenv['PATH']) or shutil.which('glslang', path=tenv['PATH'])
    assert glslang, 'no glslang'
    if Path(glslang).name != 'glslangValidator':
        (bin_dir / 'glslangValidator').symlink_to(glslang)
    (LOGS / 'tool-deps.txt').write_text(subprocess.run(['otool', '-L', str(bin_dir / 'mesa_clc'), str(bin_dir / 'vtn_bindgen2')],
                                                       capture_output=True, text=True).stdout)
    return bin_dir, llvm


def main():
    host = subprocess.check_output(['uname', '-m'], text=True).strip()
    assert host in ('arm64', 'x86_64'), host
    for d in (WORK, LOGS):
        d.mkdir(parents=True, exist_ok=True)
    assert b'pci_id == 0x7d55' in (R / 'mesa/src/intel/vulkan/anv_latitude_heap.h').read_bytes(), 'identity patch missing'
    brew = Path(subprocess.check_output(['brew', '--prefix'], text=True).strip())
    env = dict(os.environ)
    env['MACOSX_DEPLOYMENT_TARGET'] = '15.0'
    if host == 'arm64':
        for p in (TOOLS / 'bin').iterdir():
            p.chmod(0o755)
        tool_bin, llvm = TOOLS / 'bin', brew / 'opt/llvm@20'
        env['DYLD_FALLBACK_LIBRARY_PATH'] = str(TOOLS / 'lib')
        # record what the host tools need, for diagnosing a missing LLVM/clang runtime
        (LOGS / 'tool-deps.txt').write_text(subprocess.run(['otool', '-L', str(TOOLS / 'bin/mesa_clc'), str(TOOLS / 'bin/vtn_bindgen2')],
                                                           capture_output=True, text=True).stdout)
    else:
        env['PATH'] = os.pathsep.join([str(Path(sys.executable).parent), str(brew / 'opt/bison/bin'), str(brew / 'opt/flex/bin'),
                                       env['PATH']])
        tool_bin, llvm = native_tools(brew, env)
    env['PATH'] = os.pathsep.join([str(Path(sys.executable).parent), str(tool_bin), str(brew / 'opt/bison/bin'),
                                   str(brew / 'opt/flex/bin'), env['PATH']])

    # Apple ar cannot write the empty archives Mesa declares (libintel_decoder_gen.a); llvm-ar can
    assert (llvm / 'bin/llvm-ar').is_file()
    cross = WORK / 'x86_64-macos.ini'
    cross.write_text(f"""[binaries]
c = ['clang', '-arch', 'x86_64', '-mmacosx-version-min=15.0']
cpp = ['clang++', '-arch', 'x86_64', '-mmacosx-version-min=15.0']
objc = ['clang', '-arch', 'x86_64', '-mmacosx-version-min=15.0']
ar = '{llvm / 'bin/llvm-ar'}'
strip = 'strip'
pkg-config = '{shutil.which('pkg-config', path=env['PATH'])}'
[host_machine]
system = 'darwin'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
[properties]
pkg_config_libdir = '{PREFIX / 'lib/pkgconfig'}'
needs_exe_wrapper = {'true' if host == 'arm64' else 'false'}
""")

    run('libdrm-setup', ['meson', 'setup', str(WORK / 'libdrm'), 'libdrm', '--cross-file', str(cross), '--prefix', str(PREFIX),
                         '--buildtype=release', '-Dintel=disabled', '-Dradeon=disabled', '-Damdgpu=disabled',
                         '-Dnouveau=disabled', '-Dvmwgfx=disabled', '-Dtests=false', '-Dinstall-test-programs=false'], env)
    run('libdrm-build', ['ninja', '-C', str(WORK / 'libdrm'), 'install'], env)

    run('mesa-setup', ['meson', 'setup', str(WORK / 'mesa'), 'mesa', '--cross-file', str(cross), '--prefix', str(PREFIX),
                       '--buildtype=release', '-Dvulkan-drivers=intel', '-Dgallium-drivers=', '-Dplatforms=',
                       '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=disabled', '-Degl=disabled', '-Dglx=disabled',
                       '-Dgbm=disabled', '-Dglvnd=disabled', '-Dllvm=disabled', '-Dmesa-clc=system',
                       '-Dmicrosoft-clc=disabled', '-Dintel-rt=disabled', '-Dvideo-codecs=', '-Dvulkan-layers=',
                       '-Dtools=', '-Dbuild-tests=false', '-Dxmlconfig=disabled', '-Dexpat=disabled', '-Dzstd=disabled',
                       '-Dvalgrind=disabled', '-Dlibunwind=disabled', '-Dlmsensors=disabled', '-Dspirv-tools=disabled'], env)
    run('mesa-build', ['ninja', '-C', str(WORK / 'mesa'), 'src/intel/vulkan/libvulkan_intel.dylib'], env)

    out = OUT / 'nvmtl'
    out.mkdir(exist_ok=True)
    for src in [WORK / 'mesa/src/intel/vulkan/libvulkan_intel.dylib', PREFIX / 'lib/libdrm.2.dylib']:
        dst = out / src.name
        shutil.copy2(src.resolve(), dst)
        assert subprocess.check_output(['lipo', '-archs', str(dst)], text=True).strip() == 'x86_64', dst
        # same install names as the upstream runtime: both live in /Library/GPUBundles/nvmtl
        subprocess.run(['install_name_tool', '-id', f'/Library/GPUBundles/nvmtl/{src.name}', str(dst)], check=True)
    deps = subprocess.check_output(['otool', '-L', str(out / 'libvulkan_intel.dylib')], text=True)
    for line in deps.splitlines()[1:]:
        dep = line.strip().split(' (')[0]
        if dep.endswith('libdrm.2.dylib') and dep != '/Library/GPUBundles/nvmtl/libdrm.2.dylib':
            subprocess.run(['install_name_tool', '-change', dep, '/Library/GPUBundles/nvmtl/libdrm.2.dylib',
                            str(out / 'libvulkan_intel.dylib')], check=True)
    (LOGS / 'anv-deps.txt').write_text(subprocess.check_output(['otool', '-L', str(out / 'libvulkan_intel.dylib')], text=True))
    # nothing from the build host may ship (Homebrew's LLVM, SPIRV-Tools, zstd ...)
    for line in (LOGS / 'anv-deps.txt').read_text().splitlines()[1:]:
        dep = line.strip().split(' (')[0]
        assert dep.startswith(('/usr/lib/', '/System/', '/Library/GPUBundles/nvmtl/')), f'ANV links {dep}'
    for p in out.iterdir():
        subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', str(p)], check=True)
    (OUT / 'SHA256SUMS.txt').write_text(''.join(f'{hashlib.sha256(p.read_bytes()).hexdigest()}  nvmtl/{p.name}\n'
                                                for p in sorted(out.iterdir())))
    print('ANV + libdrm built for x86_64')
    iris_probe(cross, env)


def iris_probe(cross, env):
    # Option B1 (2026-12-03): the Gallium iris driver from this tree, as a static library only - nothing of it ships
    # yet. A separate build directory, so ANV above is untouched; a failure is recorded, not fatal: logs/iris-*.log
    # and iris-status.txt next to ANV tell what has to be ported to macOS.
    status = OUT / 'iris-status.txt'
    try:
        run('iris-setup', ['meson', 'setup', str(WORK / 'iris'), 'mesa', '--cross-file', str(cross), '--prefix', str(PREFIX),
                           # vulkan-drivers=intel as in ANV's build: with no GL/Vulkan consumer Mesa builds NIR
                           # headers-only (with_gfx_compute false) and libnmx_iris lacks every nir_* symbol
                           '--buildtype=release', '-Dvulkan-drivers=intel', '-Dgallium-drivers=iris', '-Dplatforms=',
                           '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=disabled', '-Degl=disabled', '-Dglx=disabled',
                           '-Dgbm=disabled', '-Dglvnd=disabled', '-Dllvm=disabled', '-Dmesa-clc=system',
                           '-Dmicrosoft-clc=disabled', '-Dintel-rt=disabled', '-Dvideo-codecs=', '-Dvulkan-layers=',
                           '-Dgallium-va=disabled', '-Dgallium-rusticl=false', '-Dgallium-extra-hud=false',
                           '-Dtools=', '-Dbuild-tests=false', '-Dxmlconfig=disabled', '-Dexpat=disabled', '-Dzstd=disabled',
                           '-Dvalgrind=disabled', '-Dlibunwind=disabled', '-Dlmsensors=disabled', '-Dspirv-tools=disabled'], env)
        # -k 0: every file that does not compile on macOS shows up in one run. The whole tree: iris, its per-GPU-generation
        # libraries, and the stage 1 skeleton src/gallium/targets/nmxi (libnmx_iris + nmxi-test), whose link shows any
        # symbol iris needs that macOS lacks
        run('iris-build', ['ninja', '-k', '0', '-C', str(WORK / 'iris'), 'src/gallium/drivers/iris/libiris.a',
                           'src/gallium/targets/nmxi/libnmx_iris.dylib', 'src/gallium/targets/nmxi/nmxi-test'], env)
        out = OUT / 'nmxi'
        out.mkdir(exist_ok=True)
        lib, test = out / 'libnmx_iris.dylib', out / 'nmxi-test'
        shutil.copy2((WORK / 'iris/src/gallium/targets/nmxi/libnmx_iris.dylib').resolve(), lib)
        shutil.copy2(WORK / 'iris/src/gallium/targets/nmxi/nmxi-test', test)
        # run from one folder on the Mac; libdrm is the one ANV uses (/Library/GPUBundles/nvmtl)
        subprocess.run(['install_name_tool', '-id', '@loader_path/libnmx_iris.dylib', str(lib)], check=True)
        for dep in subprocess.check_output(['otool', '-L', str(lib)], text=True).splitlines()[1:]:
            d = dep.strip().split(' (')[0]
            if d.endswith('libdrm.2.dylib'):
                subprocess.run(['install_name_tool', '-change', d, '/Library/GPUBundles/nvmtl/libdrm.2.dylib', str(lib)], check=True)
        for dep in subprocess.check_output(['otool', '-L', str(test)], text=True).splitlines()[1:]:
            d = dep.strip().split(' (')[0]
            if d.endswith('libnmx_iris.dylib'):
                subprocess.run(['install_name_tool', '-change', d, '@executable_path/libnmx_iris.dylib', str(test)], check=True)
        deps = subprocess.check_output(['otool', '-L', str(lib), str(test)], text=True)
        (LOGS / 'nmxi-deps.txt').write_text(deps)
        for f in (lib, test):
            subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', str(f)], check=True)
        status.write_text(f'iris built, stage 1 skeleton linked: libnmx_iris.dylib {lib.stat().st_size} bytes, nmxi-test\n{deps}')
        print('iris (Gallium) built from this tree; libnmx_iris + nmxi-test linked')
    except SystemExit as e:
        log = LOGS / 'iris-build.log'
        errs = [l for l in log.read_text(errors='replace').splitlines() if 'error:' in l] if log.exists() else []
        status.write_text(f'iris NOT built: {e}\n{len(errs)} compiler errors\n' + '\n'.join(errs[:300]) + '\n')
        print(f'iris NOT built ({e}); {len(errs)} compiler errors, see iris-status.txt')


if __name__ == '__main__':
    main()
