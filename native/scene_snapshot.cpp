// The per-tick scene snapshot (scene_snapshot.hpp).
//
//   NFS_SNAPSHOT=1       build it (off by default until the presenter reads it: it costs the game thread a hash
//                        lookup and a matrix copy per model draw)
//   NFS_SNAPSHOT_LOG=1   (implies NFS_SNAPSHOT=1) once a second: instances per tick by where their matrix lives, how
//                        they were paired (address / position / nearest), new / gone / cut, the largest movement in one
//                        tick among paired instances (wrong pairs show up as big ones) and who made it, the views'
//                        cut reasons, the models most often new; then the other kinds (H10)

#include "scene_snapshot.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace native::scene {

namespace {

constexpr std::uint32_t kFrameMemoryBufferSize = game::FrameMemoryBufferSize;  // uint32 FrameMemoryBufferSize
constexpr std::uint32_t kFrameMemoryBuffer = game::FrameMemoryBuffer;      // uint8 *FrameMemoryBuffer[2]
constexpr std::uint32_t kStackWindow = 0x10000;                // above the hook's SP: the caller's frames
constexpr float kTeleport = 8.0f;     // world units (metres) in one tick: cars do < 1.5; more is a respawn or a wrong match
constexpr float kCameraJump = 20.0f;  // a camera moving more than this in one tick is a cut
constexpr std::uint8_t kMaxCarry = 8;
// GrandSceneryCullInfo::StuffScenery: scenery never moves, so its instances pair by position only (a nearest pair in a
// view drawn every other tick would be another instance of the same model)
constexpr std::uint32_t kStuffSceneryBegin = game::GrandSceneryCullInfo_StuffScenery, kStuffSceneryEnd = game::GrandSceneryCullInfo_StuffScenery_End;  // ticks a view not drawn keeps its last state (env map faces take turns)
constexpr std::uint64_t kMaxFrameGap = 4;  // more emulated frames between two ticks: loading / pause, no blending
constexpr float kScreenJump = 96.0f;  // GS pixels in one tick for screen-space items
constexpr std::uint32_t kCurrentStuffView = game::CurrentStuffView;  // eView *CurrentStuffView
constexpr std::uint32_t kEffectSystems[2] = {game::FrameEffects, game::WorldEffects};  // AcidEffectSystem FrameEffects, WorldEffects
constexpr int kMaxListWalk = 65536;  // a list longer than this is taken as broken (the walk stops)

const bool g_on = [] {
    const char *v = std::getenv("NFS_SNAPSHOT");
    const char *blend = std::getenv("NFS_BLEND");  // H22: blending on screen
    return (v && *v == '1') || std::getenv("NFS_SNAPSHOT_LOG") != nullptr || std::getenv("NFS_BLEND_CHECK") != nullptr ||  // H17 needs the pairs
           (blend && *blend == '1');
}();

Mat read_mat(std::uint32_t a) {
    Mat m{};
    if (a)
        for (int i = 0; i < 16; ++i) m[i] = guest::rd<float>(a + static_cast<std::uint32_t>(i * 4));
    return m;
}

std::uint64_t mix(std::uint64_t h, std::uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h;
}

float distance(const float *a, const float *b) {
    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// triple buffer: the game thread fills `back`, publish swaps it with `ready` (bit 2: not taken yet), the reader swaps
// its `front` with `ready` when that is fresh
Snapshot g_slots[3];
std::atomic<std::uint32_t> g_ready{2};
std::uint32_t g_back = 0;      // game thread
std::atomic<bool> g_published{false};

// game thread: the tick being built, and the last published one's identities
struct Previous {
    std::int32_t index;
    Mat local_to_world;
    std::shared_ptr<const ModelJob> job;
    std::uint64_t bucket;
    std::int32_t view_id;
    std::uint8_t age;  // ticks it was carried over (its view not drawn)
};
struct PreviousView {
    std::uint32_t camera, mover;
    float position[3], direction[3];
    Mat world_view, world_screen;
    std::uint8_t age = 0;
};
struct Builder {
    bool open = false;
    std::uint64_t tick = 0, last_frame = 0;
    bool have_last = false;
    std::unordered_map<std::uint64_t, Previous> prev, next;  // by id
    std::unordered_map<std::uint64_t, std::uint64_t> prev_by_position, next_by_position;  // (bucket, translation bits) -> id
    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> prev_buckets, next_buckets;  // bucket -> ids
    std::unordered_map<std::int32_t, PreviousView> prev_views, next_views;
    // this tick's instances until publish pairs them: bucket, address key (0: matrix in frame memory)
    struct Pending {
        std::uint64_t bucket, address_id;
    };
    std::vector<Pending> pending;
    std::unordered_map<std::uint64_t, std::uint32_t> address_repeats;  // the same address key twice this tick
    struct PreviousItem {
        std::int32_t index;
        float position[3];
        Mat local_to_world;
        std::uint8_t age = 0;
    };
    std::unordered_map<std::uint64_t, PreviousItem> prev_items, next_items, prev_particles, next_particles;
    std::unordered_map<std::uint64_t, std::uint32_t> item_occurrences;
    // world items: (bucket, centre bits) -> id and bucket -> ids, as for models; the ids taken this tick
    std::unordered_map<std::uint64_t, std::uint64_t> prev_item_by_position, next_item_by_position;
    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> prev_item_buckets, next_item_buckets;
    std::unordered_set<std::uint64_t> items_taken;
    // per kind (the item kinds, then particles): matched / new / gone / cut, the largest matched move
    static constexpr unsigned kStatKinds = kItemKinds + 1;
    std::uint64_t k_count[kStatKinds] = {}, k_matched[kStatKinds] = {}, k_fresh[kStatKinds] = {}, k_gone[kStatKinds] = {}, k_cut[kStatKinds] = {};
    float k_largest[kStatKinds] = {};
    // NFS_SNAPSHOT_LOG
    std::chrono::steady_clock::time_point second = std::chrono::steady_clock::now();
    std::uint64_t ticks = 0, instances = 0, fresh = 0, gone = 0, cut = 0, views = 0;
    std::uint64_t by_key[3] = {}, by_match[4] = {};
    // view cuts by reason (a view can have several), and the clear-velocity sign (counted, not a cut: see view_index)
    enum { kNoPrevious, kSnapshotCut, kCameraChanged, kMoverChanged, kJump, kReasons };
    std::uint64_t view_cuts = 0, reasons[kReasons] = {}, clear_velocity = 0;
    float largest = 0, largest_cut = 0;
    std::uint32_t largest_model = 0, largest_caller = 0;
    std::uint8_t largest_how = 0;
    std::unordered_map<std::uint64_t, std::uint32_t> fresh_models;  // (model, caller, key) -> new instances this second
};
Builder g_b;

bool in_frame_memory(std::uint32_t a) {
    const std::uint32_t size = guest::rd<std::uint32_t>(kFrameMemoryBufferSize);
    for (std::uint32_t i = 0; i < 2; ++i) {
        const std::uint32_t base = guest::rd<std::uint32_t>(kFrameMemoryBuffer + 4 * i);
        if (base && a >= base && a - base < size) return true;
    }
    return false;
}

std::uint16_t view_index(Snapshot &s, std::uint32_t address) {
    for (std::size_t i = 0; i < s.views.size(); ++i)
        if (s.views[i].address == address) return static_cast<std::uint16_t>(i);
    View v;
    v.address = address;
    const guest::eView e{address};
    v.id = guest::rd<std::int32_t>(address);
    v.near_z = guest::rd<float>(address + 0x0C), v.far_z = guest::rd<float>(address + 0x10), v.fov_degrees = guest::rd<float>(address + 0x18);
    v.camera = guest::rd<std::uint32_t>(address + 0x38);
    v.mover = guest::rd<std::uint32_t>(address + 0x3C);  // CameraMoverList.HeadNode.Next
    v.world_view = read_mat(e.WorldViewMatrix().a);
    v.world_screen = read_mat(e.WorldScreenMatrix().a);
    v.world_clip = read_mat(guest::rd<std::uint32_t>(address + 0x48));
    bool clear_velocity = false;
    if (v.camera) {
        for (int k = 0; k < 3; ++k) {
            v.position[k] = guest::rd<float>(v.camera + 0x40 + 4 * k);   // CurrentKey.Position
            v.direction[k] = guest::rd<float>(v.camera + 0x50 + 4 * k);  // CurrentKey.Direction
        }
        // Camera::SetCameraMatrix copies CurrentKey into PreviousKey after bClearVelocity (a camera mover starting),
        // but also at the start of every call, so PreviousKey == CurrentKey also when it ran twice in a tick: only
        // counted (NFS_SNAPSHOT_LOG), not a cut
        clear_velocity = std::memcmp(&ps2::g_ram[(v.camera + 0x40) & (ps2::kRamSize - 1)], &ps2::g_ram[(v.camera + 0xD0) & (ps2::kRamSize - 1)], 12) == 0;
    }
    ++g_b.views;
    const auto it = g_b.prev_views.find(v.id);
    if (s.cut) {
        ++g_b.reasons[Builder::kSnapshotCut];
    } else if (it == g_b.prev_views.end()) {
        ++g_b.reasons[Builder::kNoPrevious];
    } else {
        const PreviousView &p = it->second;
        std::copy(p.position, p.position + 3, v.prev_position);
        std::copy(p.direction, p.direction + 3, v.prev_direction);
        v.prev_world_view = p.world_view, v.prev_world_screen = p.world_screen;
        v.prev_ticks = static_cast<std::uint8_t>(p.age + 1);
        const float moved = distance(v.position, p.position), limit = kCameraJump * v.prev_ticks;
        if (p.camera != v.camera) ++g_b.reasons[Builder::kCameraChanged];
        if (p.mover != v.mover) ++g_b.reasons[Builder::kMoverChanged];
        if (moved > limit) ++g_b.reasons[Builder::kJump];
        if (clear_velocity && moved > 0) ++g_b.clear_velocity;
        v.cut = p.camera != v.camera || p.mover != v.mover || moved > limit;
    }
    if (v.cut) {
        v.prev_ticks = 1;
        std::copy(v.position, v.position + 3, v.prev_position);
        std::copy(v.direction, v.direction + 3, v.prev_direction);
        v.prev_world_view = v.world_view, v.prev_world_screen = v.world_screen;
    }
    PreviousView &n = g_b.next_views[v.id];
    n.camera = v.camera, n.mover = v.mover, n.world_view = v.world_view, n.world_screen = v.world_screen;
    std::copy(v.position, v.position + 3, n.position);
    std::copy(v.direction, v.direction + 3, n.direction);
    if (v.cut) ++g_b.view_cuts;
    s.views.push_back(v);
    return static_cast<std::uint16_t>(s.views.size() - 1);
}

void log_second(std::uint64_t frame) {
    static const bool log = std::getenv("NFS_SNAPSHOT_LOG") != nullptr;
    if (!log) return;
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - g_b.second).count() < 1.0) return;
    if (g_b.ticks) {
        const double n = static_cast<double>(g_b.ticks);
        static const char *const how[4] = {"-", "address", "position", "nearest"};
        std::fprintf(stderr,
                     "[snapshot] frame %llu, %llu ticks, per tick: %.0f instances (matrix in data %.0f, stack %.0f, frame memory %.0f), paired by address %.1f, "
                     "position %.1f, nearest %.1f, new %.1f, gone %.1f, cut %.2f (moved > %.0f) | largest paired move %.3f (model %08X, caller %08X, by %s), "
                     "largest cut move %.1f\n",
                     static_cast<unsigned long long>(frame), static_cast<unsigned long long>(g_b.ticks), g_b.instances / n, g_b.by_key[0] / n, g_b.by_key[1] / n,
                     g_b.by_key[2] / n, g_b.by_match[1] / n, g_b.by_match[2] / n, g_b.by_match[3] / n, g_b.fresh / n, g_b.gone / n, g_b.cut / n, kTeleport,
                     g_b.largest, g_b.largest_model, g_b.largest_caller, how[g_b.largest_how & 3], g_b.largest_cut);
        std::fprintf(stderr,
                     "[snapshot] views per tick %.2f, cut %.2f: no previous %.2f, snapshot cut %.2f, camera changed %.2f, mover changed %.2f, jump > %.0f %.2f "
                     "(not cuts: clear-velocity sign %.2f)\n",
                     g_b.views / n, g_b.view_cuts / n, g_b.reasons[Builder::kNoPrevious] / n, g_b.reasons[Builder::kSnapshotCut] / n,
                     g_b.reasons[Builder::kCameraChanged] / n, g_b.reasons[Builder::kMoverChanged] / n, kCameraJump, g_b.reasons[Builder::kJump] / n,
                     g_b.clear_velocity / n);
        if (!g_b.fresh_models.empty()) {  // which draws keep coming new: model, caller, where the matrix lives
            std::vector<std::pair<std::uint32_t, std::uint64_t>> top;
            for (const auto &[key, count] : g_b.fresh_models) top.emplace_back(count, key);
            std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
            char line[512];
            int len = std::snprintf(line, sizeof line, "[snapshot] most often new (per tick: model / caller / matrix in):");
            static const char *const where[3] = {"data", "stack", "frame"};
            for (std::size_t i = 0; i < top.size() && i < 6 && len < static_cast<int>(sizeof line); ++i) {
                const std::uint64_t key = top[i].second;
                len += std::snprintf(line + len, sizeof line - static_cast<std::size_t>(len), " %.1f %08X / %08X / %s", top[i].first / n,
                                     static_cast<std::uint32_t>(key >> 32), static_cast<std::uint32_t>(key >> 2) & 0x3FFFFFFFu,
                                     where[key & 3]);
            }
            std::fprintf(stderr, "%s\n", line);
        }
    }
    if (g_b.ticks) {
        const double n = static_cast<double>(g_b.ticks);
        char line[1024];
        int len = std::snprintf(line, sizeof line, "[snapshot] per tick, kind: count matched / new / gone / cut, largest matched move");
        for (unsigned k = 0; k < Builder::kStatKinds && len < static_cast<int>(sizeof line); ++k)
            if (g_b.k_count[k])
                len += std::snprintf(line + len, sizeof line - static_cast<std::size_t>(len), " | %s %.0f: %.1f / %.1f / %.1f / %.2f, %.3f", k < kItemKinds ? kind_name(k) : "particles",
                                     g_b.k_count[k] / n, g_b.k_matched[k] / n, g_b.k_fresh[k] / n, g_b.k_gone[k] / n, g_b.k_cut[k] / n, g_b.k_largest[k]);
        std::fprintf(stderr, "%s\n", line);
    }
    for (unsigned k = 0; k < Builder::kStatKinds; ++k)
        g_b.k_count[k] = g_b.k_matched[k] = g_b.k_fresh[k] = g_b.k_gone[k] = g_b.k_cut[k] = 0, g_b.k_largest[k] = 0;
    g_b.second = now;
    g_b.ticks = g_b.instances = g_b.fresh = g_b.gone = g_b.cut = g_b.views = g_b.view_cuts = g_b.clear_velocity = 0;
    for (auto &x : g_b.by_key) x = 0;
    for (auto &x : g_b.by_match) x = 0;
    for (auto &x : g_b.reasons) x = 0;
    g_b.largest = g_b.largest_cut = 0, g_b.largest_model = g_b.largest_caller = 0, g_b.largest_how = 0;
    g_b.fresh_models.clear();
}

}

