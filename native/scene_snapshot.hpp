#pragma once

// The scene of one game tick as data (PRESENTER_DESIGN.md, phase 2): every model the hooks drew, with an identity that
// is stable from tick to tick, its local-to-world matrix this tick and the previous one, and the views (cameras). The
// presenter blends between the two ticks; the same instance list is the future TLAS instance list, and the two
// transforms are the source of motion vectors.
//
// Game thread: begin_tick at eDisplayFrame's entry, add_model from the model hooks (compose.cpp queue_model),
// publish at ServiceResourceLoading's entry (the end of the render window, port/render_window.cpp). Readers: one
// thread (the presenter) calls acquire. A triple buffer with an atomic index: the game thread never waits.
//
// Identity (Instance::id). Every draw call is in a bucket: the view it is drawn in (eView ID: the main view, the
// mirror, the env map faces are separate) and the eModel (cars and drivers have their own, a scenery type shares one
// between its instances). Within the bucket, at publish, each instance is paired with one of the previous tick, in
// three passes, the surest first:
//   1. the matrix address, when the matrix lives in game data (a car's body matrix in its Car) or on the stack
//      (RenderCars' wheel / brake matrix arrays: the same addresses every tick for the same car's draw);
//   2. the same translation, bit for bit (everything that does not move: scenery, whose matrices DrawAScenery builds
//      in frame memory from the instance's position and rotation every tick, at addresses that change);
//   3. the nearest unpaired one of the bucket within a teleport (moving objects whose matrices are in frame memory).
// An instance paired keeps the previous one's id; one that is not gets a new id. A model's solid can change (LOD,
// flip-book, damage) under the same identity: the job says which mesh it is. Unpaired instances, and pairs that
// moved further than a teleport in one tick (a respawn, a recycled traffic car), are cut: shown as they are.
// A view that is not drawn this tick (env map faces take turns) keeps its views' and instances' last state for up to
// a few ticks, so they pair with that when the view is drawn again (prev_ticks says how far back).
//
// Render-only: reads what the hooks already read; nothing the game reads changes.

#include "model_job.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace native::scene {

struct View {
    std::uint32_t address = 0;  // eView (debugging)
    std::int32_t id = -1;       // EVIEW_ID
    std::uint32_t camera = 0, mover = 0;  // Camera, the first CameraMover in its list
    Mat world_view{}, world_screen{}, world_clip{};
    float near_z = 0, far_z = 0, fov_degrees = 0;
    float position[3] = {}, direction[3] = {};            // Camera CurrentKey
    float prev_position[3] = {}, prev_direction[3] = {};  // this view's previous tick (= current when cut)
    Mat prev_world_view{}, prev_world_screen{};
    bool cut = true;  // no previous tick for this view, or a camera cut: show this tick as it is
    // how many ticks back "previous" is: 1, or more for a view not drawn every tick (the env map's cube faces are
    // drawn a few per tick in turn); its instances' previous transforms are from that same tick
    std::uint8_t prev_ticks = 1;
};

enum : std::uint8_t { kKeyData, kKeyStack, kKeyFrame };
enum : std::uint8_t { kMatchNone, kMatchAddress, kMatchPosition, kMatchNearest };

struct Instance {
    std::uint64_t id = 0;
    std::uint32_t model = 0, solid = 0, matrix_address = 0;  // guest addresses (debugging)
    std::uint16_t view = 0;  // in Snapshot::views
    std::uint8_t key = 0;      // where its matrix lives: kKeyData, kKeyStack, kKeyFrame
    std::uint8_t matched = 0;  // how it was paired with the previous tick: kMatchNone, ...
    std::uint32_t caller = 0;  // the return address of the model hook's call (debugging, the log)
    bool skinned = false;      // eAnimation (bone palette in the job)
    bool cut = true;          // new, or moved further than a teleport: no blending
    std::int32_t prev = -1;   // the same identity's index in the previous tick's instances, -1: none (or older)
    std::uint8_t prev_ticks = 1;  // ticks between prev_local_to_world and this one (> 1 in views not drawn every tick)
    Mat local_to_world{}, prev_local_to_world{};  // prev = current when cut
    std::shared_ptr<const ModelJob> job, prev_job;  // the draws' data (read-only fields only: not `draws`)
};

