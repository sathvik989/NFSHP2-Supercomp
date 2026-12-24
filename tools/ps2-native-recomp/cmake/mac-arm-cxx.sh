#!/bin/sh
# mac-cxx.sh for Apple's chips
PS2_MAC_ARCH=arm64; export PS2_MAC_ARCH
exec "$(dirname "$0")/mac-cxx.sh" "$@"