const char *kind_name(unsigned kind) {
    static const char *const names[kItemKinds] = {"poly2d", "poly3d", "strip", "particle packets", "env map", "fog", "clear"};
    return kind < kItemKinds ? names[kind] : "?";
}

bool enabled() { return g_on && g_b.open; }

void add_item(Kind kind, std::uint32_t source, bool object, std::uint32_t texture, std::uint32_t sp, std::uint32_t local_to_world,
              GpuDraw draw) {
    if (!enabled()) return;
    Snapshot &s = g_slots[g_back];
    Item it;
    it.kind = kind, it.source = source, it.texture = texture;
    it.world = local_to_world != 0;
    it.persistent = object && source && !in_frame_memory(source) && !(source >= sp && source - sp < kStackWindow);
    std::uint64_t key = mix(kind, it.persistent ? 1 : 2);
    if (it.world) {
        const std::uint32_t view = guest::rd<std::uint32_t>(kCurrentStuffView);
        if (view) {
            it.view = view_index(s, view);
            key = mix(key, static_cast<std::uint32_t>(s.views[it.view].id));
        }
        it.local_to_world = read_mat(local_to_world);
    }
    key = mix(mix(key, source), texture);
    const std::uint64_t bucket = key;
    // the draw's centre: its vertices' mean, through local_to_world for world kinds (row vectors)
    float c[3] = {};
    for (const GpuDraw::PolyVertex &v : draw.poly) c[0] += v.x, c[1] += v.y, c[2] += v.z;
    if (!draw.poly.empty())
        for (float &x : c) x /= static_cast<float>(draw.poly.size());
    if (it.world) {
        const Mat &m = it.local_to_world;
        for (int i = 0; i < 3; ++i) it.position[i] = c[0] * m[i] + c[1] * m[4 + i] + c[2] * m[8 + i] + m[12 + i];
    } else {
        std::copy(c, c + 3, it.position);
    }
    std::uint32_t bits[3];
    std::memcpy(bits, it.position, sizeof bits);
    const std::uint64_t position_key = mix(mix(mix(bucket, bits[0]), bits[1]), bits[2]);
    std::uint64_t id = 0;
    if (it.world) {
        // one ePoly drawn at several places (flares, shadows) or caller-keyed strips: paired as models are, the same
        // centre first, then the nearest unpaired one of the bucket; the draw order shifts with visibility
        const auto at = g_b.prev_item_by_position.find(position_key);
        if (at != g_b.prev_item_by_position.end() && !g_b.items_taken.count(at->second)) {
            id = at->second;
        } else if (const auto b = g_b.prev_item_buckets.find(bucket); b != g_b.prev_item_buckets.end()) {
            float best_d = 0;
            for (const std::uint64_t candidate : b->second) {
                if (g_b.items_taken.count(candidate)) continue;
                const Builder::PreviousItem &p = g_b.prev_items.at(candidate);
                const float d = distance(it.position, p.position);
                if (d <= kTeleport * (p.age + 1) && (!id || d < best_d)) id = candidate, best_d = d;
            }
        }
    }
    if (!id) {  // screen items, and world items with no pair: the occurrence of the key this tick
        id = (mix(key, g_b.item_occurrences[key]++) & ~0xFFull) | kind;  // the kind in the low byte (publish counts the gone ones per kind)
        // a world item that found no pair is new: its id must not be a previous one
        while (g_b.next_items.count(id) || g_b.items_taken.count(id) || (it.world && g_b.prev_items.count(id))) id = (mix(id, 0x5EED) & ~0xFFull) | kind;
    }
    g_b.items_taken.insert(id);
    it.id = id;
    if (it.world) {
        g_b.next_item_by_position[position_key] = id;
        g_b.next_item_buckets[bucket].push_back(id);
    }
    ++g_b.k_count[kind];
    const auto p = g_b.prev_items.find(it.id);
    if (p != g_b.prev_items.end()) {
        it.prev = p->second.age ? -1 : p->second.index;
        it.prev_ticks = static_cast<std::uint8_t>(p->second.age + 1);
        const float moved = it.world ? distance(it.position, p->second.position)
                                     : std::hypot(it.position[0] - p->second.position[0], it.position[1] - p->second.position[1]);
        it.cut = moved > (it.world ? kTeleport : kScreenJump) * it.prev_ticks;
        if (it.cut) {
            ++g_b.k_cut[kind];
        } else {
            std::copy(p->second.position, p->second.position + 3, it.prev_position);
            it.prev_local_to_world = p->second.local_to_world;
            ++g_b.k_matched[kind];
            g_b.k_largest[kind] = std::max(g_b.k_largest[kind], moved);
        }
    } else {
        ++g_b.k_fresh[kind];
    }
    if (it.cut) std::copy(it.position, it.position + 3, it.prev_position), it.prev_local_to_world = it.local_to_world, it.prev_ticks = 1;
    Builder::PreviousItem &n = g_b.next_items[it.id];
    n.index = static_cast<std::int32_t>(s.items.size());
    std::copy(it.position, it.position + 3, n.position);
    n.local_to_world = it.local_to_world;
    it.draw = std::make_shared<const GpuDraw>(std::move(draw));
    s.items.push_back(std::move(it));
}