// The other native draws (phase 3): everything the hooks turn into a GpuDraw besides models.
enum Kind : std::uint8_t {
    kPoly2D,          // ePoly::Render: HUD, 2D, sun / flares, the mirror (screen space)
    kPoly3D,          // ePoly::Render3D: shadows, skid marks, light flares (world space)
    kStrip,           // eEndStrip: car extras, rain splashes (world space)
    kParticlePacket,  // eAttachDirectData packets: the particles as RenderEffects projected them (screen space)
    kEnvMap,          // CreateEnvMap faces (render target pass)
    kFog,             // eAttachDepthIntoAlpha fog passes
    kClear,           // AttachDrawEnvironment clears
    kItemKinds
};
const char *kind_name(unsigned kind);

// Identity (Item::id): the kind, the view for world kinds, and either the object (an ePoly in game data: HUD
// elements, skid mark polys) or, when there is none or it is per frame, the caller (return address); then the
// texture, and the occurrence number of that key this tick (an ePoly drawn several times, e.g. one shadow poly per
// wheel, is told apart by its order).
struct Item {
    std::uint64_t id = 0;
    std::uint8_t kind = 0;
    bool world = false;       // position / matrices in world space (else GS screen pixels and Z)
    bool persistent = false;  // identity from the object
    bool cut = true;          // new, or jumped (world: > 8 units, screen: > 96 pixels): no blending
    std::int32_t prev = -1;   // in the previous tick's items (-1 also when older: prev_ticks > 1)
    std::uint8_t prev_ticks = 1;
    std::uint16_t view = 0xFFFF;  // world kinds: in Snapshot::views
    std::uint32_t source = 0, texture = 0;  // the ePoly or the caller's return address; TextureInfo
    Mat local_to_world{}, prev_local_to_world{};  // world kinds
    float position[3] = {}, prev_position[3] = {};  // the draw's centre
    std::shared_ptr<const GpuDraw> draw;          // as the hook built it for this tick
};

// Particles as the game keeps them (FrameEffects / WorldEffects: active groups -> particle lists), read at publish.
// Identity: the particle's slot address and its group; a slot reused by another group is a new particle.
struct Particle {
    std::uint64_t id = 0;
    std::uint32_t address = 0, group = 0, emitter = 0, emitter_data = 0, car = 0;  // AcidParticle, AcidActiveGroup, ...
    bool world_system = false;  // WorldEffects (else FrameEffects)
    bool cut = true;
    std::int32_t prev = -1;
    std::int16_t life = 0;
    std::uint8_t frame = 0;
    std::int8_t velocity[3] = {};
    float position[3] = {}, prev_position[3] = {};
};

struct Snapshot {
    std::uint64_t tick = 0;   // eDisplayFrame count
    std::uint64_t frame = 0;  // ps2::frame_count() at publish
    bool cut = true;          // no previous tick (first, or frames were skipped: loading, pause)
    std::vector<View> views;
    std::vector<Instance> instances;
    std::vector<Item> items;
    std::vector<Particle> particles;
};

// game thread
void begin_tick();
void add_model(std::uint32_t view, std::uint32_t model, std::uint32_t matrix, std::uint32_t sp, std::uint32_t caller, bool skinned,
               const std::shared_ptr<const ModelJob> &job);
// the other native draws, from their hooks: `source` the ePoly (object = true) or the caller's return address,
// `local_to_world` the matrix address for world kinds (0: screen space)
void add_item(Kind kind, std::uint32_t source, bool object, std::uint32_t texture, std::uint32_t sp, std::uint32_t local_to_world,
              GpuDraw draw);
bool enabled();
void publish();  // also reads the particles

// The one reader thread: the newest published snapshot (nullptr before the first). Valid until this thread's next
// acquire.
const Snapshot *acquire();

}
