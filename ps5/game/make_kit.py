#!/usr/bin/env python3
"""The PS5 kit (2026-12-24, the lead's option A: the PS5 tools built once, handed out): everything PS5-side that the
installers on Linux, the Mac and Windows need to make the PS5 package - the same file for every system. Made here, from the
development machine's toolchain (~/ps5dev, H144) and our own builds; the computer that makes the package adds only its own
LLVM 21.1.8, CMake / Ninja and Python (the installer's downloads).

    make_kit.py [--dev ~/ps5dev] [--out <folder>]   -> <out>/ps5kit-<date>.tar.xz and ps5/game/kit.json (its size, SHA-256)

Inside, laid out as ~/ps5dev (link.py's --kit):
  nfs_probe/.deps/native/ps5-payload-sdk/{target,ldscripts,toolchain}   the payload SDK's PS5 side (GPL-3, PS5_PayloadSDK)
  nfs_probe/ps5/src, nfs_probe/external, nfs_probe/ps5/third_party/volk  the title template's platform code, Vulkan headers,
                                                                          volk (MIT, PS5_VulkanTemplate)
  PS5_Vulkan/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a         the RADV driver for the console (MIT, Mesa / PS5_Vulkan)
  PS5_Vulkan/.deps/native/zlib/root/usr/include                          zlib's headers (zlib licence)
  PS5_Vulkan/tooling/{native,psbc}, runtime/, vendor/ps5/sdk/stubs         the link recipe's pieces, the C runtime (libc.prx), the
                                                                          signing tool's source (built by the installer per system)
  PS5_PayloadSDK/platform/src/dlmalloc                                    the allocator our mspace_spin.c builds against
  extra/clang_rt/libclang_rt.builtins-x86_64.a                           the compiler's x86-64 builtins (LLVM, Apache-2.0)
  rust/libps2_shaderc.a, rust/libnfs_rust_assets.a                        our Rust crates built for the console (PS2_RUST_PREBUILT)
  ps5-pkgkit/                                                             the package tool with ps5/game/pkgkit_big.patch (MIT)
  SOURCES.txt                                                             where every part's source is
"""
import argparse
import datetime
import hashlib
import io
import json
import os
import subprocess
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
PARTS = [
    'nfs_probe/.deps/native/ps5-payload-sdk/target', 'nfs_probe/.deps/native/ps5-payload-sdk/ldscripts',
    'nfs_probe/.deps/native/ps5-payload-sdk/toolchain', 'nfs_probe/ps5/src', 'nfs_probe/external',
    'nfs_probe/ps5/third_party/volk', 'PS5_Vulkan/.deps/native/radv-release/lib',
    'PS5_Vulkan/.deps/native/zlib/root/usr/include', 'PS5_Vulkan/tooling/native', 'PS5_Vulkan/tooling/psbc',
    'PS5_Vulkan/runtime', 'PS5_Vulkan/vendor/ps5/sdk/stubs', 'PS5_PayloadSDK/platform/src/dlmalloc',
]
RUST = [os.path.join(ROOT, 'tools/ps2-native-recomp/runtime/src/vk/shaderc/target/x86_64-sie-ps5-std/release/libps2_shaderc.a'),
        os.path.join(ROOT, 'native/rust_assets/target/x86_64-sie-ps5-std/release/libnfs_rust_assets.a')]
BUILTINS = '/usr/lib/llvm-21/lib/clang/21/lib/linux/libclang_rt.builtins-x86_64.a'
SOURCES = """The PS5 kit's parts and their sources (each under its own licence; the kit is a convenience copy):
- payload SDK (GPL-3.0): https://github.com/mihawk-99/PS5_PayloadSDK
- PS5_Vulkan, its RADV build, tooling, runtime (GPL-3.0 / MIT, Mesa: MIT and others): https://github.com/mihawk-99/PS5_Vulkan
  and https://github.com/mihawk-99/PS5_Mesa
- the title template (MIT): https://github.com/mihawk-99/PS5_VulkanTemplate
- zlib (zlib licence): https://zlib.net
- LLVM's compiler-rt builtins (Apache-2.0 with LLVM exceptions): https://github.com/llvm/llvm-project (21.1.8)
- ps5-pkgkit (MIT) with our patch ps5/game/pkgkit_big.patch
- rust/: our own crates (this project's source: native/rust_assets, tools/ps2-native-recomp/runtime/src/vk/shaderc) built
  for the console with rustc nightly-2026-12-14
"""


def add_tree(tar, src, arc):
    for d, dirs, files in os.walk(src, followlinks=True):   # (target/include_common is a link to a folder)
        dirs[:] = sorted(x for x in dirs if x not in ('.git', '__pycache__'))
        for f in sorted(files):
            p = os.path.join(d, f)
            tar.add(p, arcname=os.path.join(arc, os.path.relpath(p, src)), recursive=False, filter=clean)


def clean(info):
    info.uid = info.gid = 0
    info.uname = info.gname = ''
    info.mtime = 0          # (the same kit from the same files: no times)
    return info


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dev', default=os.path.expanduser('~/ps5dev'))
    ap.add_argument('--out', default=os.path.expanduser('~/ps5dev/out'))
    a = ap.parse_args()
    name = 'ps5kit-%s.tar.xz' % datetime.date.today().isoformat()
    out = os.path.join(a.out, name)
    os.makedirs(a.out, exist_ok=True)
    for part in PARTS:
        if not os.path.isdir(os.path.join(a.dev, part)):
            sys.exit('make_kit.py: missing ' + os.path.join(a.dev, part))
    for f in RUST + [BUILTINS]:
        if not os.path.isfile(f):
            sys.exit('make_kit.py: missing ' + f)
    with tarfile.open(out, 'w:xz', preset=3, dereference=True) as tar:   # (links stored as the files they name: Windows has none, the unpacker refuses them)
        for part in PARTS:
            add_tree(tar, os.path.join(a.dev, part), part)
        for f in RUST:
            tar.add(f, arcname='rust/' + os.path.basename(f), filter=clean)
        tar.add(BUILTINS, arcname='extra/clang_rt/' + os.path.basename(BUILTINS), filter=clean)
        kit_tool = os.path.join(a.dev, 'ps5-pkgkit')
        for d, dirs, files in os.walk(kit_tool):
            dirs[:] = sorted(x for x in dirs if x not in ('.git', '__pycache__', '.pytest_cache'))
            for f in sorted(files):
                p = os.path.join(d, f)
                tar.add(p, arcname=os.path.join('ps5-pkgkit', os.path.relpath(p, kit_tool)), recursive=False, filter=clean)
        data = SOURCES.encode()
        info = tarfile.TarInfo('SOURCES.txt')
        info.size = len(data)
        tar.addfile(clean(info), io.BytesIO(data))
    h = hashlib.sha256()
    with open(out, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    meta = {'file': name, 'size': os.path.getsize(out), 'sha256': h.hexdigest(), 'url': ''}
    with open(os.path.join(HERE, 'kit.json'), 'w', newline='\n') as f:
        json.dump(meta, f, indent=2)
        f.write('\n')
    print('%s: %d bytes, sha256 %s' % (out, meta['size'], meta['sha256']))


if __name__ == '__main__':
    main()
