#include "snow_roads.hpp"
#include "paths.hpp"

#include "weather.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace native::snow_roads {

namespace {

struct Line {
    std::vector<std::array<float, 2>> at;
    std::vector<float> along;
};
struct Roads {
    std::vector<Line> lines;
    std::unordered_map<std::uint32_t, std::vector<int>> pieces;
};

const Roads &roads() {
    static const Roads r = [] {
        Roads out;
        const char *dir = std::getenv("NFS_TRACK_DIR");
        const std::string path = std::string(dir && *dir ? dir : native::paths::data("track_editor")) + "/stitched/SNOW_ROADS.bin";
        std::FILE *f = std::fopen(path.c_str(), "rb");
        if (!f) return out;
        char magic[8] = {};
        std::uint32_t n = 0;
        bool ok = std::fread(magic, 1, 8, f) == 8 && std::memcmp(magic, "NFSROAD1", 8) == 0 && std::fread(&n, 4, 1, f) == 1 && n < 1000;
        for (std::uint32_t i = 0; ok && i < n; ++i) {
            std::uint32_t points = 0;
            ok = std::fread(&points, 4, 1, f) == 1 && points >= 2 && points < 100000;
            if (!ok) break;
            Line line;
            line.at.resize(points), line.along.resize(points);
            ok = std::fread(line.at.data(), 8, points, f) == points;
            for (std::uint32_t k = 1; k < points; ++k) line.along[k] = line.along[k - 1] + std::hypot(line.at[k][0] - line.at[k - 1][0], line.at[k][1] - line.at[k - 1][1]);
            out.lines.push_back(std::move(line));
        }
        ok = ok && std::fread(&n, 4, 1, f) == 1 && n < 100000;
        for (std::uint32_t i = 0; ok && i < n; ++i) {
            std::uint32_t piece[2];
            if ((ok = std::fread(piece, 4, 2, f) == 2)) out.pieces[piece[0]].push_back(static_cast<int>(piece[1]));
        }
        std::fclose(f);
        if (!ok) out = Roads{};
        std::fprintf(stderr, "[snow] %s: %zu side roads, %zu models with their pieces\n", path.c_str(), out.lines.size(), out.pieces.size());
        return out;
    }();
    return r;
}

// the nearest place on the lines: the distance across and the metres along
void place(float x, float y, float &across, float &along) {
    float best = 1e30f;
    across = along = 0.0f;
    for (const Line &l : roads().lines)
        for (std::size_t k = 0; k + 1 < l.at.size(); ++k) {
            const float dx = l.at[k + 1][0] - l.at[k][0], dy = l.at[k + 1][1] - l.at[k][1], px = x - l.at[k][0], py = y - l.at[k][1];
            const float size = std::max(dx * dx + dy * dy, 1e-9f), t = std::clamp((px * dx + py * dy) / size, 0.0f, 1.0f);
            const float ex = px - t * dx, ey = py - t * dy, d = ex * ex + ey * ey;
            if (d >= best) continue;
            best = d;
            across = std::sqrt(d);
            along = l.along[k] + t * std::sqrt(size);
        }
}

}  // namespace

bool has(std::uint32_t name_hash) { return native::weather::surface("ST_ROAD") != native::weather::kNone && roads().pieces.count(name_hash) != 0; }

bool laid(std::uint32_t name_hash, int strip) {
    const auto it = roads().pieces.find(name_hash);
    return it != roads().pieces.end() && std::find(it->second.begin(), it->second.end(), strip) != it->second.end();
}

void apply(SolidMesh &mesh) {
    for (StripMesh &s : mesh.strips) {
        if (!laid(mesh.name_hash, s.entry)) continue;
        const std::size_t whole = s.indices.size();
        std::vector<std::uint16_t> todo = s.indices, done;
        std::map<std::pair<std::uint16_t, std::uint16_t>, std::uint16_t> middles;
        while (todo.size() >= 3) {
            std::uint16_t t[3];
            for (int k = 2; k >= 0; --k) t[k] = todo.back(), todo.pop_back();
            int longest = 0;
            float size = 0.0f;
            for (int k = 0; k < 3; ++k) {
                const Vertex &a = s.vertices[t[k]], &b = s.vertices[t[(k + 1) % 3]];
                const float d = std::hypot(a.x - b.x, a.y - b.y, a.z - b.z);
                if (d > size) size = d, longest = k;
            }
            if (size <= 1.6f || s.vertices.size() >= 60000) {
                done.insert(done.end(), t, t + 3);
                continue;
            }
            const std::uint16_t a = t[longest], b = t[(longest + 1) % 3], c = t[(longest + 2) % 3];
            const auto [it, fresh] = middles.try_emplace(std::minmax(a, b), static_cast<std::uint16_t>(s.vertices.size()));
            if (fresh) {
                const Vertex &p = s.vertices[a], &q = s.vertices[b];
                Vertex m = p;
                m.x = (p.x + q.x) * 0.5f, m.y = (p.y + q.y) * 0.5f, m.z = (p.z + q.z) * 0.5f;
                m.r = static_cast<std::uint8_t>((p.r + q.r + 1) / 2), m.g = static_cast<std::uint8_t>((p.g + q.g + 1) / 2);
                m.b = static_cast<std::uint8_t>((p.b + q.b + 1) / 2), m.a = static_cast<std::uint8_t>((p.a + q.a + 1) / 2);
                s.vertices.push_back(m);
            }
            const std::uint16_t m = it->second;
            for (const std::uint16_t i : {a, m, c, m, b, c}) todo.push_back(i);
        }
        for (Vertex &v : s.vertices) {
            float across, along;
            place(v.x, v.y, across, along);
            v.s = std::max(0.5f - std::fabs(across) / 8.0f, 0.012f), v.t = along / 10.0f;  // (the texture's halves are alike: no seam past a line's end)
        }
        s.indices = std::move(done);
        mesh.triangles += (s.indices.size() - whole) / 3;
    }
}

}  // namespace native::snow_roads