void begin_tick() {
    if (!g_on) return;
    Snapshot &s = g_slots[g_back];
    s.views.clear();
    s.instances.clear();
    g_b.pending.clear();
    g_b.address_repeats.clear();
    g_b.next.clear();
    g_b.next_by_position.clear();
    g_b.next_buckets.clear();
    g_b.next_views.clear();
    s.items.clear();
    s.particles.clear();
    g_b.item_occurrences.clear();
    g_b.next_items.clear();
    g_b.next_item_by_position.clear();
    g_b.next_item_buckets.clear();
    g_b.items_taken.clear();
    g_b.next_particles.clear();
    const std::uint64_t frame = ps2::frame_count();
    s.tick = ++g_b.tick;
    s.cut = !g_b.have_last || frame - g_b.last_frame > kMaxFrameGap;
    if (s.cut) {
        g_b.prev.clear(), g_b.prev_by_position.clear(), g_b.prev_buckets.clear();
        g_b.prev_views.clear(), g_b.prev_items.clear(), g_b.prev_particles.clear();
        g_b.prev_item_by_position.clear(), g_b.prev_item_buckets.clear();
    }
    g_b.open = true;
}

void add_model(std::uint32_t view, std::uint32_t model, std::uint32_t matrix, std::uint32_t sp, std::uint32_t caller, bool skinned,
               const std::shared_ptr<const ModelJob> &job) {
    if (!g_on || !g_b.open || !job) return;
    Snapshot &s = g_slots[g_back];
    Instance in;
    in.view = view_index(s, view);
    in.model = model, in.solid = job->solid, in.matrix_address = matrix, in.caller = caller, in.skinned = skinned;
    in.local_to_world = job->matrix;
    in.job = job;
    in.key = in_frame_memory(matrix) || !matrix ? kKeyFrame : matrix >= sp && matrix - sp < kStackWindow ? kKeyStack : kKeyData;
    const std::uint64_t bucket = mix(mix(static_cast<std::uint32_t>(s.views[in.view].id), model), 0xB0C);
    std::uint64_t address_id = 0;
    if (in.key != kKeyFrame) {  // the same model and matrix drawn twice in a view this tick: told apart by order
        address_id = mix(mix(bucket, in.key), matrix);
        address_id = mix(address_id, g_b.address_repeats[address_id]++);
    }
    ++g_b.by_key[in.key];
    g_b.pending.push_back(Builder::Pending{bucket, address_id});
    s.instances.push_back(std::move(in));
}

