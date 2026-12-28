// The scenery traversal, native (H13, PRESENTER_DESIGN.md phase 4): ScenerySectionHeader::TreeCull (0x0014FFC8) with
// DrawAScenery (0x0014FA68), the walk of a section's scenery tree that picks each instance's level of detail and builds
// its matrix, and GrandSceneryCullInfo::StuffScenery (0x00150B08), which hands the picked instances to eModel::Render.
// DoCulling / CullView / WhatSectionsShouldWeDraw stay the game's (a few calls per view; FindVisibleZone reorders its
// list as it goes).
//
//   NFS_NATIVE_SCENERY=1      the native traversal
//   NFS_NATIVE_SCENERY=check  both: TreeCull runs native first, its draw list is kept and the game's state put back,
//                             then the game's own TreeCull runs and the two lists (models, visibility, matrices bit for
//                             bit, frame memory use) are compared at the next scenery call. StuffScenery: the native
//                             walk's call list (model, matrix, lit or not, flags) against the game's eModel::Render calls
//                             from StuffScenery. The first differences are printed, and a summary every 600 frames.
//
// Interrupts: the generated code unwinds to the top whenever an interrupt is due and resumes later at the saved pc, which
// native code cannot do. The hooks run under ps2::NoUnwind: due events still fire on time, the interrupts are taken at
// the first preemption check after the hook (a few hundred cycles later at most per guest call); a guest call that still
// comes back unwound (a thread switch from a syscall) is reported, and counted in the check's summary.
//
// Exactness: every operation whose result reaches memory is the one the recompiled code runs (fp::ee:: for the FPU,
// vu:: on the CPU's own VU0 registers, fp::cvt_*), so the results are bit-identical in the exact and in the relaxed
// render window alike. The cycle budget is charged block by block as the generated code charges it (one cycle per
// instruction of the path taken), so emulated time, the one way render code reaches the game (H11), does not move.
// ClassifyAABB, CreateFacadeMatrix, eModel::IsLit, elSetupLightContext and eModel::Render are the game's own (guest
// calls, with the return addresses the original passes). What differs: the dead stack below the frames (saved
// registers, the node stack) is not written, temporaries are left as they fall, and interrupts falling due inside the
// native loops are taken at the next guest call instead of at the loop's own preemption check.

#include "coupling_probe.hpp"
#include "port/scenery.hpp"
#include "compose.hpp"
#include "modern_mode.hpp"

#include "port/classify_aabb.hpp"
#include "port/port.hpp"
#include "track_editor.hpp"
#include "backfire.hpp"
#include "weather.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"
#include "views4.hpp"

#include "ps2/fpu.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"
#include "ps2/vu.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

