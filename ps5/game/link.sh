#!/usr/bin/env bash
# The game's PS5 title: link, sign, lay out the title folder (H145). Run by the build (tools/ps2-native-recomp's CMake,
# target `title`) with the build folder, then every object and archive of the game. The link is PS5_Vulkan's, as its
# template's link-title.sh does it for a title: the RADV release archive, its link recipe (the platform layer's heap,
# thread wraps and libc names), its CRT, its native tool (ELF -> the console's fake SELF) and libc.prx.
#
#   link.sh BUILD_DIR OBJECT-OR-ARCHIVE...
#   NFS_PS5_DEV    the folder with PS5_Vulkan and the title template (default ~/ps5dev)
#   NFS_PS5_LINK_ONLY=1   stop after the link (no signing, no title folder)
#
# What the link leaves undefined is written to BUILD_DIR/link/undefined.txt (one symbol a line, with the first object
# that wants it): the inventory of what the console does not give us.
set -euo pipefail
work=$1
shift
inputs=("$@")
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
dev=${NFS_PS5_DEV:-$HOME/ps5dev}
vulkan="$dev/PS5_Vulkan"
sdk="$dev/nfs_probe/.deps/native/ps5-payload-sdk"
archive=${RADV_ARCHIVE:-$vulkan/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a}
tool="$vulkan/build/host/ps5-native-tool"
native="$vulkan/tooling/native"
param="$here/sce_sys/param.json"
export PS5_CLANG=${PS5_CLANG:-$(command -v clang-21 || command -v clang)}
for file in "$archive" "$tool" "$param" "$sdk/bin/prospero-lld" "$vulkan/tools/radv-link.sh" "$vulkan/runtime/libc.prx"; do
    [[ -e $file ]] || { echo "link.sh: missing $file" >&2; exit 2; }
done
mkdir -p "$work/link/obj" "$work/link/stubs"
cc() { PS5_PAYLOAD_SDK="$sdk" sh "$vulkan/tooling/prospero-clang18" "$@"; }

cc -std=c++20 -O2 -fno-exceptions -fno-rtti -c "$native/app_crt.cpp" -o "$work/link/obj/app_crt.o"
# RADV calls AGC, which the SDK has no stubs for: these name its imports
stub() {
    local library=$1 source=$2
    cc -std=c11 -O2 -fPIC -c "$vulkan/$source" -o "$work/link/obj/${library}_stub.o"
    "$sdk/bin/prospero-lld" --shared -soname "${library}.prx" -o "$work/link/stubs/${library}.so" "$work/link/obj/${library}_stub.o"
}
stub libSceAgc vendor/ps5/sdk/stubs/agc_canary_link_stub.c
stub libSceAgcDriver vendor/ps5/sdk/stubs/agc_driver_canary_link_stub.c

# shellcheck source=/dev/null
source "$vulkan/tools/radv-link.sh"
radv_link_recipe "$vulkan" "$sdk" "$archive" || exit 2
# The flight recorder (host/ps5.cpp) has to know every thread from its start, and pthread_create is already bound to the
# platform's own (its stacks): in a copy of the platform's archive that one gets another name, ours is the bound one and
# calls it.
mkdir -p "$work/link"
"$sdk/bin/llvm-objcopy" --redefine-sym __wrap_pthread_create=ps5p_wrap_pthread_create "$sdk/target/lib/libps5platform.a" "$work/link/libps5platform_nfs.a" || exit 2
# The heap's allocator with spin locks (mspace_spin.c: the game thread slept up to 150 ms a frame on an arena's mutex)
cc -std=gnu11 -O2 -fPIC -w -I"$dev/PS5_PayloadSDK/platform/src/dlmalloc" -c "$here/mspace_spin.c" -o "$work/link/obj/mspace.o" || exit 2
"$sdk/bin/llvm-ar" d "$work/link/libps5platform_nfs.a" mspace.o && (cd "$work/link/obj" && "$sdk/bin/llvm-ar" rs "$work/link/libps5platform_nfs.a" mspace.o) || exit 2
for i in "${!radv_link_inputs[@]}"; do
    [[ ${radv_link_inputs[$i]} == "$sdk/target/lib/libps5platform.a" ]] && radv_link_inputs[$i]="$work/link/libps5platform_nfs.a"
