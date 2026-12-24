#include "solid_geometry.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>

namespace native {

namespace {

struct Unpack {
    int vn = 0, vl = 0, count = 0;
    std::uint32_t data = 0, bytes = 0;  // guest address and size of the payload
};

// VIF UNPACKs of one strip by VU1 address (vif_unpacks in scripts/nfs_models.py).
std::map<int, Unpack> unpacks(std::uint32_t pos, std::uint32_t end) {
    std::map<int, Unpack> out;
    while (pos < end) {
        const std::uint32_t w = guest::rd<std::uint32_t>(pos);
        pos += 4;
        const std::uint32_t cmd = w >> 24, num = (w >> 16) & 0xFF, imm = w & 0xFFFF, c = cmd & 0x7F;
        if (c >= 0x60) {
            const int vn = static_cast<int>((c >> 2) & 3), vl = static_cast<int>(c & 3), n = num ? static_cast<int>(num) : 256;
            const std::uint32_t size = vl < 3 ? static_cast<std::uint32_t>(((vn + 1) * (32 >> vl) * n + 31) / 32 * 4)
                                              : static_cast<std::uint32_t>((2 * n + 3) & ~3);
            out[static_cast<int>(imm & 0x3FF)] = Unpack{vn, vl, n, pos, size};
            pos += size;
        } else if (c == 0x50 || c == 0x51) {
            pos += imm * 16;
        } else if (c == 0x20) {
            pos += 4;
        } else if (c == 0x30 || c == 0x31) {
            pos += 16;
        }
    }
    return out;
}

// GS ADC per vertex: the ADC qword seeds the VU random register R before group-slots 1/5/9 of a 12-slot unrolled
// table entered at slot 13-groups; each vertex steps R, ADC = bit 15. The pipelined loop steps 7 times in its first
// call and 4 after (vu/vu1.lst, routine 0xce0 and loop 0x11e0).
std::vector<bool> adc_flags(const std::array<std::uint32_t, 4> &seed, int nv) {
    constexpr std::uint32_t kMask = (1u << 23) - 1;
    const auto rnext = [](std::uint32_t r) { return ((r << 1) | (((r >> 4) ^ (r >> 22)) & 1u)) & kMask; };
    const int groups = (nv + 3) / 4;
    std::uint32_t r = seed[0] & kMask;
    std::vector<bool> out;
    for (int call = 0; call < groups; ++call) {
        const int slot = 13 - groups + call;
        if (slot == 1) r = seed[0] & kMask;
        else if (slot == 5) r = seed[2] & kMask;
        else if (slot == 9) r = seed[3] & kMask;
        for (int k = 0; k < (call == 0 ? 7 : 4); ++k) {
            r = rnext(r);
            out.push_back((r >> 15) & 1u);
        }
    }
    out.resize(static_cast<std::size_t>(nv));
    return out;
}

// x4 y4 z4 per full group of 4, then x[r] y[r] z[r] for the tail (eStripDataE::GetElementXYZ).
template <typename T>
std::array<T, 3> soa3(const std::vector<T> &v, int nv, int k) {
    const int full = nv / 4, rem = nv % 4;
    if (k < full * 4) {
        const int b = (k / 4) * 12, j = k % 4;
        return {v[b + j], v[b + 4 + j], v[b + 8 + j]};
    }
    const int b = full * 12, j = k - full * 4;
    return {v[b + j], v[b + rem + j], v[b + 2 * rem + j]};
}

}

void set_bounds(SolidMesh &mesh) {  // (H142: a car body's size, for its snow line)
    if (mesh.strips.empty()) return;
    for (int i = 0; i < 3; ++i) mesh.bmin[i] = 1e30f, mesh.bmax[i] = -1e30f;
    for (const StripMesh &strip : mesh.strips)
        for (const Vertex &v : strip.vertices) {
            const float q[3] = {v.x, v.y, v.z};
            for (int i = 0; i < 3; ++i) mesh.bmin[i] = std::min(mesh.bmin[i], q[i]), mesh.bmax[i] = std::max(mesh.bmax[i], q[i]);
        }
    if (mesh.bmin[0] > mesh.bmax[0])
        for (int i = 0; i < 3; ++i) mesh.bmin[i] = mesh.bmax[i] = 0.0f;
}

SolidMesh decode_solid(guest::eSolid solid) {
    SolidMesh mesh;
    mesh.solid = solid.a;
    mesh.name_hash = solid.NameHash();
    const guest::eStripEntry table = solid.StripEntryTable();
    const guest::eTextureTable textures = solid.pTextureTable();
    const int nstrips = solid.NumStrips(), ntex = solid.NumTextureTableEntries();
    if (!table || nstrips <= 0 || nstrips > 4096) return mesh;
    for (int i = 0; i < nstrips; ++i) {
        const guest::eStripEntry e{table.a + static_cast<std::uint32_t>(i) * guest::eStripEntry::kSize};
        const std::uint32_t data = e.Data(), qwords = e.DataQWordSize();
        if (!data || !qwords) continue;
        const auto blocks = unpacks(data, data + qwords * 16u);
        if (!blocks.count(0) || !blocks.count(1)) continue;
        const int nv = guest::rd<std::uint8_t>(blocks.at(0).data);
        if (nv < 3) continue;

        // positions: all UNPACKs between VU addresses 2 and 31, in address order
        std::vector<float> xyz;
        for (const auto &[addr, u] : blocks)
            if (addr >= 2 && addr < 32)
                for (std::uint32_t o = 0; o + 4 <= u.bytes; o += 4) xyz.push_back(guest::rd<float>(u.data + o));
        if (static_cast<int>(xyz.size()) < nv * 3) continue;
        std::vector<float> st;
        if (blocks.count(32))
            for (std::uint32_t o = 0; o + 4 <= blocks.at(32).bytes; o += 4) st.push_back(guest::rd<float>(blocks.at(32).data + o));
        // an odd strip's last vertex: its (s, t) in its own V2 UNPACK at the VU address after the pairs (32 + nv / 2), not in
        // the pairs' block (2026-11-26, the lead's Corvette nose badge: read as (0, 0) before, so every odd strip's last
        // vertex took the texture's corner texel - streaks on every model drawn natively; the PS2's VU1 reads it right)
        float tail_st_v[2] = {0.0f, 0.0f};
        const float *tail_st = nullptr;
        if (nv % 2) {
            const auto it = blocks.find(32 + nv / 2);
            if (it != blocks.end() && it->second.bytes >= 8) {
                tail_st_v[0] = guest::rd<float>(it->second.data), tail_st_v[1] = guest::rd<float>(it->second.data + 4);
                tail_st = tail_st_v;
            }
        }
        std::vector<std::int8_t> nrm;
        if (blocks.count(92))
            for (std::uint32_t o = 0; o < blocks.at(92).bytes; ++o) nrm.push_back(guest::rd<std::int8_t>(blocks.at(92).data + o));
        const std::array<std::uint32_t, 4> seed = {guest::rd<std::uint32_t>(blocks.at(1).data), guest::rd<std::uint32_t>(blocks.at(1).data + 4),
                                                   guest::rd<std::uint32_t>(blocks.at(1).data + 8), guest::rd<std::uint32_t>(blocks.at(1).data + 12)};

        StripMesh sm;
        sm.entry = i;
        const int tex = e.TextureNumber(0);
        if (tex >= 0 && tex < ntex && textures) {
            const guest::eTextureTable entry{textures.a + static_cast<std::uint32_t>(tex) * guest::eTextureTable::kSize};
            sm.texture_hash = entry.NameHash();
            sm.texture_info = entry.pTextureInfo().a;
        }
        sm.vertices.resize(static_cast<std::size_t>(nv));
        for (int k = 0; k < nv; ++k) {
            Vertex &v = sm.vertices[k];
            const auto p = soa3(xyz, nv, k);
            v.x = p[0], v.y = p[1], v.z = p[2];
            // DoBlendingOnStrip (0x0010DB40): bone A = bits(x) & 0xFF, bone B = bits(y) & 0xFF, weight = bits(z) & 0xFF;
            // fBlendVertex uses A alone at weight 0, B alone at weight 1, both otherwise
            std::uint32_t bits[3];
            std::memcpy(bits, p.data(), sizeof bits);
            const std::uint32_t a = bits[0] & 0xFFu, b = bits[1] & 0xFFu, w = bits[2] & 0xFFu;
            v.bones = a | b << 8 | w << 16;
            if (w != 1) mesh.max_bone = std::max(mesh.max_bone, static_cast<int>(a));
            if (w != 0) mesh.max_bone = std::max(mesh.max_bone, static_cast<int>(b));
            // eStripDataE::GetElementST0: per vertex pair (s0, t0, t1, s1); an odd tail vertex in its own block (above)
            const int q = (k >> 1) * 4;
            if (k < (nv >> 1) << 1) {
                if (q + 3 < static_cast<int>(st.size())) {
                    v.s = (k & 1) ? st[q + 3] : st[q];
                    v.t = (k & 1) ? st[q + 2] : st[q + 1];
                }
            } else if (tail_st) {
                v.s = tail_st[0];
                v.t = tail_st[1];
            } else if (q + 2 < static_cast<int>(st.size())) {
                v.s = st[q + 1];
                v.t = st[q + 2];
            }
            std::uint16_t c = 0xFFFF;
            if (blocks.count(52) && blocks.at(52).bytes >= static_cast<std::uint32_t>(2 * nv))
                c = guest::rd<std::uint16_t>(blocks.at(52).data + static_cast<std::uint32_t>(2 * k));
            v.r = static_cast<std::uint8_t>((c & 31) * 8), v.g = static_cast<std::uint8_t>(((c >> 5) & 31) * 8);
            v.b = static_cast<std::uint8_t>(((c >> 10) & 31) * 8), v.a = (c & 0x8000) ? 0x80 : 0;  // VIF V4-5 unpack: alpha bit -> 0x80 (1.0 on the GS)
            // normals are x4 y4 z4 per group of 4 like positions, but the last group is padded to 4 as well (VU1
            // 0x15A0 reads them a whole group at a time), unlike the positions' compact tail
            if (static_cast<int>(nrm.size()) >= (nv + 3) / 4 * 12) {
                const std::array<std::int8_t, 3> n = {nrm[(k / 4) * 12 + k % 4], nrm[(k / 4) * 12 + 4 + k % 4], nrm[(k / 4) * 12 + 8 + k % 4]};
                v.nx = n[0], v.ny = n[1], v.nz = n[2];
            }
        }
        const std::vector<bool> adc = adc_flags(seed, nv);
        int start = 0;
        for (int k = 0; k < nv; ++k) {
            if (adc[k] && (k == 0 || !adc[k - 1])) start = k;
            if (k >= 2 && !adc[k]) {
                const bool even = (k - start) % 2 == 0;
                sm.indices.push_back(static_cast<std::uint16_t>(even ? k - 2 : k - 1));
                sm.indices.push_back(static_cast<std::uint16_t>(even ? k - 1 : k - 2));
                sm.indices.push_back(static_cast<std::uint16_t>(k));
            }
        }
        mesh.triangles += sm.indices.size() / 3;
        mesh.strips.push_back(std::move(sm));
    }
    set_bounds(mesh);
    return mesh;
}

}
