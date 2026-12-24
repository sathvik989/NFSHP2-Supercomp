#pragma once

// What still reaches the emulated GS (H15, phase 3): NFS_GS_LEFTOVER_LOG=1 prints once a second, per tick, the
// primitives the emulated GS rasterised (by GIF path and the textures / frames they used), the native hooks' fallbacks
// to the PS2 path (which hook, why, from where) and the native surfaces' reloads / resolves / display read-outs with
// the reasons they were needed (leftover.cpp).

#include <cstdint>

namespace native::leftover {

bool on();

// Why a surface op was needed: the GS-memory access that made it (ps2::gs::gpu::VramAccess, 0-8), or the native side's
// own reasons
enum Reason : unsigned {
    kOther, kDrawTexture, kDrawFrame, kDrawZ, kUpload, kCopySource, kCopyDest, kDownload, kDisplay,  // = VramAccess
    kNewSurface,      // a surface's first use loads GS memory
    kGrown,           // a surface made taller: the new one reloads what the old one had
    kNativeOverlap,   // a native draw into another surface over the same GS memory
    kSurfaceOverlap,  // a surface brought up to date resolves the overlapping one's newer rows first
    kReasons
};
enum Op : unsigned { kReload, kResolve, kDisplayOut, kOps };
void surface_op(Op op, unsigned reason_mask);  // GS thread; reason_mask: 1 << Reason

// A native hook that left a call to the PS2 path
enum Hook : unsigned { kModel, kSkinned, kAttachDirect, kPoly, kPoly3D, kEndStrip, kEnvMap, kFogDof, kAddData, kDownsample, kHooks };
void fallback(Hook hook, const char *why, std::uint32_t caller);  // EE thread

void frame();  // the eDisplayFrame hook: one tick; the line once a second

}