done

# What Rust's standard library (and libc++: pathconf) names and the console's libc lacks or leaves null in a title: bound to host/ps5.cpp's refusals, kept local
# (a title may not export libc's names; the recipe's own bound names are in its map the same way)
{
    printf '{\n    local:\n'
    for name in accept4 getpeereid killpg mkfifo pipe2 setgid dl_iterate_phdr \
            chown lchown fchown chroot fork linkat setpgid setsid pathconf gai_strerror pthread_setname_np; do
        radv_link_flags+=("--defsym=$name=nfs_ps5_$name")
        printf '        %s;\n' "$name"
    done
    # host/main.cpp's weak reference to the profile writer (a -fprofile-generate build's): null here, as in any build
    # without a profile - but the title converter refuses an import nothing exports
    # (and Rust std's two weak references it tests before spawning a process: null = "the system does not have it")
    for name in __llvm_profile_write_file posix_spawn_file_actions_addchdir posix_spawn_file_actions_addchdir_np; do
        radv_link_flags+=("--defsym=$name=0")
        printf '        %s;\n' "$name"
    done
    # (host/launch.cpp's path calls and getenv, bound below with --wrap: not for export either)
    for name in getenv fopen open stat lstat mkdir rmdir unlink remove rename truncate utimes chmod realpath chdir getcwd opendir access readlink; do
        printf '        __wrap_%s;\n' "$name"
    done
    printf '        ps5p_wrap_pthread_create;\n'
    printf '};\n'
} > "$work/link/nfs-local.map"
radv_link_flags+=(--version-script "$work/link/nfs-local.map")
# The path calls (and getenv, for the start-up report) go through host/launch.cpp's (the run folder a title cannot chdir to; writes under the read-only data root)
for name in getenv fopen open stat lstat mkdir rmdir unlink remove rename truncate utimes chmod realpath chdir getcwd opendir access readlink; do
    radv_link_flags+=("--wrap=$name")
done

# Two Rust archives, each with its own copy of Rust's standard library (built from source for the console's target, so
# the copies differ and both get pulled: "duplicate symbol: rust_eh_personality"). The shader translator's archive is
# made one object with only its three C functions visible; the game port's archive keeps the standard library's names.
for i in "${!inputs[@]}"; do
    if [[ ${inputs[$i]} == */libps2_shaderc.a ]]; then
        "$sdk/bin/prospero-lld" -r --whole-archive "${inputs[$i]}" -o "$work/link/obj/ps2_shaderc.o"
        "$sdk/bin/llvm-objcopy" --keep-global-symbol=ps2_shaderc_compile --keep-global-symbol=ps2_shaderc_free \
            --keep-global-symbol=ps2_shaderc_fingerprint "$work/link/obj/ps2_shaderc.o"
        inputs[$i]="$work/link/obj/ps2_shaderc.o"
    fi
done