namespace {

// The particles of both effect systems, as RenderEffects walks them: ActiveGroupList (bTList at +0) -> each
// AcidActiveGroup's ParticleList (+0x14) -> AcidParticle (Life +8, X / Y / Z +0x10, VX / VY / VZ +0x1C, Frame +0x1F).
void read_particles(Snapshot &s) {
    constexpr unsigned k = kItemKinds;  // the particles' stats slot
    for (int system = 0; system < 2; ++system) {
        const std::uint32_t head = kEffectSystems[system];
        int walked = 0;
        for (std::uint32_t g = guest::rd<std::uint32_t>(head); g && g != head && walked < kMaxListWalk; g = guest::rd<std::uint32_t>(g), ++walked) {
            const std::uint32_t list = g + 0x14;
            for (std::uint32_t a = guest::rd<std::uint32_t>(list); a && a != list && walked < kMaxListWalk; a = guest::rd<std::uint32_t>(a), ++walked) {
                Particle p;
                p.address = a, p.group = g, p.world_system = system == 1;
                p.emitter_data = guest::rd<std::uint32_t>(g + 0x08), p.emitter = guest::rd<std::uint32_t>(g + 0x0C), p.car = guest::rd<std::uint32_t>(g + 0x10);
                p.life = guest::rd<std::int16_t>(a + 0x08);
                for (int i = 0; i < 3; ++i) p.position[i] = guest::rd<float>(a + 0x10 + 4 * static_cast<std::uint32_t>(i));
                for (int i = 0; i < 3; ++i) p.velocity[i] = guest::rd<std::int8_t>(a + 0x1C + static_cast<std::uint32_t>(i));
                p.frame = guest::rd<std::uint8_t>(a + 0x1F);
                p.id = mix(mix(a, g), 0xAC1D);
                ++g_b.k_count[k];
                const auto it = g_b.prev_particles.find(p.id);
                if (it != g_b.prev_particles.end()) {
                    const float moved = distance(p.position, it->second.position);
                    p.prev = it->second.index;
                    p.cut = moved > kTeleport;
                    if (p.cut) {
                        ++g_b.k_cut[k];
                    } else {
                        std::copy(it->second.position, it->second.position + 3, p.prev_position);
                        ++g_b.k_matched[k];
                        g_b.k_largest[k] = std::max(g_b.k_largest[k], moved);
                    }
                } else {
                    ++g_b.k_fresh[k];
                }
                if (p.cut) std::copy(p.position, p.position + 3, p.prev_position);
                Builder::PreviousItem &n = g_b.next_particles[p.id];
                n.index = static_cast<std::int32_t>(s.particles.size());
                std::copy(p.position, p.position + 3, n.position);
                s.particles.push_back(p);
            }
        }
    }
}

std::uint64_t count_gone(const std::unordered_map<std::uint64_t, Builder::PreviousItem> &prev,
                         const std::unordered_map<std::uint64_t, Builder::PreviousItem> &next) {
    std::uint64_t n = 0;
    for (const auto &[id, p] : prev)
        if (!next.count(id)) ++n;
    return n;
}

}