namespace native::port {

namespace {

namespace fp = ps2::fp;
namespace vu = ps2::vu;

constexpr std::uint32_t kTreeCull = game::ScenerySectionHeader_TreeCull, kStuffScenery = game::GrandSceneryCullInfo_StuffScenery;
constexpr std::uint32_t kClassifyAabb = game::ClassifyAABB, kCreateFacadeMatrix = game::CreateFacadeMatrix;
constexpr std::uint32_t kModelRender = game::eModel_Render, kModelIsLit = game::eModel_IsLit, kSetupLightContext = game::elSetupLightContext;
constexpr std::uint32_t kIdentityMatrix = game::eMathIdentityMatrix;  // eMathIdentityMatrix
constexpr std::uint32_t kHackManMatrix = game::hack_man_matrix;   // hack_man_matrix (StuffScenery's elSetupLightContext argument)
constexpr std::uint32_t kBufferPos = game::CurrentBufferPos, kBufferEnd = game::CurrentBufferEnd;  // CurrentBufferPos / End (frame memory)
constexpr std::uint32_t kMallocFailed = game::FrameMallocFailed, kMallocFailAmount = game::FrameMallocFailAmount;

// SceneryCullInfo (0xD0 each, GrandSceneryCullInfo.SceneryCullInfos at +0, NumCullInfos at +0x820)
constexpr std::uint32_t kInfoClip = 0x40, kInfoView = 0x80, kInfoExclude = 0x84, kInfoFirst = 0x88, kInfoCurrent = 0x8C,
                        kInfoTop = 0x90, kInfoPosition = 0xA0, kInfoDirection = 0xB0, kInfoH = 0xC0, kInfoSize = 0xD0;
constexpr std::uint32_t kGrandNumCullInfos = 0x820;
// ScenerySectionHeader: pSceneryInfo +0x14 (0x28 each), pSceneryInstance +0x1C (0x30 each), SceneryTreeNodeTable +0x24
// (0x18 each). SceneryInfo: FarClipSize[3] +0x0C, pModel[3] +0x14, IsFacadeFlag[3] +0x20, Radius +0x24. SceneryInstance:
// BBoxMin[3] / BBoxMax[3] shorts +0 / +6, SceneryInfoNumber +0x0C, ExcludeFlags +0x0E, Position +0x10, Rotation[9] +0x1C.
// SceneryTreeNode: BBoxMin / BBoxMax shorts, NumChildren +0x0C, ChildCodes[] +0x0E (>= 0 an instance, < 0 a node).

enum class Mode { off, native, check };
Mode mode() {
    static const Mode m = [] {
#if !(defined(__AVX2__) || defined(__aarch64__))
        return Mode::off;  // (2026-12-27, GitHub issue 1: without AVX2 no ps2::fp4 - the game's own scenery code)
#endif
        const char *v = std::getenv("NFS_NATIVE_SCENERY");
        if (!v) return Mode::off;
        if (!std::strcmp(v, "check")) return Mode::check;
        return *v == '1' ? Mode::native : Mode::off;
    }();
    return m;
}

std::uint32_t rd32(std::uint32_t a) { return guest::rd<std::uint32_t>(a); }
std::int32_t rd16s(std::uint32_t a) { return guest::rd<std::int16_t>(a); }
void wr32(std::uint32_t a, std::uint32_t v) { ps2::st32(a, v); }
void set_gpr(ps2::Cpu &c, int r, std::uint32_t v) { c.r[r].sd[0] = static_cast<std::int32_t>(v); }

// Guest calls that came back unwound (a thread switch inside: the callee unfinished); none expected, the hooks hold
// interrupts off with ps2::NoUnwind (native.hpp), which is what NFS_NATIVE_SCENERY=1 crashed on without it.
unsigned long g_unwound = 0;

// What the game's TreeCull / StuffScenery preserve for their callers: s0-s7, gp, sp, fp, ra and the FPU's f20-f31. Taken
// at a hook's entry and compared at its exit (every mode): anything the native path leaves different is reported.
struct Preserved {
    std::uint32_t r[12], f[12];
    explicit Preserved(const ps2::Cpu &c) {
        for (int i = 0; i < 8; ++i) r[i] = c.r[16 + i].w[0];
        r[8] = c.r[28].w[0], r[9] = c.r[29].w[0], r[10] = c.r[30].w[0], r[11] = c.r[31].w[0];
        for (int i = 0; i < 12; ++i) f[i] = c.f[20 + i];
    }
};
unsigned long g_left_behind = 0;
void check_preserved(const Preserved &entry, const ps2::Cpu &c, const char *what) {
    const Preserved exit(c);
    static const char *const names[12] = {"s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "gp", "sp", "fp", "ra"};
    for (int i = 0; i < 12; ++i)
        if (entry.r[i] != exit.r[i] && g_left_behind++ < 10)
            std::fprintf(stderr, "[scenery] frame %llu: %s left %s %08X (was %08X)\n", static_cast<unsigned long long>(ps2::frame_count()), what, names[i],
                         exit.r[i], entry.r[i]);
    for (int i = 0; i < 12; ++i)
        if (entry.f[i] != exit.f[i] && g_left_behind++ < 10)
            std::fprintf(stderr, "[scenery] frame %llu: %s left f%d %08X (was %08X)\n", static_cast<unsigned long long>(ps2::frame_count()), what, 20 + i,
                         exit.f[i], entry.f[i]);
}

// a guest call, returning to `ra` as the original's jal does (the eModel::Render hook and the scene snapshot look at it)
void guest_call(ps2::Cpu &c, std::uint32_t target, std::uint32_t ra) {
    set_gpr(c, 31, ra);
    ps2::call(c, target, 32);
    if (c.pc & ps2::kUnwind) {
        if (g_unwound++ < 10)
            std::fprintf(stderr, "[scenery] frame %llu: the guest call to %08X (ra %08X) came back unwound (pc %08X): the native traversal cannot resume it\n",
                         static_cast<unsigned long long>(ps2::frame_count()), target, ra, c.pc);
        c.pc &= ~ps2::kUnwind;
    }
}

// ScenerySectionHeader::DrawAScenery(this, instance number, info, visibility) at 0x0014FA68; `sp` the caller's SP
void draw_a_scenery(ps2::Cpu &c, std::uint32_t self, std::int32_t number, std::uint32_t info, std::uint32_t vis, std::uint32_t sp) {
    const std::uint32_t frame = sp - 128;
    set_gpr(c, 29, frame);
    auto charge = [&](int n) { c.budget -= n; };
    auto done = [&](int n) {  // n: the blocks to the end (1 at 0x14FE78, then the epilogue's 7)
        charge(n);
        set_gpr(c, 29, sp);
    };
    charge(16);
    const std::uint32_t inst = rd32(self + 0x1C) + static_cast<std::uint32_t>(number * 48);
    if (vis == 1) {  // the instance's own box against the view
        charge(34);
        for (int k = 0; k < 3; ++k) {
            wr32(frame + 4u * k, fp::cvt_s_w(static_cast<std::uint32_t>(rd16s(inst + 2u * k))));
            wr32(frame + 16u + 4u * k, fp::cvt_s_w(static_cast<std::uint32_t>(rd16s(inst + 6u + 2u * k))));
        }
        set_gpr(c, 4, frame);
        set_gpr(c, 5, frame + 16);
        set_gpr(c, 6, info + kInfoClip);
        guest_call(c, kClassifyAabb, game::ScenerySectionHeader_DrawAScenery_at_C8);
        set_gpr(c, 29, frame);
        vis = c.r[2].w[0];
        charge(3);
        if (vis == 0) return done(7);
    }
    charge(10);
    const std::uint32_t si = rd32(self + 0x14) + static_cast<std::uint32_t>(rd16s(inst + 0x0C) * 40);
    if (static_cast<std::uint32_t>(rd16s(inst + 0x0E)) & rd32(info + kInfoExclude) & 0xFFu) return done(8);
    // distance along the camera direction and to the camera, in the VU0 as the original
    ps2::Vu0Regs &v = c.vu0;
    ps2::ld128((info + kInfoPosition) & ~15u, v.vf[1]);
    ps2::ld128((inst + 0x10) & ~15u, v.vf[3]);
    std::uint32_t f1 = rd32(si + 0x24);
    vu::sub(v, 15u, 3u, 3u, 1u);
    ps2::ld128((info + kInfoDirection) & ~15u, v.vf[2]);
    ps2::st128(frame & ~15u, v.vf[3]);
    const std::uint32_t f2 = fp::ee::add(c.fcr31, f1, 0x40800000u);  // Radius + 4
    vu::mul(v, 14u, 2u, 3u, 2u);
    vu::addbc(v, 8u, 1u, 2u, v.vf[2].w[1]);
    vu::addbc(v, 8u, 1u, 1u, v.vf[2].w[2]);
    f1 = f2 ^ fp::kSign;
    const bool behind = fp::key(v.vf[1].w[0]) < fp::key(f1);
    ps2::fpu_compare(c, behind);
    charge(21);
    std::int32_t size = 0;
    if (!behind) {
        vu::mul(v, 14u, 1u, 3u, 3u);
        vu::addbc(v, 8u, 2u, 1u, v.vf[1].w[1]);
        vu::addbc(v, 8u, 2u, 2u, v.vf[1].w[2]);
        std::uint32_t f0 = fp::ee::sqrt(c.fcr31, v.vf[2].w[0]);
        f1 = fp::ee::sub(c.fcr31, f0, f2);
        const bool far = fp::key(f2) < fp::key(f1);
        ps2::fpu_compare(c, far);
        charge(12);
        f0 = rd32(info + kInfoH);
        if (far) {  // its size on screen: Radius * H / (distance - Radius)
            f0 = fp::ee::mul(c.fcr31, f2, f0);
            f0 = fp::ee::div(c.fcr31, f0, f1);
            charge(2);
        }
        size = static_cast<std::int32_t>(fp::cvt_w_s(f0));
        charge(4);
    }
    charge(3);
    if (size < 2) return done(7);
    // the level of detail: the first whose FarClipSize the size reaches and that has a model
    std::uint32_t model = 0;
    std::int32_t level = -1, i = 0;
    charge(6);
    bool scan = true;
    if (size >= rd16s(si + 0x0C)) {
        charge(3);
        i = 1;
        if (const std::uint32_t m = rd32(si + 0x14)) {
            charge(3);
            model = m, level = 0, scan = false;
        }
    } else {
        charge(1);
        i = 1;
    }
    while (scan) {
        charge(3);
        if (i >= 3) break;
        charge(5);
        if (size < rd16s(si + 0x0C + 2u * static_cast<std::uint32_t>(i))) {
            ++i;
            continue;
        }
        charge(5);
        const std::uint32_t m = rd32(si + 0x14 + 4u * static_cast<std::uint32_t>(i));
        if (!m) {
            ++i;
            continue;
        }
        model = m, level = i;
        charge(2);
        break;
    }
    charge(2);
    if (!model) return done(7);
    charge(4);
    if (rd16s(inst + 0x0E) & 0x200) {  // no matrix: drawn with the identity (world-space scenery)
        charge(5);
        const std::uint32_t cur = rd32(info + kInfoCurrent);
        if (!(cur < rd32(info + kInfoTop))) return done(7);
        charge(5);
        wr32(info + kInfoCurrent, cur + 8);
        wr32(cur, model + vis);
        wr32(cur + 4, 0);
        return done(7);
    }
    // the matrix, 64 bytes of frame memory
    const std::uint32_t pos = rd32(kBufferPos);
    charge(5);
    std::uint32_t matrix = 0;
    if (pos + 64u < rd32(kBufferEnd)) {
        wr32(kBufferPos, pos + 64u);
        matrix = pos;
        charge(1);
    } else {
        const std::uint32_t amount = rd32(kMallocFailAmount);
        wr32(kMallocFailed, 1);
        wr32(kMallocFailAmount, amount + 64u);
        charge(7);
    }
    charge(2);
    if (!matrix) return done(8);
    charge(3);
    if (guest::rd<std::int8_t>(si + static_cast<std::uint32_t>(level) + 0x20)) {  // a facade: turned to face the camera
        ps2::ld128((inst + 0x10) & ~15u, v.vf[1]);
        ps2::st128(frame & ~15u, v.vf[1]);
        charge(6);
        set_gpr(c, 4, matrix);
        set_gpr(c, 5, frame);
        set_gpr(c, 6, info + kInfoPosition);
        guest_call(c, kCreateFacadeMatrix, game::ScenerySectionHeader_DrawAScenery_at_2B8);
        set_gpr(c, 29, frame);
        charge(2);
    } else {  // the instance's rotation, 1.14 fixed point
        for (std::uint32_t row = 0; row < 3; ++row) {
            const std::uint32_t r = inst + 0x1C + 6u * row, m = matrix + 16u * row;
            std::uint32_t x = fp::cvt_s_w(static_cast<std::uint32_t>(rd16s(r))), y = fp::cvt_s_w(static_cast<std::uint32_t>(rd16s(r + 2)));
            std::uint32_t z = fp::cvt_s_w(static_cast<std::uint32_t>(rd16s(r + 4)));
            wr32(m + 12, 0);
            x = fp::ee::mul(c.fcr31, x, 0x38800000u);
            y = fp::ee::mul(c.fcr31, y, 0x38800000u);
            z = fp::ee::mul(c.fcr31, z, 0x38800000u);
            wr32(m, x), wr32(m + 4, y), wr32(m + 8, z);
        }
        charge(58);
    }
    ps2::ld128((inst + 0x10) & ~15u, v.vf[1]);
    ps2::st128((matrix + 48) & ~15u, v.vf[1]);
    wr32(matrix + 60, 0x3F800000u);
    charge(11);
    if (static_cast<std::uint32_t>(rd16s(inst + 0x0E)) & rd32(info + kInfoExclude) & 0x100u) {  // lifted 2 units
        wr32(matrix + 56, fp::ee::add(c.fcr31, rd32(matrix + 56), 0x40000000u));
        charge(7);
    }
    const std::uint32_t cur = rd32(info + kInfoCurrent);
    charge(4);
    if (!(cur < rd32(info + kInfoTop))) return done(8);
    wr32(info + kInfoCurrent, cur + 8);
    wr32(cur + 4, matrix);
    wr32(cur, model + vis);
    charge(4);
    done(8);
}

// ScenerySectionHeader::TreeCull(this, info) at 0x0014FFC8: the tree from its root, depth first with an explicit stack
// (children's nodes pushed in order, so taken last first), a node's box tested only while its parent was partly in view
void tree_cull(ps2::Cpu &c, std::uint32_t self, std::uint32_t info) {
    const std::uint32_t sp = c.r[29].w[0], frame = sp - 512;
    set_gpr(c, 29, frame);
    auto charge = [&](int n) { c.budget -= n; };
    thread_local std::vector<std::pair<std::uint32_t, std::uint32_t>> stack;  // node, visibility
    stack.clear();
    stack.emplace_back(rd32(self + 0x24), 1u);
    charge(20 + 2);
    while (true) {
        charge(5);
        const auto [node, parent_vis] = stack.back();
        stack.pop_back();
        std::uint32_t vis = parent_vis;
        if (vis == 1) {
            charge(34);
            for (int k = 0; k < 3; ++k) {
                wr32(frame + 320u + 4u * k, fp::cvt_s_w(static_cast<std::uint32_t>(rd16s(node + 2u * k))));
                wr32(frame + 336u + 4u * k, fp::cvt_s_w(static_cast<std::uint32_t>(rd16s(node + 6u + 2u * k))));
            }
            set_gpr(c, 4, frame + 320);
            set_gpr(c, 5, frame + 336);
            set_gpr(c, 6, info + kInfoClip);
            guest_call(c, kClassifyAabb, game::ScenerySectionHeader_TreeCull_at_F4);
            set_gpr(c, 29, frame);
            vis = c.r[2].w[0] & 0xFFu;
            charge(1);
        }
        charge(2);
        if (vis != 0) {
            charge(3);
            const std::int32_t children = rd16s(node + 0x0C);
            if (children > 0) {
                charge(3);
                for (std::int32_t i = 0; i < children; ++i) {
                    charge(4);
                    const std::int32_t code = rd16s(node + 0x0E + 2u * static_cast<std::uint32_t>(i));
                    if (code >= 0) {
                        charge(3);
                        draw_a_scenery(c, self, code, info, vis, frame);
                        charge(2);
                    } else {
                        charge(11);
                        const std::int32_t index = static_cast<std::int16_t>(-code);
                        stack.emplace_back(rd32(self + 0x24) + static_cast<std::uint32_t>(index * 24), vis);
                    }
                    charge(4);
                }
            }
        }
        charge(2);
        if (stack.empty()) break;
    }
    charge(12);
    set_gpr(c, 29, sp);
}

// GrandSceneryCullInfo::StuffScenery(this, view) at 0x00150B08: the draw list of the view's cull info into eModel::Render
// (lit ones with a light context in frame memory, set up by elSetupLightContext). With `calls` (the check) nothing is
// called or allocated: the walk is only listed.
struct Call {
    std::uint32_t model, matrix, flags;
    int light;  // 0 none, 1 the view's world light context, 2 a light context of its own
};

void stuff_scenery(ps2::Cpu &c, std::uint32_t self, std::uint32_t view, std::vector<Call> *calls) {
    auto charge = [&](int n) { if (!calls) c.budget -= n; };
    charge(16);
    const std::int32_t n = static_cast<std::int32_t>(rd32(self + kGrandNumCullInfos));
    const std::uint32_t camera = rd32(view + 0x38);
    if (n <= 0) return charge(12);
    charge(2);
    std::uint32_t info = self;
    for (std::int32_t i = 0;; info += kInfoSize) {
        charge(3);
        if (rd32(info + kInfoView) == view) break;
        ++i;
        charge(3);
        if (i >= n) return charge(12);
    }
    std::uint32_t item = rd32(info + kInfoFirst);
    charge(5);
    if (!(item < rd32(info + kInfoCurrent))) return charge(12);
    charge(4);
    while (true) {
        charge(7);
        const std::uint32_t tagged = rd32(item), model = tagged & ~3u, flags = (tagged & 3u) == 2u ? 4u : 0u;
        const std::uint32_t matrix = rd32(item + 4);
        if (!matrix) {
            charge(6);
            if (calls) {
                calls->push_back(Call{model, kIdentityMatrix, flags, 1});
            } else {
                set_gpr(c, 4, model);
                set_gpr(c, 5, kIdentityMatrix);
                set_gpr(c, 6, rd32(view + 0x70));  // WorldLightContext
                set_gpr(c, 7, flags);
                guest_call(c, kModelRender, game::GrandSceneryCullInfo_StuffScenery_at_AC);
            }
            charge(2);
        } else {
            charge(2);
            set_gpr(c, 4, model);
            guest_call(c, kModelIsLit, game::GrandSceneryCullInfo_StuffScenery_at_BC);
            const bool lit = c.r[2].w[0] != 0;
            charge(2);
            if (!lit) {
                charge(5);
                if (calls) {
                    calls->push_back(Call{model, matrix, flags, 0});
                } else {
                    set_gpr(c, 4, model);
                    set_gpr(c, 5, matrix);
                    set_gpr(c, 6, 0);
                    set_gpr(c, 7, flags);
                    guest_call(c, kModelRender, game::GrandSceneryCullInfo_StuffScenery_at_144);
                }
                charge(1);
            } else if (calls) {
                calls->push_back(Call{model, matrix, flags, 2});
            } else {
                const std::uint32_t pos = rd32(kBufferPos);
                charge(5);
                std::uint32_t light = 0;
                if (pos + 288u < rd32(kBufferEnd)) {
                    wr32(kBufferPos, pos + 288u);
                    light = pos;
                    charge(1);
                } else {
                    const std::uint32_t amount = rd32(kMallocFailAmount);
                    wr32(kMallocFailed, 1);
                    wr32(kMallocFailAmount, amount + 288u);
                    charge(7);
                }
                charge(2);
                if (!light) {
                    charge(1);
                } else {
                    charge(5);
                    set_gpr(c, 4, light);
                    set_gpr(c, 5, rd32(item + 4));
                    set_gpr(c, 6, kHackManMatrix);
                    set_gpr(c, 7, camera + 0x40);  // CurrentKey.Position
                    set_gpr(c, 8, view);
                    guest_call(c, kSetupLightContext, game::GrandSceneryCullInfo_StuffScenery_at_114);
                    charge(5);
                    set_gpr(c, 4, model);
                    set_gpr(c, 5, rd32(item + 4));
                    set_gpr(c, 6, light);
                    set_gpr(c, 7, flags);
                    guest_call(c, kModelRender, game::GrandSceneryCullInfo_StuffScenery_at_128);
                    charge(2);
                }
            }
        }
        item += 8;
        charge(4);
        if (!(item < rd32(info + kInfoCurrent))) break;
    }
    charge(2 + 11);
}

// ---- the check (NFS_NATIVE_SCENERY=check) ----

struct Check {
    // TreeCull: the native result waiting for the game's own run to compare with
    bool tree_pending = false;
    std::uint32_t tree_info = 0, tree_start = 0, tree_section = 0;
    std::vector<std::uint32_t> tree_words;  // per entry: tagged model, matrix address, then the matrix's 16 words (if any)
    std::uint32_t tree_count = 0;
    // StuffScenery: the native walk's calls, and the game's eModel::Render calls from StuffScenery
    bool stuff_pending = false;
    std::vector<Call> stuff_native, stuff_game;
    // totals
    unsigned long trees = 0, tree_bad = 0, stuffs = 0, stuff_bad = 0, printed = 0;
    std::uint64_t last_summary = 0;
};
Check g_check;

void report(const char *fmt, std::uint64_t a = 0, std::uint64_t b = 0, std::uint64_t d = 0, std::uint64_t e = 0) {
    if (g_check.printed >= 20) return;
    ++g_check.printed;
    std::fprintf(stderr, "[scenery-check] frame %llu: ", static_cast<unsigned long long>(ps2::frame_count()));
    std::fprintf(stderr, fmt, static_cast<unsigned long long>(a), static_cast<unsigned long long>(b), static_cast<unsigned long long>(d),
                 static_cast<unsigned long long>(e));
    std::fputc('\n', stderr);
}

bool g_cull_check_game_running();
void verify_culling();
std::string cull_check_summary();

void verify_pending() {
    verify_culling();
    Check &k = g_check;
    if (k.tree_pending) {
        k.tree_pending = false;
        ++k.trees;
        const std::uint32_t end = rd32(k.tree_info + kInfoCurrent);
        bool bad = false;
        if (end != k.tree_start + 8u * k.tree_count) {
            report("TreeCull section %08llX: the game made %llu draw entries, native %llu", k.tree_section, (end - k.tree_start) / 8u, k.tree_count);
            bad = true;
        } else {  // the matrices' addresses show whether frame memory went the same way
            std::size_t w = 0;
            for (std::uint32_t e = 0; e < k.tree_count && !bad; ++e) {
                const std::uint32_t at = k.tree_start + 8u * e, model = k.tree_words[w++], matrix = k.tree_words[w++];
                if (rd32(at) != model || rd32(at + 4) != matrix) {
                    report("TreeCull entry %llu: game %08llX / %08llX, native %08llX", e, rd32(at), rd32(at + 4), model);
                    bad = true;
                    break;
                }
                if (matrix)
                    for (std::uint32_t q = 0; q < 16; ++q, ++w)
                        if (rd32(matrix + 4 * q) != k.tree_words[w]) {
                            report("TreeCull entry %llu matrix word %llu: game %08llX, native %08llX", e, q, rd32(matrix + 4 * q), k.tree_words[w]);
                            bad = true;
                            break;
                        }
            }
        }
        if (bad) ++k.tree_bad;
    }
    if (k.stuff_pending) {
        k.stuff_pending = false;
        ++k.stuffs;
        bool bad = k.stuff_native.size() != k.stuff_game.size();
        if (bad) report("StuffScenery: the game called eModel::Render %llu times, native walk %llu", k.stuff_game.size(), k.stuff_native.size());
        for (std::size_t i = 0; !bad && i < k.stuff_native.size(); ++i) {
            const Call &a = k.stuff_game[i], &b = k.stuff_native[i];
            if (a.model != b.model || a.matrix != b.matrix || a.flags != b.flags || a.light != b.light) {
                report("StuffScenery call %llu: game model %08llX matrix %08llX, native model %08llX", i, a.model, a.matrix, b.model);
                bad = true;
            }
        }
        if (bad) ++k.stuff_bad;
        k.stuff_native.clear();
        k.stuff_game.clear();
    }
    const std::uint64_t frame = ps2::frame_count();
    if (frame >= k.last_summary + 600) {
        k.last_summary = frame;
        std::fprintf(stderr,
                     "[scenery-check] frame %llu: TreeCull %lu compared, %lu differ; StuffScenery %lu compared, %lu differ; guest calls unwound %lu, "
                     "unwinds held off %llu, registers left changed %lu%s\n",
                     static_cast<unsigned long long>(frame), k.trees, k.tree_bad, k.stuffs, k.stuff_bad, g_unwound,
                     static_cast<unsigned long long>(ps2::unwinds_held()), g_left_behind, cull_check_summary().c_str());
    }
}

bool tree_cull_hook(ps2::Cpu &c) {
    const Mode m = mode();
    if (m == Mode::off || g_cull_check_game_running()) return false;
    const std::uint32_t self = c.r[4].w[0], info = c.r[5].w[0], ra = c.r[31].w[0];
    const ps2::NoUnwind hold;
    const Preserved entry(c);
    if (m == Mode::native) {
        tree_cull(c, self, info);
        set_gpr(c, 31, ra);
        check_preserved(entry, c, "TreeCull");
        return true;
    }
    verify_pending();
    // native first, its result kept, the game's state put back; then the game's own TreeCull runs
    Check &k = g_check;
    const std::uint32_t start = rd32(info + kInfoCurrent), pos = rd32(kBufferPos), failed = rd32(kMallocFailed), amount = rd32(kMallocFailAmount);
    const ps2::Cpu saved = c;
    tree_cull(c, self, info);
    set_gpr(c, 31, ra);
    check_preserved(entry, c, "TreeCull");
    const std::uint32_t end = rd32(info + kInfoCurrent);
    k.tree_words.clear();
    for (std::uint32_t at = start; at < end; at += 8) {
        const std::uint32_t matrix = rd32(at + 4);
        k.tree_words.push_back(rd32(at));
        k.tree_words.push_back(matrix);
        if (matrix)
            for (std::uint32_t q = 0; q < 16; ++q) k.tree_words.push_back(rd32(matrix + 4 * q));
    }
    k.tree_pending = true, k.tree_info = info, k.tree_start = start, k.tree_section = self;
    k.tree_count = (end - start) / 8u;
    wr32(info + kInfoCurrent, start), wr32(kBufferPos, pos), wr32(kMallocFailed, failed), wr32(kMallocFailAmount, amount);
    // the registers as the game's TreeCull finds them; the budget as it is now (emulated time only goes forward: events
    // may have fired during the native run's guest calls), so the check is a diagnosis, not a gameplay-exact run
    const std::int32_t budget = c.budget;
    c = saved;
    c.budget = budget;
    return false;
}

bool stuff_scenery_hook(ps2::Cpu &c) {
    if (coupling_skip("scenery")) return true;  // H124 experiment (coupling_probe.hpp)
    native::scenery_call_begin();  // (H132) the model hook's per-call cache
    native::track_editor::add_scenery(c.r[4].w[0], c.r[5].w[0]);  // the track editor's placed barriers (Modern mode, in a race)
    const Mode m = mode();
    // the track editor's collision view: hung on an ePoly::Render3D of its own drawn after this view's scenery (before it,
    // the scenery drawn after it covered it), so the game's StuffScenery runs here first
    static bool reentry = false;
    const bool weather = native::weather::on() || native::backfire::showing();  // (H142) the view's snow / rain hung after its scenery too, whatever else it draws
    if (m == Mode::off && !reentry && (weather || native::track_editor::overlay_wanted())) {
        const std::uint32_t weather_view = c.r[5].w[0];
        const ps2::Reg128 ra = c.r[31];
        {
            const ps2::NoUnwind hold;
            reentry = true;
            ps2::call(c, kStuffScenery, 32);
            reentry = false;
        }
        c.r[31] = ra;
        if (native::track_editor::overlay_wanted()) native::track_editor::draw_overlay_anchor(c);
        if (weather) native::weather_anchor(c, weather_view);
        return true;
    }
    if (m == Mode::off) return false;
    const std::uint32_t self = c.r[4].w[0], view = c.r[5].w[0], ra = c.r[31].w[0], sp = c.r[29].w[0];
    if (m == Mode::native) {
        const ps2::NoUnwind hold;
        const Preserved entry(c);
        set_gpr(c, 29, sp - 160);
        stuff_scenery(c, self, view, nullptr);
        set_gpr(c, 29, sp);
        set_gpr(c, 31, ra);
        check_preserved(entry, c, "StuffScenery");
        static std::uint64_t last = 0;  // NFS_NATIVE_SCENERY=1: the safety counters every 600 frames, when not all zero
        if (ps2::frame_count() >= last + 600 && (g_unwound || g_left_behind)) {
            last = ps2::frame_count();
            std::fprintf(stderr, "[scenery] frame %llu: guest calls unwound %lu, registers left changed %lu (unwinds held off %llu)\n",
                         static_cast<unsigned long long>(last), g_unwound, g_left_behind, static_cast<unsigned long long>(ps2::unwinds_held()));
        }
        return true;
    }
    verify_pending();
    // the native walk listed (eModel::IsLit is the one guest call it makes), then the game's own StuffScenery runs and
    // its eModel::Render calls are noted (scenery_note_model_render)
    const ps2::Cpu saved = c;
    {
        const ps2::NoUnwind hold;
        stuff_scenery(c, self, view, &g_check.stuff_native);
    }
    const std::int32_t budget = c.budget;
    c = saved;
    c.budget = budget;
    g_check.stuff_pending = true;
    return false;
}


// ---- H14: the culling walks of all views at once, on worker threads, committed in the original order ----
//
// NFS_SCENERY_THREADS=<n> (n > 0) replaces GrandSceneryCullInfo::DoCulling (0x001509E8):
//   A. game thread: what DoCulling does first (each cull info's camera position, direction and H);
//   B. game thread, in order: each info's CullView up to its section list (the draw-distance CullView hook, the game's
//      WhatSectionsShouldWeDraw: FindVisibleZone reorders its list, CurrentZoneNumber; neither is read by the walks);
//   C. workers (n threads and the game thread): every (info, section) tree walk, pure: game data only read (the game
//      thread waits), ClassifyAABB without the CPU (classify_aabb_pure), PS2 float operations on private registers;
//      each walk gives its records (what DrawAScenery hands on: entries, matrices to build) and its cycles;
//   D. game thread, in order: the commit: each info's draw-list pointers as DoCulling sets them, each section's
//      records: frame-memory matrices at the addresses the serial walk allocates, facades through the game's
//      CreateFacadeMatrix, draw entries up to the table's top, the frame-malloc fail state, and the cycle budget of
//      every instruction the game's DoCulling / CullView / TreeCull / DrawAScenery path would have run.
// The draw lists, matrices and frame memory are bit-identical to H13's (and the game's); the cycles charged are the same
// in total (the check compares). VU0 / FCR31 leftovers of the walks are not reproduced (H8: they do not reach gameplay).
// NFS_SCENERY_TIMING=1: every 600 frames, ms per frame of DoCulling, of the walks (wall and summed over threads) and of
// the commit.

constexpr std::uint32_t kDoCulling = game::GrandSceneryCullInfo_DoCulling, kCullView = game::GrandSceneryCullInfo_CullView, kWhatSections = game::GrandSceneryCullInfo_WhatSectionsShouldWeDraw;
constexpr std::uint32_t kResultsFrozen = game::GrandSceneryCullInfo_bResultsFrozen;                          // GrandSceneryCullInfo::bResultsFrozen
constexpr std::uint32_t kDrawInfoTable = game::GrandSceneryCullInfo_SceneryDrawInfoTable, kSectionTable = game::ScenerySectionHeaderTable;  // SceneryDrawInfoTable, its top
constexpr std::uint32_t kGrandFirst = 0x824, kGrandCurrent = 0x828, kGrandTop = 0x82C;

int scenery_threads() {
    static const int n = [] {
#if !(defined(__AVX2__) || defined(__aarch64__))
        // (H168, 2026-12-28, GitHub issues 1 / 16: "the map doesn't render" on a PC without AVX2) the walkers' pure_draw needs ps2::fp4
        // and is empty without it: they visited every piece and recorded none, so no scenery was drawn. Without fp4 the game's own
        // DoCulling does it (as mode() above already says).
        return 0;
#endif
        const char *v = std::getenv("NFS_SCENERY_THREADS");
        // (H132, the master 2026-12-10) 3 walkers by default when the list draws the pictures (NFS_NATIVE_LIST=1 / all); else 0
        const char *list = std::getenv("NFS_NATIVE_LIST");
        // (2026-12-13: unset, the list draws in Modern mode - render_list.cpp mode())
        const bool with_list = !list || !*list ? native::modern_mode::on() : *list != '0' && std::strcmp(list, "check") != 0;
        const int t = v ? std::atoi(v) : with_list ? 3 : 0;
        return t < 0 ? 0 : t > 32 ? 32 : t;
    }();
    return n;
}

struct Record {
    std::uint8_t kind = 0;  // 0 an entry without matrix (ExcludeFlags 0x200), 1 a matrix (rows 0-2 below), 2 a facade
    bool lift = false;      // ExcludeFlags & 0x100 on both: z + 2
    std::uint32_t tagged = 0, inst = 0;
    std::uint32_t rows[12] = {};
};
struct Walk {
    std::uint32_t info = 0, section = 0;
    std::vector<Record> records;
    std::int64_t cycles = 0;
    double seconds = 0;
};

// DrawAScenery up to the point where frame memory and the draw list come in (those are the commit's)
void pure_draw(std::uint32_t self, std::int32_t number, std::uint32_t info, std::uint32_t vis, const ps2::Reg128 *clip, Walk &w) {
#if defined(__AVX2__) || defined(__aarch64__)
    namespace fp4 = ps2::fp4;
    auto charge = [&](int n) { w.cycles += n; };
    std::uint32_t fcr = 0;
    charge(16);
    const std::uint32_t inst = rd32(self + 0x1C) + static_cast<std::uint32_t>(number * 48);
    if (vis == 1) {
        ps2::Reg128 mn{}, mx{};
        for (int k = 0; k < 3; ++k) {
            mn.w[k] = fp::cvt_s_w(static_cast<std::uint32_t>(rd16s(inst + 2u * k)));
            mx.w[k] = fp::cvt_s_w(static_cast<std::uint32_t>(rd16s(inst + 6u + 2u * k)));
        }
        int cycles = 0;
        vis = classify_aabb_pure(mn, mx, clip, cycles);
        charge(34 + cycles + 3);
        if (vis == 0) return charge(7);
    }
    charge(10);
    const std::uint32_t si = rd32(self + 0x14) + static_cast<std::uint32_t>(rd16s(inst + 0x0C) * 40);
    if (static_cast<std::uint32_t>(rd16s(inst + 0x0E)) & rd32(info + kInfoExclude) & 0xFFu) return charge(8);
    ps2::Reg128 cam, at, dir;
    ps2::ld128((info + kInfoPosition) & ~15u, cam);
    ps2::ld128((inst + 0x10) & ~15u, at);
    ps2::ld128((info + kInfoDirection) & ~15u, dir);
    alignas(16) std::uint32_t d[4], t[4];
    const __m128i dv = fp4::vsub(fp4::load(at.w), fp4::load(cam.w));
    fp4::store(d, dv);
    const std::uint32_t f2 = fp::ee::add(fcr, rd32(si + 0x24), 0x40800000u);
    // VU0 dot products as vmul.xyz / vaddy.x / vaddz.x: lane x of each step
    auto dot = [&](const __m128i a, const __m128i b) {
        fp4::store(t, fp4::vmul(a, b));
        alignas(16) std::uint32_t s[4];
        fp4::store(s, fp4::vadd(fp4::load(t), fp4::splat(t[1])));
        fp4::store(s, fp4::vadd(fp4::splat(s[0]), fp4::splat(t[2])));
        return s[0];
    };
    const std::uint32_t along = dot(dv, fp4::load(dir.w));
    const bool behind = fp::key(along) < fp::key(f2 ^ fp::kSign);
    charge(21);
    std::int32_t size = 0;
    if (!behind) {
        std::uint32_t f0 = fp::ee::sqrt(fcr, dot(dv, dv));
        const std::uint32_t f1 = fp::ee::sub(fcr, f0, f2);
        const bool far = fp::key(f2) < fp::key(f1);
        charge(12);
        f0 = rd32(info + kInfoH);
        if (far) {
            f0 = fp::ee::mul(fcr, f2, f0);
            f0 = fp::ee::div(fcr, f0, f1);
            charge(2);
        }
        size = static_cast<std::int32_t>(fp::cvt_w_s(f0));
        charge(4);
    }
    charge(3);
    if (size < 2) return charge(7);
    std::uint32_t model = 0;
    std::int32_t level = -1, i = 0;
    charge(6);
    bool scan = true;
    if (size >= rd16s(si + 0x0C)) {
        charge(3);
        i = 1;
        if (const std::uint32_t m = rd32(si + 0x14)) {
            charge(3);
            model = m, level = 0, scan = false;
        }
    } else {
        charge(1);
        i = 1;
    }
    while (scan) {
        charge(3);
        if (i >= 3) break;
        charge(5);
        if (size < rd16s(si + 0x0C + 2u * static_cast<std::uint32_t>(i))) {
            ++i;
            continue;
        }
        charge(5);
        const std::uint32_t m = rd32(si + 0x14 + 4u * static_cast<std::uint32_t>(i));
        if (!m) {
            ++i;
            continue;
        }
        model = m, level = i;
        charge(2);
        break;
    }
    charge(2);
    if (!model) return charge(7);
    charge(4);
    Record r;
    r.tagged = model + vis;
    r.inst = inst;
    if (rd16s(inst + 0x0E) & 0x200) {
        r.kind = 0;
    } else if (guest::rd<std::int8_t>(si + static_cast<std::uint32_t>(level) + 0x20)) {
        r.kind = 2;
    } else {
        r.kind = 1;
        for (std::uint32_t row = 0; row < 3; ++row) {
            const std::uint32_t src = inst + 0x1C + 6u * row;
            for (std::uint32_t k = 0; k < 3; ++k)
                r.rows[4 * row + k] = fp::ee::mul(fcr, fp::cvt_s_w(static_cast<std::uint32_t>(rd16s(src + 2 * k))), 0x38800000u);
            r.rows[4 * row + 3] = 0;
        }
    }
    r.lift = (static_cast<std::uint32_t>(rd16s(inst + 0x0E)) & rd32(info + kInfoExclude) & 0x100u) != 0;
    w.records.push_back(r);
#else
    (void)self, (void)number, (void)info, (void)vis, (void)clip, (void)w;  // (never called: scenery_threads() is 0 without fp4)
#endif
}

// TreeCull, pure (the walk's own cycles; DrawAScenery's records and cycles into `w`)
void pure_walk(Walk &w) {
    auto charge = [&](int n) { w.cycles += n; };
    ps2::Reg128 clip[4];
    for (int k = 0; k < 4; ++k) ps2::ld128((w.info + kInfoClip + 16u * k) & ~15u, clip[k]);
    thread_local std::vector<std::pair<std::uint32_t, std::uint32_t>> stack;
    stack.clear();
    stack.emplace_back(rd32(w.section + 0x24), 1u);
    charge(20 + 2);
    while (true) {
        charge(5);
        const auto [node, parent_vis] = stack.back();
        stack.pop_back();
        std::uint32_t vis = parent_vis;
        if (vis == 1) {
            ps2::Reg128 mn{}, mx{};
            for (int k = 0; k < 3; ++k) {
                mn.w[k] = fp::cvt_s_w(static_cast<std::uint32_t>(rd16s(node + 2u * k)));
                mx.w[k] = fp::cvt_s_w(static_cast<std::uint32_t>(rd16s(node + 6u + 2u * k)));
            }
            int cycles = 0;
            vis = classify_aabb_pure(mn, mx, clip, cycles) & 0xFFu;
            charge(34 + cycles + 1);
        }
        charge(2);
        if (vis != 0) {
            charge(3);
            const std::int32_t children = rd16s(node + 0x0C);
            if (children > 0) {
                charge(3);
                for (std::int32_t i = 0; i < children; ++i) {
                    charge(4);
                    const std::int32_t code = rd16s(node + 0x0E + 2u * static_cast<std::uint32_t>(i));
                    if (code >= 0) {
                        charge(3);
                        pure_draw(w.section, code, w.info, vis, clip, w);
                        charge(2);
                    } else {
                        charge(11);
                        stack.emplace_back(rd32(w.section + 0x24) + static_cast<std::uint32_t>(static_cast<std::int16_t>(-code) * 24), vis);
                    }
                    charge(4);
                }
            }
        }
        charge(2);
        if (stack.empty()) break;
    }
    charge(12);
}

// The commit of one walk's records (DrawAScenery from the frame-memory allocation on). `frame`: DrawAScenery's SP.
void commit_walk(ps2::Cpu &c, const Walk &w, std::uint32_t frame) {
    auto charge = [&](int n) { c.budget -= n; };
    const std::uint32_t info = w.info;
    charge(static_cast<int>(w.cycles));
    for (const Record &r : w.records) {
        if (r.kind == 0) {
            charge(5);
            const std::uint32_t cur = rd32(info + kInfoCurrent);
            if (cur < rd32(info + kInfoTop)) {
                charge(5);
                wr32(info + kInfoCurrent, cur + 8);
                wr32(cur, r.tagged);
                wr32(cur + 4, 0);
            }
            charge(7);
            continue;
        }
        const std::uint32_t pos = rd32(kBufferPos);
        charge(5);
        std::uint32_t matrix = 0;
        if (pos + 64u < rd32(kBufferEnd)) {
            wr32(kBufferPos, pos + 64u);
            matrix = pos;
            charge(1);
        } else {
            const std::uint32_t amount = rd32(kMallocFailAmount);
            wr32(kMallocFailed, 1);
            wr32(kMallocFailAmount, amount + 64u);
            charge(7);
        }
        charge(2);
        if (!matrix) {
            charge(8);
            continue;
        }
        charge(3);
        ps2::Reg128 v;
        if (r.kind == 2) {
            ps2::ld128((r.inst + 0x10) & ~15u, v);
            ps2::st128(frame & ~15u, v);
            c.vu0.vf[1] = v;
            charge(6);
            set_gpr(c, 29, frame);
            set_gpr(c, 4, matrix);
            set_gpr(c, 5, frame);
            set_gpr(c, 6, info + kInfoPosition);
            guest_call(c, kCreateFacadeMatrix, game::ScenerySectionHeader_DrawAScenery_at_2B8);
            charge(2);
        } else {
            for (std::uint32_t k = 0; k < 12; ++k) wr32(matrix + 4 * k, r.rows[k]);
            charge(58);
        }
        ps2::ld128((r.inst + 0x10) & ~15u, v);
        c.vu0.vf[1] = v;
        ps2::st128((matrix + 48) & ~15u, v);
        wr32(matrix + 60, 0x3F800000u);
        charge(11);
        if (r.lift) {
            wr32(matrix + 56, fp::ee::add(c.fcr31, rd32(matrix + 56), 0x40000000u));
            charge(7);
        }
        const std::uint32_t cur = rd32(info + kInfoCurrent);
        charge(4);
        if (cur < rd32(info + kInfoTop)) {
            wr32(info + kInfoCurrent, cur + 8);
            wr32(cur + 4, matrix);
            wr32(cur, r.tagged);
            charge(4);
        }
        charge(8);
    }
}

// The walkers: n threads plus the game thread take walks from a frame's job; the game thread waits for all of it. A
// worker takes the job under the lock (a shared_ptr): one that wakes late finds it used up and touches nothing else.
struct Pool {
    struct Job {
        std::vector<Walk> *walks = nullptr;
        std::size_t total = 0;
        std::atomic<std::size_t> next{0}, done{0};
    };
    std::mutex mutex;
    std::condition_variable wake, finished;
    std::shared_ptr<Job> job;
    std::uint64_t generation = 0;

    void work(Job &j) {
        for (std::size_t i; (i = j.next.fetch_add(1)) < j.total;) {
            Walk &w = (*j.walks)[i];
            const auto t0 = std::chrono::steady_clock::now();
            pure_walk(w);
            w.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (j.done.fetch_add(1) + 1 == j.total) {
                std::lock_guard lock(mutex);
                finished.notify_all();
            }
        }
    }
    void start(int n) {
        for (int k = 0; k < n; ++k)
            std::thread([this] {
                std::uint64_t seen = 0;
                for (;;) {
                    std::shared_ptr<Job> mine;
                    {
                        std::unique_lock lock(mutex);
                        wake.wait(lock, [&] { return generation != seen; });
                        seen = generation;
                        mine = job;
                    }
                    if (mine) work(*mine);
                }
            }).detach();
    }
    void run(std::vector<Walk> &w) {
        if (w.empty()) return;
        auto j = std::make_shared<Job>();
        j->walks = &w, j->total = w.size();
        // (H132) a few walks (the front end, the env faces' small views): by the game thread alone - waking the walkers every
        // frame for nothing disturbed the render thread (the car select's 1 % low 5.4 -> 7.6-8.2 ms)
        if (w.size() < 6) {
            work(*j);
            return;
        }
        {
            std::lock_guard lock(mutex);
            job = j;
            ++generation;
        }
        wake.notify_all();
        work(*j);
        std::unique_lock lock(mutex);
        finished.wait(lock, [&] { return j->done.load() == j->total; });
        job.reset();
    }
};
Pool &pool() {
    static Pool &p = *[] {
        Pool *p = new Pool;  // never destroyed: its threads wait for the next frame until the program ends
        p->start(scenery_threads());
        return p;
    }();
    return p;
}

struct CullTiming {
    std::uint64_t frames = 0, last = 0;
    double total = 0, walls = 0, summed = 0, commit = 0;
};
CullTiming g_cull_timing;

// GrandSceneryCullInfo::DoCulling(this), native: `parallel` the walks on the pool and committed in order; else each
// section walked by H13's tree_cull where CullView calls it (the serial reference for the check)
void do_culling(ps2::Cpu &c, std::uint32_t grand, bool parallel) {
    const auto t0 = std::chrono::steady_clock::now();
    auto charge = [&](int n) { c.budget -= n; };
    const std::uint32_t sp = c.r[29].w[0], frame = sp - 64, cull_frame = frame - 336, tree_frame = cull_frame - 512, draw_frame = tree_frame - 128;
    set_gpr(c, 29, frame);
    charge(8);
    if (rd32(kResultsFrozen)) {
        charge(1 + 5);
        set_gpr(c, 29, sp);
        return;
    }
    const std::int32_t n = static_cast<std::int32_t>(rd32(grand + kGrandNumCullInfos));
    wr32(grand + kGrandFirst, kDrawInfoTable);
    wr32(grand + kGrandCurrent, kDrawInfoTable);
    wr32(grand + kGrandTop, kSectionTable);
    charge(10);
    // A: the camera of each info
    for (std::int32_t i = 0; i < n; ++i) {
        const std::uint32_t info = grand + kInfoSize * static_cast<std::uint32_t>(i);
        const std::uint32_t camera = rd32(rd32(info + kInfoView) + 0x38);
        ps2::ld128((camera + 0x40) & ~15u, c.vu0.vf[1]);
        ps2::st128((info + kInfoPosition) & ~15u, c.vu0.vf[1]);
        ps2::ld128((rd32(rd32(info + kInfoView) + 0x38) + 0x50) & ~15u, c.vu0.vf[1]);
        ps2::st128((info + kInfoDirection) & ~15u, c.vu0.vf[1]);
        wr32(info + kInfoH, rd32(rd32(info + kInfoView) + 0x08));
        charge(16);
    }
    charge(2);
    if (n > 0) {
        charge(2);
        // B: each info's sections (CullView up to its list)
        std::vector<std::vector<std::int16_t>> lists(static_cast<std::size_t>(n));
        for (std::int32_t i = 0; i < n; ++i) {
            const std::uint32_t info = grand + kInfoSize * static_cast<std::uint32_t>(i);
            set_gpr(c, 4, grand);
            set_gpr(c, 5, info);
            ps2::native_hook(c, kCullView);  // NFS_DRAW_DISTANCE's CullView hook (it lets CullView run: here, the rest below)
            set_gpr(c, 29, cull_frame);
            set_gpr(c, 4, grand);
            set_gpr(c, 5, cull_frame);
            set_gpr(c, 6, 128);
            set_gpr(c, 7, info);
            guest_call(c, kWhatSections, game::GrandSceneryCullInfo_CullView_at_2C);
            const std::int32_t count = static_cast<std::int32_t>(c.r[2].w[0]);
            for (std::int32_t k = 0; k < count; ++k) lists[static_cast<std::size_t>(i)].push_back(guest::rd<std::int16_t>(cull_frame + 2u * k));
            set_gpr(c, 29, frame);
        }
        // C: the walks
        std::vector<Walk> walks;
        if (parallel) {
            for (std::int32_t i = 0; i < n; ++i)
                for (const std::int16_t code : lists[static_cast<std::size_t>(i)]) {
                    if (code < 0) continue;
                    const std::uint32_t header = rd32(kSectionTable + 4u * static_cast<std::uint32_t>(code));
                    if (!header || !rd32(header + 0x24)) continue;
                    Walk w;
                    w.info = grand + kInfoSize * static_cast<std::uint32_t>(i), w.section = header;
                    walks.push_back(std::move(w));
                }
            const auto w0 = std::chrono::steady_clock::now();
            pool().run(walks);
            g_cull_timing.walls += std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count();
            for (const Walk &w : walks) g_cull_timing.summed += w.seconds;
            // (H169, the self-check: DEV_TOOLKIT_PLAN.md 5) once, over the first 300 frames with something to walk: do the walkers record
            // anything? v0.1.4 without AVX2 recorded nothing (no world drawn, H168) and no line of the log said so.
            static int checked = 0;
            static std::size_t sections = 0, pieces = 0;
            if (checked < 300 && !walks.empty()) {
                sections += walks.size();
                for (const Walk &w : walks) pieces += w.records.size();
                if (++checked == 300) {
                    std::fprintf(stderr, "[self-check] scenery: %d walker threads, %.1f sections walked and %.1f pieces recorded a frame (frame %llu)\n", scenery_threads(),
                                 static_cast<double>(sections) / 300.0, static_cast<double>(pieces) / 300.0, static_cast<unsigned long long>(ps2::frame_count()));
                    if (!pieces) std::fprintf(stderr, "[self-check] ERROR scenery: the walkers recorded no piece in 300 frames - no world is drawn\n");
                }
            }
        }
        // D: the commit, in DoCulling / CullView order
        const auto d0 = std::chrono::steady_clock::now();
        std::size_t next_walk = 0;
        for (std::int32_t i = 0; i < n; ++i) {
            const std::uint32_t info = grand + kInfoSize * static_cast<std::uint32_t>(i);
            wr32(info + kInfoFirst, rd32(grand + kGrandCurrent));
            wr32(info + kInfoCurrent, rd32(grand + kGrandCurrent));
            wr32(info + kInfoTop, rd32(grand + kGrandTop));
            charge(10);
            // CullView: entry and the WhatSectionsShouldWeDraw call's own block (its cycles were charged in B)
            const std::vector<std::int16_t> &list = lists[static_cast<std::size_t>(i)];
            charge(11 + 3);
            if (!list.empty()) {
                charge(4);
                for (const std::int16_t code : list) {
                    charge(3);
                    if (code < 0) {
                        charge(1 + 2);
                        continue;
                    }
                    charge(4);
                    const std::uint32_t header = rd32(kSectionTable + 4u * static_cast<std::uint32_t>(code));
                    if (!header) {
                        charge(2);
                        continue;
                    }
                    charge(3);
                    if (!rd32(header + 0x24)) {
                        charge(2);
                        continue;
                    }
                    charge(2);
                    if (parallel) {
                        commit_walk(c, walks[next_walk++], draw_frame);
                    } else {
                        set_gpr(c, 29, cull_frame);
                        tree_cull(c, header, info);
                    }
                    set_gpr(c, 29, frame);
                    charge(1 + 2);
                }
            }
            charge(7);
            charge(6);
            wr32(grand + kGrandCurrent, rd32(info + kInfoCurrent));
        }
        g_cull_timing.commit += std::chrono::duration<double>(std::chrono::steady_clock::now() - d0).count();
        charge(2 + 2 + 7 * n + 1 + 1 + 5);
    } else {
        charge(2 + 5);
    }
    set_gpr(c, 29, sp);
    g_cull_timing.total += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    ++g_cull_timing.frames;
    static const bool timing = std::getenv("NFS_SCENERY_TIMING") != nullptr;
    if (timing && ps2::frame_count() >= g_cull_timing.last + 600 && g_cull_timing.frames) {
        const double k = 1000.0 / static_cast<double>(g_cull_timing.frames);
        std::fprintf(stderr, "[scenery] frame %llu, %d threads: DoCulling %.3f ms per frame; walks %.3f ms wall, %.3f ms summed over threads; commit %.3f ms\n",
                     static_cast<unsigned long long>(ps2::frame_count()), scenery_threads(), g_cull_timing.total * k, g_cull_timing.walls * k,
                     g_cull_timing.summed * k, g_cull_timing.commit * k);
        g_cull_timing = CullTiming{0, ps2::frame_count()};
    }
}

// The culling's results: per info its draw entries (tagged model, matrix address and its 16 words)
struct CullState {
    std::uint32_t grand[3];
    struct Info {
        std::uint32_t pointers[3];
        ps2::Reg128 position, direction;
        std::uint32_t h;
    };
    std::vector<Info> infos;
    std::uint32_t pos, failed, amount;
};
CullState save_cull_state(std::uint32_t grand) {
    CullState s;
    for (int k = 0; k < 3; ++k) s.grand[k] = rd32(grand + kGrandFirst + 4u * k);
    const std::int32_t n = static_cast<std::int32_t>(rd32(grand + kGrandNumCullInfos));
    for (std::int32_t i = 0; i < n; ++i) {
        const std::uint32_t info = grand + kInfoSize * static_cast<std::uint32_t>(i);
        CullState::Info x{};
        for (int k = 0; k < 3; ++k) x.pointers[k] = rd32(info + kInfoFirst + 4u * k);
        ps2::ld128(info + kInfoPosition, x.position);
        ps2::ld128(info + kInfoDirection, x.direction);
        x.h = rd32(info + kInfoH);
        s.infos.push_back(x);
    }
    s.pos = rd32(kBufferPos), s.failed = rd32(kMallocFailed), s.amount = rd32(kMallocFailAmount);
    return s;
}
void restore_cull_state(std::uint32_t grand, const CullState &s) {
    for (int k = 0; k < 3; ++k) wr32(grand + kGrandFirst + 4u * k, s.grand[k]);
    for (std::size_t i = 0; i < s.infos.size(); ++i) {
        const std::uint32_t info = grand + kInfoSize * static_cast<std::uint32_t>(i);
        for (int k = 0; k < 3; ++k) wr32(info + kInfoFirst + 4u * k, s.infos[i].pointers[k]);
        ps2::st128(info + kInfoPosition, s.infos[i].position);
        ps2::st128(info + kInfoDirection, s.infos[i].direction);
        wr32(info + kInfoH, s.infos[i].h);
    }
    wr32(kBufferPos, s.pos), wr32(kMallocFailed, s.failed), wr32(kMallocFailAmount, s.amount);
}
std::vector<std::uint32_t> cull_result(std::uint32_t grand) {
    std::vector<std::uint32_t> out;
    const std::int32_t n = static_cast<std::int32_t>(rd32(grand + kGrandNumCullInfos));
    for (std::int32_t i = 0; i < n; ++i) {
        const std::uint32_t info = grand + kInfoSize * static_cast<std::uint32_t>(i);
        const std::uint32_t first = rd32(info + kInfoFirst), end = rd32(info + kInfoCurrent);
        out.push_back(0xC0FFEE00u + static_cast<std::uint32_t>(i));
        out.push_back(first);
        out.push_back(end);
        for (std::uint32_t at = first; at < end && at - first < 8u * 8192u; at += 8) {
            const std::uint32_t matrix = rd32(at + 4);
            out.push_back(rd32(at));
            out.push_back(matrix);
            if (matrix)
                for (std::uint32_t q = 0; q < 16; ++q) out.push_back(rd32(matrix + 4 * q));
        }
    }
    out.push_back(rd32(kMallocFailed));
    return out;
}

// the H14 check: the parallel result, compared with the game's own at the next scenery call
struct CullCheck {
    bool pending = false, game_running = false;
    std::uint32_t grand = 0;
    std::vector<std::uint32_t> parallel;
    unsigned long compared = 0, differ = 0, cycles_differ = 0;
};
CullCheck g_cull_check;

std::size_t first_difference(const std::vector<std::uint32_t> &a, const std::vector<std::uint32_t> &b) {
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i)
        if (a[i] != b[i]) return i;
    return a.size() == b.size() ? SIZE_MAX : n;
}

void verify_culling() {
    CullCheck &k = g_cull_check;
    if (!k.pending) return;
    k.pending = false, k.game_running = false;
    ++k.compared;
    const std::vector<std::uint32_t> game = cull_result(k.grand);
    if (const std::size_t at = first_difference(game, k.parallel); at != SIZE_MAX) {
        ++k.differ;
        report("DoCulling: the parallel walks and the game's own part at word %llu of the draw lists (%llu / %llu words)", at, k.parallel.size(), game.size());
    }
}

bool g_cull_check_game_running() { return g_cull_check.game_running; }
std::string cull_check_summary() {
    if (scenery_threads() <= 0) return "";
    char text[160];
    std::snprintf(text, sizeof text, "; DoCulling (parallel, %d threads) %lu compared, %lu differ, cycles differ %lu", scenery_threads(),
                  g_cull_check.compared, g_cull_check.differ, g_cull_check.cycles_differ);
    return text;
}

bool do_culling_hook(ps2::Cpu &c) {
    native::views4::before_culling(c, c.r[4].w[0]);  // H109: players 3 / 4's views culled with the others
    if (coupling_skip("culling")) return true;  // H132 experiment (coupling_probe.cpp)
    if (scenery_threads() <= 0) {
        static bool said = false;
        if (!said) said = true, std::fprintf(stderr, "[self-check] scenery: the game's own culling (no walker threads%s)\n",
#if defined(__AVX2__) || defined(__aarch64__)
                                             "");
#else
                                             ": this build has no AVX2 code");
#endif
        return false;
    }
    const std::uint32_t grand = c.r[4].w[0], ra = c.r[31].w[0];
    const ps2::NoUnwind hold;
    const Preserved entry(c);
    if (mode() != Mode::check) {
        do_culling(c, grand, true);
        set_gpr(c, 31, ra);
        check_preserved(entry, c, "DoCulling");
        return true;
    }
    verify_pending();
    verify_culling();
    // the parallel walks, then H13's serial walks from the same state (lists and cycles compared), then the game's own
    const CullState start = save_cull_state(grand);
    const ps2::Cpu saved = c;
    const std::int32_t b0 = c.budget;
    do_culling(c, grand, true);
    const std::int64_t parallel_cycles = static_cast<std::int64_t>(b0) - c.budget;
    g_cull_check.parallel = cull_result(grand);
    restore_cull_state(grand, start);
    const std::int32_t b1 = c.budget;
    do_culling(c, grand, false);
    const std::int64_t serial_cycles = static_cast<std::int64_t>(b1) - c.budget;
    const std::vector<std::uint32_t> serial = cull_result(grand);
    if (const std::size_t at = first_difference(serial, g_cull_check.parallel); at != SIZE_MAX) {
        ++g_cull_check.differ;
        report("DoCulling: parallel and serial (H13) part at word %llu", at);
    }
    if (serial_cycles != parallel_cycles) {
        ++g_cull_check.cycles_differ;
        report("DoCulling: cycles parallel %llu, serial %llu", static_cast<std::uint64_t>(parallel_cycles), static_cast<std::uint64_t>(serial_cycles));
    }
    restore_cull_state(grand, start);
    const std::int32_t budget = c.budget;
    c = saved;
    c.budget = budget;
    g_cull_check.pending = true, g_cull_check.game_running = true, g_cull_check.grand = grand;
    return false;  // the game's own DoCulling (TreeCull hook passes it through)
}

}