# (zlib: the RADV archive, linked whole, carries it - ours would define every name twice)
# Our archives twice over (--start-group): the game, the runtime and the Rust archives name each other
set +e
"$sdk/bin/prospero-lld" "${radv_linker_script[@]}" --eh-frame-hdr "${radv_link_flags[@]}" \
    --version-script "$native/app-symbols.map" --exclude-libs=ALL \
    --error-limit=0 -e _start -o "$work/link/llvm-pie.elf" \
    "$work/link/obj/app_crt.o" --start-group "${inputs[@]}" --end-group \
    "$work/link/stubs/libSceAgc.so" "$work/link/stubs/libSceAgcDriver.so" \
    "${radv_link_inputs[@]}" \
    --as-needed "$sdk"/target/lib/*.so > "$work/link/link.log" 2>&1
status=$?
set -e
grep -E "undefined symbol" "$work/link/link.log" | sed -E 's/.*undefined symbol: //' | sort -u > "$work/link/undefined.txt" || true
if (( status )); then
    echo "link.sh: the link failed: $(wc -l < "$work/link/undefined.txt") undefined symbols ($work/link/undefined.txt), log $work/link/link.log" >&2
    grep -vE "undefined symbol|>>> " "$work/link/link.log" | head -20 >&2 || true
    exit 1
fi
# An import only libkernel_sys's or libScePosixForWebKit's stubs define is null in a title (its first call jumps to 0):
# refuse it here, not on the console (the template's check)
# (2026-12-24, the PS5 kit on the Mac: its bash 3.2 cannot parse a case inside <(...) inside $(...): the two lists go to files)
"$sdk/bin/llvm-nm" -D --undefined-only "$work/link/llvm-pie.elf" | awk '$1 == "U" { sub(/@.*/, "", $2); print $2 }' | sort -u > "$work/link/wanted.txt"
for library in "$sdk"/target/lib/*.so "$work/link/stubs/libSceAgc.so" "$work/link/stubs/libSceAgcDriver.so"; do
    case ${library##*/} in
        libkernel_sys.so | libScePosixForWebKit.so) continue ;;
    esac
    "$sdk/bin/llvm-nm" -D --defined-only "$library" 2>/dev/null | awk '{ print $NF }'
done | sort -u > "$work/link/exported.txt"
null_imports=$(comm -23 "$work/link/wanted.txt" "$work/link/exported.txt")
printf '%s\n' "$null_imports" > "$work/link/null_imports.txt"
if [[ -n $null_imports ]]; then
    echo "link.sh: imports that no module a title loads exports (null at run time): ${null_imports//$'\n'/ }" >&2
    exit 1
fi
"$sdk/bin/llvm-nm" -D --undefined-only "$work/link/llvm-pie.elf" | awk '$1 == "U" { print $2 }' | sort -u > "$work/link/imports.txt"
[[ -n ${NFS_PS5_LINK_ONLY:-} ]] && { echo "==> linked: $work/link/llvm-pie.elf ($(wc -l < "$work/link/imports.txt") imports)"; touch "$work/eboot.elf"; exit 0; }

"$tool" link --in "$work/link/llvm-pie.elf" --out "$work/eboot.elf.new" \
    --stub-dir "$sdk/target/lib" --stub "$work/link/stubs/libSceAgc.so" --stub "$work/link/stubs/libSceAgcDriver.so" \
    --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name eboot.elf
title_id=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["titleId"])' "$param")
app="$work/dist/$title_id"
mkdir -p "$app/sce_sys" "$app/sce_module"
"$tool" self --sign --in "$work/eboot.elf.new" --out "$app/eboot.bin" --magic 0x1D3D154F
"$tool" self --inspect --file "$app/eboot.bin" > /dev/null
cp "$param" "$app/sce_sys/param.json"
[[ -f $here/sce_sys/icon0.png ]] && cp "$here/sce_sys/icon0.png" "$app/sce_sys/icon0.png"
# (2026-12-24, the PS5 kit on the Mac / Windows: no sha256sum there) the C runtime's checksum, checked by Python
python3 - "$vulkan/runtime" <<'PY' || exit 2
import hashlib, os, sys
d = sys.argv[1]
for line in open(os.path.join(d, 'libc.prx.sha256')):
    want, name = line.split()[0], line.split()[-1].lstrip('*')
    if hashlib.sha256(open(os.path.join(d, name), 'rb').read()).hexdigest() != want:
        sys.exit('link.sh: %s does not match its checksum' % name)
PY
cp "$vulkan/runtime/libc.prx" "$app/sce_module/libc.prx"
mv "$work/eboot.elf.new" "$work/eboot.elf"
echo "==> $title_id: $app (eboot.bin $(wc -c < "$app/eboot.bin" | tr -d " ") bytes, $(wc -l < "$work/link/imports.txt") imports)"