namespace {

std::uint64_t position_key(std::uint64_t bucket, const Mat &m) {
    std::uint32_t bits[3];
    std::memcpy(bits, &m[12], sizeof bits);
    return mix(mix(mix(mix(bucket, 0x9051), bits[0]), bits[1]), bits[2]);
}

// The tick's instances paired with the previous tick's (scene_snapshot.hpp, Identity), then this tick's maps for the next.
void pair_instances(Snapshot &s) {
    const std::size_t n = s.instances.size();
    std::unordered_set<std::uint64_t> taken, used;
    auto pair = [&](std::size_t i, std::uint64_t id, std::uint8_t how) {
        Instance &in = s.instances[i];
        const Previous &p = g_b.prev.at(id);
        in.id = id, in.matched = how, in.prev = p.age ? -1 : p.index, in.prev_job = p.job;
        in.prev_ticks = static_cast<std::uint8_t>(p.age + 1);
        used.insert(id);
        const float moved = distance(&in.local_to_world[12], &p.local_to_world[12]);
        in.cut = moved > kTeleport * in.prev_ticks;
        if (in.cut) {
            ++g_b.cut;
            g_b.largest_cut = std::max(g_b.largest_cut, moved);
            return;
        }
        in.prev_local_to_world = p.local_to_world;
        ++g_b.by_match[how];
        if (moved > g_b.largest) g_b.largest = moved, g_b.largest_model = in.model, g_b.largest_caller = in.caller, g_b.largest_how = how;
    };
    std::vector<char> done(n, 0);
    for (std::size_t i = 0; i < n; ++i) {  // 1. the matrix address
        const std::uint64_t id = g_b.pending[i].address_id;
        if (id && g_b.prev.count(id) && taken.insert(id).second) pair(i, id, kMatchAddress), done[i] = 1;
    }
    for (std::size_t i = 0; i < n; ++i) {  // 2. the same translation
        if (done[i]) continue;
        const auto it = g_b.prev_by_position.find(position_key(g_b.pending[i].bucket, s.instances[i].local_to_world));
        if (it != g_b.prev_by_position.end() && taken.insert(it->second).second) pair(i, it->second, kMatchPosition), done[i] = 1;
    }
    for (std::size_t i = 0; i < n; ++i) {  // 3. the nearest unpaired one of the bucket, within a teleport
        if (done[i]) continue;
        if (s.instances[i].caller >= kStuffSceneryBegin && s.instances[i].caller < kStuffSceneryEnd) continue;  // scenery: position only
        const auto it = g_b.prev_buckets.find(g_b.pending[i].bucket);
        if (it == g_b.prev_buckets.end()) continue;
        std::uint64_t best = 0;
        float best_d = 0;
        for (const std::uint64_t id : it->second) {
            if (taken.count(id)) continue;
            const Previous &p = g_b.prev.at(id);
            const float d = distance(&s.instances[i].local_to_world[12], &p.local_to_world[12]);
            if (d <= kTeleport * (p.age + 1) && (!best || d < best_d)) best = id, best_d = d;
        }
        if (best && taken.insert(best).second) pair(i, best, kMatchNearest), done[i] = 1;
    }
    for (std::size_t i = 0; i < n; ++i) {  // new: the address key when there is one (pairs by address next tick)
        if (done[i]) continue;
        Instance &in = s.instances[i];
        std::uint64_t id = g_b.pending[i].address_id ? g_b.pending[i].address_id : mix(mix(g_b.pending[i].bucket, g_b.tick), i);
        while (!id || used.count(id) || g_b.prev.count(id)) id = mix(id, 0x5EED);
        in.id = id;
        used.insert(id);
        in.prev_local_to_world = in.local_to_world;
        ++g_b.fresh;
        ++g_b.fresh_models[static_cast<std::uint64_t>(in.model) << 32 | static_cast<std::uint64_t>(in.caller & 0x3FFFFFFFu) << 2 | in.key];
    }
    std::unordered_set<std::int32_t> drawn;  // the views drawn this tick
    for (const View &v : s.views) drawn.insert(v.id);
    auto keep = [&](std::uint64_t id, const Previous &p) {
        g_b.next[id] = p;
        g_b.next_by_position[position_key(p.bucket, p.local_to_world)] = id;
        g_b.next_buckets[p.bucket].push_back(id);
    };
    for (std::size_t i = 0; i < n; ++i) {  // H17: the previous tick's transforms into the draws' BlendInfo
        const Instance &in = s.instances[i];
        if (!in.job || !in.job->blend) continue;
        BlendInfo &b = *in.job->blend;
        b.id = in.id;
        b.paired = !in.cut && in.prev_job && in.prev_job->blend && in.prev_ticks == 1;
        if (b.paired) {
            const BlendInfo &p = *in.prev_job->blend;
            b.prev_matrix = p.matrix, b.prev_world_view = p.world_view, b.prev_world_screen = p.world_screen, b.prev_world_clip = p.world_clip;
            b.prev_bones = p.bones;
        }
        b.ready.store(true, std::memory_order_release);
        blend::check_paired(b, in.skinned);
    }
    for (std::size_t i = 0; i < n; ++i) {
        Instance &in = s.instances[i];
        if (in.cut) in.prev_local_to_world = in.local_to_world, in.prev_ticks = 1;
        keep(in.id, Previous{static_cast<std::int32_t>(i), in.local_to_world, in.job, g_b.pending[i].bucket, s.views[in.view].id, 0});
    }
    for (const auto &[id, p] : g_b.prev) {
        if (taken.count(id)) continue;
        if (!drawn.count(p.view_id) && p.age + 1 < kMaxCarry && !used.count(id)) {  // its view was not drawn: kept
            Previous carried = p;
            ++carried.age;
            keep(id, carried);
        } else {
            ++g_b.gone;
        }
    }
}

}

