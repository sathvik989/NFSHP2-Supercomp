#!/usr/bin/env python3
"""The PS5 title from its compiled parts, on any computer (2026-12-24, the PS5 kit; the lead: "port link.sh"): link.sh and
PS5_Vulkan's radv-link.sh recipe step for step, with the payload SDK wrappers' fixed flags written out, calling an LLVM's
tools directly - no bash, no wrappers, paths passed whole (a folder with a space is fine).

    link.py <work folder> <inputs...> [--kit DIR] [--llvm DIR] [--lld FILE] [--tool FILE] [--builtins FILE] [--link-only]

  --kit       the folder with PS5_Vulkan/, PS5_PayloadSDK/, nfs_probe/ (default $NFS_PS5_DEV, else ~/ps5dev)
  --llvm      an LLVM whose bin/ has clang, ld.lld, llvm-objcopy, llvm-ar, llvm-nm (default $PS5_LLVM, else the clang on PATH's)
  --lld       another ld.lld than the LLVM's (Linux: the official LLVM's needs libxml2.so.2, gone from newer systems; the
              setup gives Rust's, which needs only the basic libraries)
  --tool      ps5-native-tool (default PS5_Vulkan/build/host/ps5-native-tool[.exe])
  --builtins  the compiler's x86-64 builtins (default <clang's resource dir>/lib/linux/..., else the kit's extra/clang_rt/...)
Writes <work>/link/* and <work>/dist/<title id>/ (eboot.bin, sce_module/libc.prx, sce_sys/) as link.sh does.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = '.exe' if os.name == 'nt' else ''


def fail(text, code=2):
    print('link.py: ' + text, file=sys.stderr)
    sys.exit(code)


def run(cmd, **kw):
    r = subprocess.run([str(c) for c in cmd], **kw)
    if r.returncode:
        fail('%s failed (exit code %d)' % (os.path.basename(str(cmd[0])), r.returncode), 1)
    return r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('work')
    ap.add_argument('inputs', nargs='*')
    ap.add_argument('--kit', default=os.environ.get('NFS_PS5_DEV') or os.path.expanduser('~/ps5dev'))
    ap.add_argument('--llvm', default=os.environ.get('PS5_LLVM', ''))
    ap.add_argument('--lld', default='')
    ap.add_argument('--tool', default='')
    ap.add_argument('--builtins', default='')
    ap.add_argument('--link-only', action='store_true', default=bool(os.environ.get('NFS_PS5_LINK_ONLY')))
    a = ap.parse_args()

    work, inputs = os.path.abspath(a.work), [os.path.abspath(p) for p in a.inputs]
    vulkan = os.path.join(a.kit, 'PS5_Vulkan')
    sdk = os.path.join(a.kit, 'nfs_probe', '.deps', 'native', 'ps5-payload-sdk')
    archive = os.environ.get('RADV_ARCHIVE') or os.path.join(vulkan, '.deps', 'native', 'radv-release', 'lib', 'libvulkan_radeon.ps5.a')
    tool = a.tool or os.path.join(vulkan, 'build', 'host', 'ps5-native-tool' + EXE)
    native = os.path.join(vulkan, 'tooling', 'native')
    param = os.path.join(HERE, 'sce_sys', 'param.json')
    if a.llvm:
        bindir = os.path.join(a.llvm, 'bin')
    else:
        found = shutil.which('clang-21') or shutil.which('clang')
        if not found:
            fail('no clang: give --llvm')
        bindir = os.path.dirname(os.path.realpath(found))
    tl = lambda name: os.path.join(bindir, name + EXE)
    clang, lld, objcopy, ar, nm = tl('clang'), tl('ld.lld'), tl('llvm-objcopy'), tl('llvm-ar'), tl('llvm-nm')
    lld = a.lld or lld
    for f in (archive, tool, param, clang, lld, objcopy, ar, nm, os.path.join(vulkan, 'runtime', 'libc.prx')):
        if not os.path.exists(f):
            fail('missing ' + f)
    obj, stubs = os.path.join(work, 'link', 'obj'), os.path.join(work, 'link', 'stubs')
    os.makedirs(obj, exist_ok=True)
    os.makedirs(stubs, exist_ok=True)

    def cc(*args):   # PS5_Vulkan/tooling/prospero-clang18's call
        run([clang, '-target', 'x86_64-sie-ps5', '-fvisibility-nodllstorageclass=default', '-isysroot', sdk,
             '-isystem', os.path.join(sdk, 'target', 'include', 'c++', 'v1'), '-isystem', os.path.join(sdk, 'target', 'include'),
             '-fno-stack-protector', '-fno-plt', '-femulated-tls', '-fdenormal-fp-math=ieee', *args])

    def ld(*args):   # the SDK's bin/prospero-lld's call (no -pie for --shared / -r / --static; its script unless -T is given)
        pie = [] if any(x in args for x in ('--shared', '-r', '--static')) else ['-pie']
        script = [] if any(x in args for x in ('--script', '-T')) else ['-T' + os.path.join(sdk, 'ldscripts', 'elf_x86_64.x')]
        return [lld, '-m', 'elf_x86_64', *pie, *script, '--eh-frame-hdr', '-z', 'max-page-size=0x4000', '-mllvm',
                '-emulated-tls', *args, '--hash-style=gnu']

    cc('-std=c++20', '-O2', '-fno-exceptions', '-fno-rtti', '-c', os.path.join(native, 'app_crt.cpp'), '-o', os.path.join(obj, 'app_crt.o'))
    for library, source in (('libSceAgc', 'vendor/ps5/sdk/stubs/agc_canary_link_stub.c'),
                            ('libSceAgcDriver', 'vendor/ps5/sdk/stubs/agc_driver_canary_link_stub.c')):
        o = os.path.join(obj, library + '_stub.o')
        cc('-std=c11', '-O2', '-fPIC', '-c', os.path.join(vulkan, *source.split('/')), '-o', o)
        run(ld('--shared', '-soname', library + '.prx', '-o', os.path.join(stubs, library + '.so'), o))

    # ---- PS5_Vulkan/tools/radv-link.sh's radv_link_recipe
    builtins = a.builtins
    if not builtins:
        res = subprocess.run([clang, '--print-resource-dir'], capture_output=True, text=True).stdout.strip()
        builtins = os.path.join(res, 'lib', 'linux', 'libclang_rt.builtins-x86_64.a')
        if not os.path.isfile(builtins):
            builtins = os.path.join(a.kit, 'extra', 'clang_rt', 'libclang_rt.builtins-x86_64.a')
    lib = lambda *p: os.path.join(sdk, 'target', 'lib', *p)
    platform = lib('libps5platform.a')
    linker_script = ['-T', os.path.join(vulkan, 'tooling', 'psbc', 'ps5-pie-unwind.ld'), '-L', native]
    link_inputs = ['-L', lib(), '--whole-archive', archive, '--no-whole-archive', '--start-group', lib('libc++.a'),
                   lib('libc++abi.a'), lib('libunwind.a'), builtins, platform, '--end-group']
    flags = ['--wrap=pthread_create', '--wrap=pthread_join', '--wrap=pthread_detach', '--wrap=fclose', '--wrap=fflush']
    flags += ['--wrap=' + n for n in 'malloc calloc realloc free posix_memalign aligned_alloc memalign malloc_usable_size '
                                     'reallocf reallocarray getline getdelim'.split()]
    flags += ['--defsym=%s=ps5_%s' % (n, n) for n in (
        'qsort_r mkstemps openlog popen pclose open_memstream __xuname __assert __memset_chk regcomp regexec regfree '
        'regerror localtime_r newlocale freelocale strtod_l strtof_l dladdr utimensat localeconv_l strtoll_l strtoull_l '
        'strtold_l snprintf_l sscanf_l asprintf_l strcoll_l strxfrm_l strftime_l wcscoll_l wcsxfrm_l btowc_l wctob_l '
        'iswctype_l mbrlen_l mbrtowc_l mbsrtowcs_l mbsnrtowcs_l wcrtomb_l wcsnrtombs_l mbtowc_l ___mb_cur_max_l '
        '___runetype_l ___tolower_l ___toupper_l __runes_for_locale catopen catgets catclose backtrace '
        'backtrace_symbols_fd __cxa_thread_atexit_impl').split()]
    platform_symbols = subprocess.run([nm, '--defined-only', platform], capture_output=True, text=True).stdout.splitlines()
    defined = lambda name: any(line.endswith(' T ' + name) for line in platform_symbols)
    if defined('ps5_localeconv'):
        flags.append('--defsym=localeconv=ps5_localeconv')
    flags += ['--defsym=%s=ps5_%s' % (n, n) for n in (
        'arc4random arc4random_buf arc4random_uniform gmtime_r statvfs fstatvfs futimens clock_nanosleep getaddrinfo '
        'freeaddrinfo if_nameindex if_freenameindex opendir fdopendir readdir rewinddir dirfd closedir nl_langinfo '
        'nl_langinfo_l getpwuid_r posix_fallocate access openat unlinkat fchmodat fstatat mkdirat renameat '
        'memfd_create').split()]
    flags += ['--defsym=%s=ps5_%s' % (n, n) for n in 'strcasestr mkstemp readlink link symlink'.split() if defined('ps5_' + n)]
    radv_map = os.path.join(work, 'link', 'radv-platform-local.map')
    with open(radv_map, 'w', newline='\n') as f:
        f.write('{\n    local:\n' + ''.join('        %s;\n' % x[len('--defsym='):].split('=')[0]
                                           for x in flags if x.startswith('--defsym=')) + '};\n')
    flags += ['--version-script', radv_map]
    for f in (archive, platform, lib('libc++.a'), lib('libc++abi.a'), lib('libunwind.a'), builtins):
        if not os.path.isfile(f):
            fail('missing ' + f)

    # ---- link.sh: the platform library with our pthread_create wrapper's name and our spinning mspace
    mine = os.path.join(work, 'link', 'libps5platform_nfs.a')
    run([objcopy, '--redefine-sym', '__wrap_pthread_create=ps5p_wrap_pthread_create', platform, mine])
    cc('-std=gnu11', '-O2', '-fPIC', '-w', '-I' + os.path.join(a.kit, 'PS5_PayloadSDK', 'platform', 'src', 'dlmalloc'), '-c',
       os.path.join(HERE, 'mspace_spin.c'), '-o', os.path.join(obj, 'mspace.o'))
    run([ar, 'd', mine, 'mspace.o'])
    run([ar, 'rs', mine, 'mspace.o'], cwd=obj)
    link_inputs = [mine if x == platform else x for x in link_inputs]

    local = ('accept4 getpeereid killpg mkfifo pipe2 setgid dl_iterate_phdr chown lchown fchown chroot fork linkat setpgid '
             'setsid pathconf gai_strerror pthread_setname_np').split()
    zero = '__llvm_profile_write_file posix_spawn_file_actions_addchdir posix_spawn_file_actions_addchdir_np'.split()
    wrapped = ('getenv fopen open stat lstat mkdir rmdir unlink remove rename truncate utimes chmod realpath chdir getcwd '
               'opendir access readlink').split()
    flags += ['--defsym=%s=nfs_ps5_%s' % (n, n) for n in local] + ['--defsym=%s=0' % n for n in zero]
    nfs_map = os.path.join(work, 'link', 'nfs-local.map')
    with open(nfs_map, 'w', newline='\n') as f:
        f.write('{\n    local:\n' + ''.join('        %s;\n' % n for n in local + zero) +
                ''.join('        __wrap_%s;\n' % n for n in wrapped) + '        ps5p_wrap_pthread_create;\n};\n')
    flags += ['--version-script', nfs_map] + ['--wrap=' + n for n in wrapped]

    for i, p in enumerate(inputs):   # the shader compiler's Rust archive: one object, three names global (two copies of std)
        if os.path.basename(p) == 'libps2_shaderc.a':
            o = os.path.join(obj, 'ps2_shaderc.o')
            run(ld('-r', '--whole-archive', p, '-o', o))
            run([objcopy, '--keep-global-symbol=ps2_shaderc_compile', '--keep-global-symbol=ps2_shaderc_free',
                 '--keep-global-symbol=ps2_shaderc_fingerprint', o])
            inputs[i] = o

    elf = os.path.join(work, 'link', 'llvm-pie.elf')
    so = sorted(os.path.join(lib(), f) for f in os.listdir(lib()) if f.endswith('.so'))   # (bash's glob order: by name)
    with open(os.path.join(work, 'link', 'link.log'), 'w') as log:
        r = subprocess.run(ld(*linker_script, '--eh-frame-hdr', *flags, '--version-script', os.path.join(native, 'app-symbols.map'),
                              '--exclude-libs=ALL', '--error-limit=0', '-e', '_start', '-o', elf, os.path.join(obj, 'app_crt.o'),
                              '--start-group', *inputs, '--end-group', os.path.join(stubs, 'libSceAgc.so'),
                              os.path.join(stubs, 'libSceAgcDriver.so'), *link_inputs, '--as-needed', *so),
                           stdout=log, stderr=subprocess.STDOUT)
    text = open(os.path.join(work, 'link', 'link.log'), errors='replace').read().splitlines()
    undefined = sorted({x.split('undefined symbol: ', 1)[1] for x in text if 'undefined symbol: ' in x})
    with open(os.path.join(work, 'link', 'undefined.txt'), 'w', newline='\n') as f:
        f.write(''.join(u + '\n' for u in undefined))
    if r.returncode:
        print('link.py: the link failed: %d undefined symbols (%s), log %s' % (
            len(undefined), os.path.join(work, 'link', 'undefined.txt'), os.path.join(work, 'link', 'link.log')), file=sys.stderr)
        for x in [x for x in text if 'undefined symbol' not in x and '>>> ' not in x][:20]:
            print(x, file=sys.stderr)
        sys.exit(1)

    def dynamic(path, which):
        return subprocess.run([nm, '-D', which, path], capture_output=True, text=True).stdout.splitlines()
    wanted = sorted({x.split()[1].split('@')[0] for x in dynamic(elf, '--undefined-only') if len(x.split()) == 2 and x.split()[0] == 'U'})
    exported = set()
    for library in so + [os.path.join(stubs, 'libSceAgc.so'), os.path.join(stubs, 'libSceAgcDriver.so')]:
        if os.path.basename(library) in ('libkernel_sys.so', 'libScePosixForWebKit.so'):
            continue
        exported |= {x.split()[-1] for x in dynamic(library, '--defined-only') if x.split()}
    null_imports = [w for w in wanted if w not in exported]
    with open(os.path.join(work, 'link', 'null_imports.txt'), 'w', newline='\n') as f:
        f.write('\n'.join(null_imports) + '\n')
    if null_imports:
        fail('imports that no module a title loads exports (null at run time): ' + ' '.join(null_imports), 1)
    imports = sorted({x.split()[1] for x in dynamic(elf, '--undefined-only') if len(x.split()) == 2 and x.split()[0] == 'U'})
    with open(os.path.join(work, 'link', 'imports.txt'), 'w', newline='\n') as f:
        f.write(''.join(i + '\n' for i in imports))
    if a.link_only:
        print('==> linked: %s (%d imports)' % (elf, len(imports)))
        open(os.path.join(work, 'eboot.elf'), 'a').close()
        return

    new = os.path.join(work, 'eboot.elf.new')
    run([tool, 'link', '--in', elf, '--out', new, '--stub-dir', lib(), '--stub', os.path.join(stubs, 'libSceAgc.so'),
         '--stub', os.path.join(stubs, 'libSceAgcDriver.so'), '--module-sdk', '0x02000009', '--companion-sdk', '0x08050001',
         '--file-name', 'eboot.elf'])
    title_id = json.load(open(param))['titleId']
    app = os.path.join(work, 'dist', title_id)
    os.makedirs(os.path.join(app, 'sce_sys'), exist_ok=True)
    os.makedirs(os.path.join(app, 'sce_module'), exist_ok=True)
    run([tool, 'self', '--sign', '--in', new, '--out', os.path.join(app, 'eboot.bin'), '--magic', '0x1D3D154F'])
    run([tool, 'self', '--inspect', '--file', os.path.join(app, 'eboot.bin')], stdout=subprocess.DEVNULL)
    shutil.copyfile(param, os.path.join(app, 'sce_sys', 'param.json'))
    if os.path.isfile(os.path.join(HERE, 'sce_sys', 'icon0.png')):
        shutil.copyfile(os.path.join(HERE, 'sce_sys', 'icon0.png'), os.path.join(app, 'sce_sys', 'icon0.png'))
    rt = os.path.join(vulkan, 'runtime')
    for line in open(os.path.join(rt, 'libc.prx.sha256')):
        want, name = line.split()[0], line.split()[-1].lstrip('*')
        if hashlib.sha256(open(os.path.join(rt, name), 'rb').read()).hexdigest() != want:
            fail('%s does not match its checksum' % name)
    shutil.copyfile(os.path.join(rt, 'libc.prx'), os.path.join(app, 'sce_module', 'libc.prx'))
    os.replace(new, os.path.join(work, 'eboot.elf'))
    print('==> %s: %s (eboot.bin %d bytes, %d imports)' % (title_id, app, os.path.getsize(os.path.join(app, 'eboot.bin')), len(imports)))


if __name__ == '__main__':
    main()
