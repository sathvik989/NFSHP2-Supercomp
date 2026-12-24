// H33 / TRACK1_PLAN.md A7: track sections prepared when the game loads them, not when they are first drawn. At frame
// 9678 of the lead's race a new stretch came into view and 100 textures + 183 meshes were asked for in one frame (the
// render thread then waited for them: a 24-30 ms frame). The game keeps every loaded section in
// ScenerySectionHeaderTable[300] (0x002F0860); a header's SceneryInfos (pSceneryInfo +0x14, NumSceneryInfo +0x18,
// 0x28 each) hold the models of its three levels of detail (pModel[3] +0x14), each an eModel whose Solid (+0x0C) has the
// strips and the texture table the draws use. Once per tick (ServiceResourceLoading, the game thread: the asset caches
// are that thread's) a section that newly appears is queued: each solid's mesh and each texture table entry's texture
// through prepare_mesh / prepare_texture, the same calls a draw makes. Budgeted (the master's measurements: queueing
// everything at once cost the rest of the race, render p99 8.42 -> 9.27 ms, and a 66 ms hitch at the start): the
// race start loads the whole track (120 sections at frame 2679 of the lead's race; the stretch that stuttered at 9678
// was among them), so sections that appear in bulk (the first scan, more than kBulk new in one tick) go to a slow
// queue that starts kBulkDelay ticks later (after the start's smoke), sections streamed in one by one to the front;
// at most kPerTick solids a tick, and only while the crate's queue is short (kQueueShort jobs waiting): the prefetch
// fills idle time. Exact: those
// caches key every entry on the solid's / texture's current data (name hash, data pointers, strip ST scales, palette,
// size, alpha), so anything the game changes before the first draw is decoded again at that draw, as without this;
// nothing here writes game memory. Only with the Rust crate (decodes off this thread). NFS_PREFETCH_SECTIONS=0 off;
// NFS_PREFETCH_LOG=1: a line per section queued.

#include "gpu_renderer.hpp"
#include "game/game.hpp"
#include "guest_types.hpp"
#ifdef NFS_RUST_ASSETS_BUILT
#include "rust_assets.hpp"
#endif

#include "ps2/system.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <unordered_map>
#include <unordered_set>

namespace native::port {

namespace {

constexpr std::uint32_t kSectionTable = game::ScenerySectionHeaderTable, kSections = 300;
constexpr std::uint32_t kInfoSize = 0x28, kRamEnd = 0x02000000u;
constexpr int kPerTick = 8;           // solids queued a tick at most
constexpr std::uint32_t kBulk = 8;     // more new sections than this in one tick: a bulk load (the slow queue)
constexpr std::uint64_t kBulkDelay = 300;  // ticks after a bulk load before its slow queue starts
constexpr std::uint64_t kQueueShort = 16;  // the crate's waiting jobs below which the prefetch adds more

bool enabled() {
    static const bool on = [] { const char *v = std::getenv("NFS_PREFETCH_SECTIONS"); return !(v && *v == '0'); }();
    return on;
}

bool in_ram(std::uint32_t a) { return a != 0 && a < kRamEnd; }

struct Prefetch {
    // a section as seen: its header and what it points to (a reused header with other contents is a new section)
    std::unordered_map<std::uint32_t, std::uint64_t> seen;
    std::deque<std::uint32_t> solids;  // still to queue (a solid already in the caches costs only their check)
    std::deque<std::uint32_t> later;   // a bulk load's, from bulk_from on
    std::uint64_t bulk_from = 0;
    std::uint64_t sections = 0, solids_total = 0, textures_total = 0;
    bool first = true;  // the first scan: everything there is a bulk load
} g;

void queue_section(std::uint32_t header, std::deque<std::uint32_t> &into) {
    const std::uint32_t infos = guest::rd<std::uint32_t>(header + 0x14);
    const std::int32_t count = guest::rd<std::int32_t>(header + 0x18);
    if (!in_ram(infos) || count <= 0 || count > 4096) return;
    std::uint32_t added = 0;
    std::unordered_set<std::uint32_t> mine;  // each solid once per section (its levels of detail share some)
    for (std::int32_t i = 0; i < count; ++i)
        for (std::uint32_t lod = 0; lod < 3; ++lod) {
            const std::uint32_t model = guest::rd<std::uint32_t>(infos + static_cast<std::uint32_t>(i) * kInfoSize + 0x14 + lod * 4);
            if (!in_ram(model)) continue;
            const std::uint32_t solid = guest::rd<std::uint32_t>(model + 0x0C);
            if (in_ram(solid) && mine.insert(solid).second) into.push_back(solid), ++added;
        }
    ++g.sections;
    static const bool log = [] { const char *v = std::getenv("NFS_PREFETCH_LOG"); return v && *v == '1'; }();
    if (log)
        std::fprintf(stderr, "[prefetch] frame %llu: section %d (header %08X): %d scenery infos, %u new solids queued (%zu waiting)\n",
                     static_cast<unsigned long long>(ps2::frame_count()), guest::rd<std::int32_t>(header + 0x08), header, count, added, g.solids.size() + g.later.size());
}

void queue_solid(std::uint32_t solid) {
    prepare_mesh(solid);
    ++g.solids_total;
    const guest::eSolid s{solid};
    const guest::eTextureTable textures = s.pTextureTable();
    const int n = s.NumTextureTableEntries();
    if (!in_ram(textures.a) || n <= 0 || n > 256) return;
    for (int t = 0; t < n; ++t) {
        const guest::TextureInfo info = guest::eTextureTable{textures.a + static_cast<std::uint32_t>(t) * guest::eTextureTable::kSize}.pTextureInfo();
        if (!in_ram(info.a)) continue;
        prepare_texture(info.a);
        ++g.textures_total;
    }
}

}  // namespace

void prefetch_sections() {
    if (!enabled() || !assets_off_thread()) return;
    std::uint32_t fresh[kSections];
    std::uint32_t n = 0;
    for (std::uint32_t i = 0; i < kSections; ++i) {
        const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
        if (!in_ram(header)) continue;
        const std::uint64_t key = static_cast<std::uint64_t>(guest::rd<std::uint32_t>(header + 0x14)) << 32 |
                                  static_cast<std::uint32_t>(guest::rd<std::int32_t>(header + 0x18)) ^ (static_cast<std::uint32_t>(guest::rd<std::int32_t>(header + 0x08)) << 16);
        auto [it, added] = g.seen.emplace(header, key);
        if (!added && it->second == key) continue;
        it->second = key;
        fresh[n++] = header;
    }
    const std::uint64_t now = ps2::frame_count();
    if (n > kBulk || g.first) {  // a bulk load (race start, reset): slowly, later
        g.first = false;
        if (n) {
            g.later.clear();
            for (std::uint32_t k = 0; k < n; ++k) queue_section(fresh[k], g.later);
            g.bulk_from = now + kBulkDelay;
        }
    } else {
        for (std::uint32_t k = 0; k < n; ++k) queue_section(fresh[k], g.solids);
    }
    if (g.solids.empty() && (g.later.empty() || now < g.bulk_from)) return;
#ifdef NFS_RUST_ASSETS_BUILT
    if (nfs_assets_waiting() >= kQueueShort) return;  // the crate is busy (with draws' own work first): later
#endif
    for (int k = 0; k < kPerTick; ++k) {
        std::deque<std::uint32_t> &q = !g.solids.empty() ? g.solids : g.later;
        if (q.empty() || (&q == &g.later && now < g.bulk_from)) break;
        queue_solid(q.front());
        q.pop_front();
    }
}

}  // namespace native::port
