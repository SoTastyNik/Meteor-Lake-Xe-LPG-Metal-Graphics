"""Assemble the HUAWEI MateBook 14 graphics package from the three CI build outputs.

Usage (repository root, macOS):
  python3 huawei-port/package.py <kernel out> <desktop out> <mesa out> <package dir>

Rebuilt here for 8086:7D55: NMXGPU, NMXAccel, LatitudeMTLFB, LatitudePanelClaim, NVMTLDriver,
libnvmtl_translate, ANV (libvulkan_intel) and libdrm, plus the boot helpers.
Hardware-independent upstream files are taken from latitude-runtime/ and verified against its
SHA256SUMS.txt: the Vulkan loader, air-opt, ICD manifest, i915 firmware, the plugin's
NVIDIA-video/SASS resources. air-runtime/libLLVM.dylib is not in git; it comes from the NullMoth
2.0.2 release the port is based on and must match the hash the runtime records.
"""
import hashlib
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tarfile
import urllib.request
from pathlib import Path

R = Path(__file__).resolve().parent.parent
HERE = Path(__file__).resolve().parent
KERNEL, DESKTOP, MESA, PKG = (Path(a).resolve() for a in sys.argv[1:5])
UP = R / 'latitude-runtime'
NULLMOTH = ('https://github.com/nullmoth/nvidia-macos-driver/releases/download/v2.0.2/nullmoth-nvidia-2.0.2.tar.gz')
LLVM_RELEASE = ('https://github.com/SoTastyNik/Meteor-Lake-Xe-LPG-Metal-Graphics/releases/download/air-runtime-llvm-1/'
                'libLLVM.dylib')
MESA_RELEASE = 'https://github.com/SoTastyNik/Meteor-Lake-Xe-LPG-Metal-Graphics/releases/download/mesa-anv-1/'
MESA_SHA = {'libvulkan_intel.dylib': '560be39107e829fe7d151253ccfaf7e7ba801f329a1934e1cec5e912d24a888c',
            'libdrm.2.dylib': 'f56a2e55c591cff9baa6e7e1e2ce38b8fbe6ebc3cbc154f4543164d061335be6'}


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def upstream_sums():
    sums = {}
    for line in (UP / 'SHA256SUMS.txt').read_text().splitlines():
        h, name = line.split(None, 1)
        sums[name.strip()] = h
    return sums


def copy_verified(rel, sums, dst):
    src = UP / rel
    assert sha(src) == sums[rel], f'upstream file changed: {rel}'
    dst.parent.mkdir(parents=True, exist_ok=True)
    if src.is_symlink():
        dst.symlink_to(os.readlink(src))
    else:
        shutil.copy2(src, dst)


def sign(p):
    subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', str(p)], check=True)
    subprocess.run(['codesign', '--verify', '--strict', str(p)], check=True)


