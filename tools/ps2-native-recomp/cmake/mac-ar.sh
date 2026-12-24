#!/bin/sh
# zig's ar for cmake/macos.cmake on a Mac host (the installer: no llvm-ar-21 there)
exec "${PS2_MAC_TOOLS:-$HOME/macport}/zig/zig" ar "$@"
