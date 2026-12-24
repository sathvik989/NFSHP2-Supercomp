// The pads at a fixed point of the frame (2026-12-18, NATIVE_PORT.md "the pad lock"; the lead: "we will make the controller
// reading native and steady, that way we can fine tune rumble as well").
//
// libpad's DMA buffer PadDMABuf (release 0x2DFB40, 0x200 bytes: per port two halves of 0x80, the newer picked by the frame
// word at +0x58) is written by the IOP's PADMAN a few hundred EE cycles after each vblank. The game reads it in
// ReadJoystickData (release 0x11C950, scePadRead) once a frame: a frame that waited for its vblank reads before that DMA (the
// pads as of the vblank before), one that ran past its vblank could read after it (one frame newer). So the emulated cost of
// a frame's drawing decided when a press reached the car: widescreen's wider culling moved the held cross of the gameplay
// oracle one frame earlier.
//
// NFS_PAD_LOCK (on in every mode, the lead 2026-12-18: "steady everywhere because I need that crisp input"; =0 off): each half PADMAN DMAs into PadDMABuf
// lands at its time but with the reply bytes (buttons, sticks, pressures: +0x00..0x1F) of the half it replaces; its own
// reply bytes are written at the next vblank (ps2::set_pad_buffer, runtime/src/iop/sif.cpp). Every read in a frame sees the
// controller as polled at the vblank before the frame's start - the case of every race frame that waits for its vblank, now
// also of those that do not - while the driver's state bytes keep PADMAN's timing. The bytes stay PADMAN's.
// Measured: gameplay oracle same with it, also with widescreen / 1080p (where it differed from race frame 1 without it); the
// whole-memory oracle made before it differs from the first menu press (frame 600), because the front end reads after
// PADMAN's DMA in every frame of that run (frames 489-1800): its presses reach the menus a frame later, so the whole-memory
// reference was re-recorded with the lock on. PS2_PAD_LOCK_FROM=<frame> (a test knob in the runtime): the lock only from
// that frame; from 2200 (the race) the old whole-memory reference is same.
//
// Where rumble goes (for its native tuning, not changed here): out of the game through SetRumble -> scePadSetActDirect (6
// actuator bytes, an EE -> IOP sceSifSetDma into PADMAN's actuator area, ps2::sif::set_dma) -> PADMAN's poll sends them to
// the pad (runtime/src/iop/sio2.cpp, command 0x42 / Feel.rumble) -> ps2::pad_rumble -> the host's controller (host/window.cpp);
// players 3 / 4: rumble4.cpp -> ps2::set_extra_rumble. A native rumble takes the game's actuator bytes at this same vblank.

#include "game/game.hpp"

#include "ps2/system.hpp"

#include <cstdlib>

namespace native::port {

namespace {

const bool g_pad_lock = [] {
    const char *v = std::getenv("NFS_PAD_LOCK");
    if (v && *v == '0') return false;
    ps2::set_pad_buffer(game::PadDMABuf, 0x200u);
    return true;
}();

}

}