def main():
    if PKG.exists():
        shutil.rmtree(PKG)
    lib = PKG / 'Library'
    sums = upstream_sums()

    # Kernel extensions (AuxKC) and the OpenCore-injected panel claim
    ext = lib / 'Extensions'
    ext.mkdir(parents=True)
    shutil.copytree(KERNEL / 'NMXGPU.kext', ext / 'NMXGPU.kext')
    for k in ['NMXAccel.kext', 'LatitudeMTLFB.kext', 'NMXAGDC.kext']:
        shutil.copytree(DESKTOP / 'Extensions' / k, ext / k)
    for k in ['LatitudePanelClaim.kext', 'HuaweiI2CMeteorLake.kext']:
        shutil.copytree(DESKTOP / 'EFI-Kexts' / k, PKG / 'EFI-Kexts' / k)

    # Metal plugin bundle
    bundle = lib / 'GPUBundles/NVMTLDriver.bundle'
    macos = bundle / 'Contents/MacOS'
    macos.mkdir(parents=True)
    info = plistlib.loads((UP / 'Library/GPUBundles/NVMTLDriver.bundle/Contents/Info.plist').read_bytes())
    info['CFBundleVersion'] = info['CFBundleShortVersionString'] = '0.3.19'
    (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps(info))
    shutil.copy2(DESKTOP / 'GPUBundles/NVMTLDriver', macos / 'NVMTLDriver')
    shutil.copy2(DESKTOP / 'GPUBundles/libnvmtl_translate.dylib', macos / 'libnvmtl_translate.dylib')
    subprocess.run(['install_name_tool', '-id', '@loader_path/libnvmtl_translate.dylib', str(macos / 'libnvmtl_translate.dylib')], check=True)
    for rel in sorted(sums):
        if rel.startswith('Library/GPUBundles/NVMTLDriver.bundle/') and not rel.endswith(
                ('/NVMTLDriver', '/libnvmtl_translate.dylib', '/Info.plist', '/air-runtime/libLLVM.dylib')):
            copy_verified(rel, sums, PKG / rel)
    llvm_rel = 'Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib'
    data = None
    # 2026-11-25: NullMoth removed its v2.0.2 release (404); an earlier package of ours (workflow input llvm_run) holds
    # the same libLLVM.dylib, checked against the same runtime hash below
    prev = os.environ.get('NMX_PREV_PACKAGE')
    if prev and Path(prev).exists():
        with tarfile.open(prev) as t:
            member = next((m for m in t.getmembers() if m.name.endswith('/' + llvm_rel)), None)
            if member:
                data = t.extractfile(member).read()
    if data is None:
        # 2026-11-29: the durable copy, a release asset of this fork
        try:
            with urllib.request.urlopen(LLVM_RELEASE) as r:
                data = r.read()
        except OSError as e:
            print('libLLVM.dylib release asset unavailable:', e)
    if data is None:
        archive = PKG.parent / 'nullmoth-nvidia-2.0.2.tar.gz'
        if not archive.exists():
            urllib.request.urlretrieve(NULLMOTH, archive)
        with tarfile.open(archive) as t:
            member = next(m for m in t.getmembers() if m.name.endswith('/' + llvm_rel) or m.name == llvm_rel)
            data = t.extractfile(member).read()
    # a copy from our own package was ad-hoc re-signed by sign() below: the v83 package's (CI 45561884064), which the
    # release asset air-runtime-llvm-1 also holds, is accepted too
    signed_copies = {'2a6d807ce8f3a3ab772e8f861ff40cff63363b90ee1d80ca7e289147b39405aa'}
    assert hashlib.sha256(data).hexdigest() in {sums[llvm_rel]} | signed_copies, 'libLLVM.dylib does not match the runtime hash'
    (PKG / llvm_rel).write_bytes(data)

    # Vulkan backend: rebuilt ANV + libdrm, upstream loader/air-opt/ICD
    nvmtl = lib / 'GPUBundles/nvmtl'
    for rel in sorted(sums):
        if rel.startswith('Library/GPUBundles/nvmtl/') and not rel.endswith(('/libvulkan_intel.dylib', '/libdrm.2.dylib')):
            copy_verified(rel, sums, PKG / rel)
    # v96: where ANV came from is written into the package (Library/NullMoth/mesa-source.txt), and a build that is meant
    # to carry Mesa built from this tree (NMX_REQUIRE_TREE_MESA=1: the workflow ran its mesa job) fails instead of
    # quietly taking an older copy - the native path changes ANV itself
    origin = {}
    for name in ['libvulkan_intel.dylib', 'libdrm.2.dylib']:
        if (MESA / 'nvmtl' / name).is_file():
            shutil.copy2(MESA / 'nvmtl' / name, nvmtl / name)
            origin[name] = f"built from this tree, commit {os.environ.get('GITHUB_SHA', 'unknown')[:12]}, run {os.environ.get('GITHUB_RUN_ID', '?')}"
            continue
        assert os.environ.get('NMX_REQUIRE_TREE_MESA') != '1', f'{name}: the mesa job built nothing - refusing an older copy'
        # 2026-11-30: the Mesa artifact of mesa_run expired (14 days) and Mesa cannot be rebuilt here (no macOS arm64
        # runners): the same ANV and libdrm come from the earlier package (workflow input llvm_run)
        if prev and Path(prev).exists():
            with tarfile.open(prev) as t:
                member = next(m for m in t.getmembers() if m.name.endswith('/Library/GPUBundles/nvmtl/' + name))
                (nvmtl / name).write_bytes(t.extractfile(member).read())
            print(f'{name} taken from the earlier package {prev}')
            origin[name] = f'taken from the earlier package (workflow input llvm_run)'
            continue
        # the durable copy: release mesa-anv-1 of this fork (the v87/v88 build, ad-hoc signed; re-signed below)
        with urllib.request.urlopen(MESA_RELEASE + name) as r:
            data = r.read()
        assert hashlib.sha256(data).hexdigest() == MESA_SHA[name], f'{name} from the release does not match'
        (nvmtl / name).write_bytes(data)
        print(f'{name} taken from the release mesa-anv-1')
        origin[name] = 'taken from the release mesa-anv-1'
    # option B1, stage 4.2: the plugin's iris backend (picked per process with NVMTL_BACKEND=iris; Vulkan stays the
    # default), when the mesa job's iris build linked it
    if (MESA / 'nmxi' / 'libnmx_iris.dylib').is_file():
        shutil.copy2(MESA / 'nmxi' / 'libnmx_iris.dylib', nvmtl / 'libnmx_iris.dylib')
        origin['libnmx_iris.dylib'] = f"built from this tree, commit {os.environ.get('GITHUB_SHA', 'unknown')[:12]}, run {os.environ.get('GITHUB_RUN_ID', '?')}"
    (lib / 'NullMoth').mkdir(parents=True, exist_ok=True)
    (lib / 'NullMoth/mesa-source.txt').write_text(''.join(f'{k}: {v}\n' for k, v in origin.items()))
    copy_verified('Library/GPUBundles/nvmtl-allow.txt', sums, lib / 'GPUBundles/nvmtl-allow.txt')

    # Firmware (GuC 70.53.0 / HuC 8.5.4 / DMC 2.23 / GSC 102.1.15.1926: same Meteor Lake firmware Linux loads on this laptop)
    for rel in sorted(sums):
        if rel.startswith('Library/NullMoth/firmware/'):
            copy_verified(rel, sums, PKG / rel)

    # Boot helpers and the panel loader daemon
    nm = lib / 'NullMoth'
    for name in ['latitude-desktop-journal', 'latitude-gpu-identity']:
        shutil.copy2(DESKTOP / 'NullMoth' / name, nm / name)
    shutil.copy2(R / 'port-artifacts/desktop-0.3.5/load-panel-framebuffer.sh', nm / 'load-panel-framebuffer.sh')
    (lib / 'LaunchDaemons').mkdir()
    shutil.copy2(HERE / 'com.huawei-mtl.panel-load.plist', lib / 'LaunchDaemons/com.huawei-mtl.panel-load.plist')

    # Tools, installer, licences
    tools = PKG / 'tools'
    shutil.copytree(DESKTOP / 'tools', tools)
    for name in ['install.sh', 'uninstall.sh', 'collect.sh', 'README-RU.txt']:
        shutil.copy2(HERE / name, PKG / name)
    shutil.copytree(UP / 'licenses', PKG / 'licenses')
    for name in ['NMXGPU-UUID.txt']:
        shutil.copy2(KERNEL / name, PKG / name)
    for name in ['NMXAccel', 'LatitudeMTLFB', 'NMXAGDC', 'LatitudePanelClaim']:
        for suffix in ['UUID', 'VERSION']:
            shutil.copy2(DESKTOP / f'{name}-{suffix}.txt', PKG / f'{name}-{suffix}.txt')
    (PKG / 'NMXGPU-VERSION.txt').write_text(plistlib.loads((ext / 'NMXGPU.kext/Contents/Info.plist').read_bytes())['CFBundleVersion'] + '\n')

    # Every Mach-O is x86_64 and freshly ad-hoc signed; bundles are sealed last
    for p in sorted(PKG.rglob('*')):
        if p.is_file() and not p.is_symlink() and p.read_bytes()[:4] == bytes.fromhex('cffaedfe'):
            assert subprocess.check_output(['lipo', '-archs', str(p)], text=True).strip() == 'x86_64', p
            p.chmod(0o755)
            main_exe = (p.parent.name == 'MacOS' and p.parent.parent.parent.suffix == '.bundle'
                        and p.name == p.parent.parent.parent.stem)
            if '.kext/' not in str(p) and not main_exe:  # nested code first; the bundle seal covers its executable
                sign(p)
    for p in [bundle, *ext.iterdir(), *(PKG / 'EFI-Kexts').iterdir()]:
        sign(p)
    for p in [PKG / 'install.sh', PKG / 'uninstall.sh', PKG / 'collect.sh', nm / 'load-panel-framebuffer.sh']:
        p.chmod(0o755)
        subprocess.run(['/bin/bash', '-n', str(p)], check=True)
    subprocess.run(['plutil', '-lint', str(lib / 'LaunchDaemons/com.huawei-mtl.panel-load.plist')], check=True)

    manifest = {
        'target': {'model': 'HUAWEI FLMH-XX (MateBook 14, 2024)', 'cpu': 'Intel Core Ultra 5 125H',
                   'gpu': '8086:7D55 rev 08', 'subsystem': '19E5:3E71', 'panel': 'EDO142 2880x1920 OLED'},
        'base': 'VedCloud/Meteor-Lake-Xe-LPG-Metal-Graphics (Dell Latitude 5350, 8086:7D45)',
        'macos': 'Sequoia 15 (upstream evidence: 15.8.1 24H32)',
        'hardware_tested': False,
    }
    (PKG / 'MANIFEST.json').write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + '\n')
    (PKG / 'SHA256SUMS.txt').write_text(''.join(f'{sha(p)}  {p.relative_to(PKG).as_posix()}\n'
                                                for p in sorted(PKG.rglob('*'))
                                                if p.is_file() and p.name != 'SHA256SUMS.txt'))
    with tarfile.open(PKG.parent / f'{PKG.name}.tar.gz', 'w:gz') as t:
        t.add(PKG, arcname=PKG.name)
    print('package ready:', PKG)


if __name__ == '__main__':
    main()