void publish() {
    if (!g_on || !g_b.open) return;
    g_b.open = false;
    Snapshot &s = g_slots[g_back];
    read_particles(s);
    g_b.k_gone[kItemKinds] += count_gone(g_b.prev_particles, g_b.next_particles);
    for (const auto &[id, p] : g_b.prev_items) {  // items: gone per kind (the kind is in the id's low byte)
        if (g_b.next_items.count(id)) continue;
        if ((id & 0xFF) == kEnvMap && p.age + 1 < kMaxCarry) {  // the cube faces take turns: kept until drawn again
            Builder::PreviousItem carried = p;
            ++carried.age;
            g_b.next_items[id] = carried;
        } else {
            ++g_b.k_gone[id & 0xFF];
        }
    }
    std::swap(g_b.prev_items, g_b.next_items);
    std::swap(g_b.prev_item_by_position, g_b.next_item_by_position);
    std::swap(g_b.prev_item_buckets, g_b.next_item_buckets);
    std::swap(g_b.prev_particles, g_b.next_particles);
    const std::uint64_t frame = s.frame = ps2::frame_count();
    pair_instances(s);
    g_b.instances += s.instances.size();
    ++g_b.ticks;
    std::swap(g_b.prev, g_b.next);
    std::swap(g_b.prev_by_position, g_b.next_by_position);
    std::swap(g_b.prev_buckets, g_b.next_buckets);
    for (const auto &[id, v] : g_b.prev_views)  // views not drawn this tick keep their last state for a few ticks
        if (!g_b.next_views.count(id) && v.age + 1 < kMaxCarry) {
            PreviousView carried = v;
            ++carried.age;
            g_b.next_views[id] = carried;
        }
    std::swap(g_b.prev_views, g_b.next_views);
    g_b.have_last = true, g_b.last_frame = frame;
    g_back = g_ready.exchange(g_back | 4u, std::memory_order_acq_rel) & 3u;
    g_published.store(true, std::memory_order_release);
    log_second(frame);  // s belongs to the reader from here
}

const Snapshot *acquire() {
    static thread_local std::uint32_t front = 1;
    if (!g_published.load(std::memory_order_acquire)) return nullptr;
    if (g_ready.load(std::memory_order_acquire) & 4u) front = g_ready.exchange(front, std::memory_order_acq_rel) & 3u;
    return &g_slots[front];
}

}
