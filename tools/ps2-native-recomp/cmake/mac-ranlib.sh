#!/bin/sh
# zig's ranlib for cmake/macos.cmake on a Mac host (the installer: no llvm-ranlib-21 there)
exec "${PS2_MAC_TOOLS:-$HOME/macport}/zig/zig" ranlib "$@"
