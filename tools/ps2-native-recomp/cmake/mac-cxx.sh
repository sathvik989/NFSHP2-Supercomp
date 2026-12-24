#!/bin/sh
# The compiler cmake/macos.cmake names: this machine's clang 21 (the speed profile's compiler) compiles, with the Mac headers and libc++
# that zig carries; zig links (its Mac linker and libSystem). PS2_MAC_TOOLS: the folder with zig/. Called as ...-cc (C) or ...-cxx (C++).
t="${PS2_MAC_TOOLS:-$HOME/macport}"; z="$t/zig"; target=x86_64-macos.13.0; triple=x86_64-apple-macos13.0
[ "$PS2_MAC_ARCH" = arm64 ] && target=aarch64-macos.13.0 triple="arm64-apple-macos13.0 -mcpu=apple-m1"   # (mac-arm-cc.sh / mac-arm-cxx.sh)
compile=0; for a in "$@"; do case "$a" in -c|-E|-S|-fsyntax-only) compile=1;; esac; done
# PS2_MAC_COMPILER=zig (the installer on a Mac: no clang 21 there, no Xcode needed): zig's own clang compiles too, with its Mac headers
if [ "$PS2_MAC_COMPILER" = zig ]; then  # (zig makes __DATE__ / __TIME__ errors, for reproducible builds: the build stamp uses them)
    case "$0" in *cxx.sh) exec "$z/zig" c++ -target $target -Wno-error=date-time "$@";; *) exec "$z/zig" cc -target $target -Wno-error=date-time "$@";; esac
fi
if [ $compile = 1 ]; then
    case "$0" in
    *cxx.sh) exec clang++-21 --target=$triple -nostdinc++ -nostdlibinc -isystem "$z/lib/libcxx/include" -isystem "$z/lib/libcxxabi/include" -isystem "$(clang-21 -print-resource-dir)/include" -isystem "$z/lib/libc/include/any-darwin-any" \
        -D_LIBCPP_ABI_VERSION=1 -D_LIBCPP_ABI_NAMESPACE=__1 -D_LIBCPP_HAS_THREADS=1 -D_LIBCPP_HAS_MONOTONIC_CLOCK -D_LIBCPP_HAS_TERMINAL -D_LIBCPP_HAS_MUSL_LIBC=0 -D_LIBCXXABI_DISABLE_VISIBILITY_ANNOTATIONS \
        -D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS -D_LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS=0 -D_LIBCPP_HAS_FILESYSTEM=1 -D_LIBCPP_HAS_RANDOM_DEVICE -D_LIBCPP_HAS_LOCALIZATION -D_LIBCPP_HAS_UNICODE \
        -D_LIBCPP_HAS_WIDE_CHARACTERS -D_LIBCPP_HAS_NO_STD_MODULES -D_LIBCPP_PSTL_BACKEND_SERIAL -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE \
        -D_LIBCPP_ASSERTION_SEMANTIC_DEFAULT=_LIBCPP_ASSERTION_SEMANTIC_IGNORE -Qunused-arguments "$@";;
    *) exec clang-21 --target=$triple -nostdlibinc -isystem "$(clang-21 -print-resource-dir)/include" -isystem "$z/lib/libc/include/any-darwin-any" -Qunused-arguments "$@";;
    esac
fi
case "$0" in *cxx.sh) exec "$z/zig" c++ -target $target "$@";; *) exec "$z/zig" cc -target $target "$@";; esac