// From the eModel::Render hook (render_hooks.cpp): in the check, the calls StuffScenery itself makes (by their return
// address) are noted for the comparison.
void scenery_note_model_render(ps2::Cpu &c) {
    if (mode() != Mode::check || !g_check.stuff_pending) return;
    const std::uint32_t ra = c.r[31].w[0];
    if (ra != game::GrandSceneryCullInfo_StuffScenery_at_AC && ra != game::GrandSceneryCullInfo_StuffScenery_at_128 && ra != game::GrandSceneryCullInfo_StuffScenery_at_144) return;
    const std::uint32_t light = c.r[6].w[0];
    g_check.stuff_game.push_back(Call{c.r[4].w[0], c.r[5].w[0], c.r[7].w[0], ra == game::GrandSceneryCullInfo_StuffScenery_at_AC ? 1 : light ? 2 : 0});
}

// From the eDisplayFrame hook: the last comparisons of the previous frame.
void scenery_frame() {
    if (mode() == Mode::check) verify_pending();
}

}

NFS_NATIVE(game::ScenerySectionHeader_TreeCull_hook, "ScenerySectionHeader::TreeCull", native::port::tree_cull_hook);
NFS_NATIVE(game::GrandSceneryCullInfo_StuffScenery_hook, "GrandSceneryCullInfo::StuffScenery", native::port::stuff_scenery_hook);
NFS_NATIVE(game::GrandSceneryCullInfo_DoCulling_hook, "GrandSceneryCullInfo::DoCulling", native::port::do_culling_hook);
