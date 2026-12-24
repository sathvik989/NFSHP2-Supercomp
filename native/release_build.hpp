#pragma once

#include <cstdlib>

// (RELEASE_CUTS.md section D, the lead 2026-12-23: cuts 1-21 approved, for ALPHA-0.1 only) the release build: the cut features are off. A build
// made with -DNFS_RELEASE_BUILD=1 is one; a development build run with NFS_RELEASE=1 behaves as one (to see the release's game).
// Nothing is deleted: the development build keeps every feature.
namespace native {

inline bool release_build() {
#if defined(NFS_RELEASE_BUILD) && NFS_RELEASE_BUILD
    return true;
#else
    static const bool on = [] { const char *e = std::getenv("NFS_RELEASE"); return e && *e == '1'; }();
    return on;
#endif
}

// The native renderer (NFS_NATIVE_REPLACE=1 / =0): when nothing says, the release has it on (2026-12-23: the first Mac install's start
// script gave none and the PS2's VU / GS drawing ran). Asked by every reader itself: macOS runs static initialisers in link order,
// with no priorities, so a default set by an early constructor (release_env.cpp) can come after them there.
inline bool native_replace() {
    const char *e = std::getenv("NFS_NATIVE_REPLACE");
    if (e && *e) return *e != '0';
    return release_build();
}

}  // namespace native
