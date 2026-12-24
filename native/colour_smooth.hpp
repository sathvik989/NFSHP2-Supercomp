#pragma once
// (H157, COLOR_BAKE_SPEC.md 5; the lead: "smoothen out gradation") EA's prelit colours have 5 bits a channel: wide soft light shows as steps. Each
// point moves toward the mean of its neighbours on the same surface, never further than half a step from EA's colour: what the steps rounded
// away, nothing EA painted. Drawing only, worked out when a baked model is decoded (color_bake.cpp).
// The same surface: one model, one texture, a shared edge. A point with a triangle more than 30 degrees off its surface lies on a hard
// edge: it keeps EA's colour, so nothing crosses the edge; the points round it still see it, it belongs to their surface too. The surface's direction comes from the triangles: the file's normals are a plain "up" on most scenery (scripts/bake/scene.py),
// and the sides are not told apart (the winding does not say).
#include "solid_geometry.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace native::colour_smooth {

using Colour = std::array<float, 3>;  // (in the vertex's units: 128 = the texel's own colour, 8 = one of EA's steps)
constexpr float kHalfStep = 4.0f;
constexpr int kPasses = 8;  // (half the way to the mean each: one pass only rounds the corner of a step, the ramp needs its neighbours' too)

// the colours of the strips `use` marks, in their order, one a vertex
inline std::vector<std::vector<Colour>> smooth(const SolidMesh &mesh, const std::vector<char> &use) {
    struct Key {
        std::uint32_t x, y, z, texture, colour;
        bool operator==(const Key &) const = default;
    };
    struct Hash {
        std::size_t operator()(const Key &k) const {
            std::uint64_t h = k.x;
            for (const std::uint32_t v : {k.y, k.z, k.texture, k.colour}) h = (h ^ (h >> 29)) * 0x9E3779B97F4A7C15ull + v;
            return static_cast<std::size_t>(h ^ (h >> 32));
        }
    };
    struct Node { std::array<float, 3> p, n; Colour ea, now, sum; float weight; bool hard; };
    struct Edge { std::uint32_t a, b; float weight; };
    struct Face { std::array<std::uint32_t, 3> v; std::array<float, 3> n; float size; };
    std::size_t points = 0, triangles = 0;
    for (std::size_t s = 0; s < mesh.strips.size(); ++s)
        if (use[s]) points += mesh.strips[s].vertices.size(), triangles += mesh.strips[s].indices.size() / 3;
    // one node for the copies of a point (strips meet in them): the same place, texture and colour; they must stay one colour or a seam shows
    std::unordered_map<Key, std::uint32_t, Hash> found;
    found.reserve(points);
    std::vector<Node> nodes;
    nodes.reserve(points);
    std::vector<Face> faces;
    faces.reserve(triangles);
    std::vector<std::vector<std::uint32_t>> at(mesh.strips.size());
    for (std::size_t s = 0; s < mesh.strips.size(); ++s) {
        if (!use[s]) continue;
        const StripMesh &strip = mesh.strips[s];
        at[s].reserve(strip.vertices.size());
        for (const Vertex &v : strip.vertices) {
            Key k{0, 0, 0, strip.texture_hash, static_cast<std::uint32_t>(v.r | v.g << 8 | v.b << 16)};
            const float p[3] = {v.x + 0.0f, v.y + 0.0f, v.z + 0.0f};  // (-0 is 0)
            std::memcpy(&k.x, p, 12);
            const auto [it, fresh] = found.try_emplace(k, static_cast<std::uint32_t>(nodes.size()));
            const Colour c = {static_cast<float>(v.r), static_cast<float>(v.g), static_cast<float>(v.b)};
            if (fresh) nodes.push_back({{v.x, v.y, v.z}, {0, 0, 0}, c, c, {}, 0, false});
            at[s].push_back(it->second);
        }
        for (std::size_t i = 0; i + 2 < strip.indices.size(); i += 3) {
            Face f{{at[s][strip.indices[i]], at[s][strip.indices[i + 1]], at[s][strip.indices[i + 2]]}, {}, 0};
            const auto &a = nodes[f.v[0]].p, &b = nodes[f.v[1]].p, &c = nodes[f.v[2]].p;
            const float u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, w[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
            f.n = {u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0]};
            f.size = std::sqrt(f.n[0] * f.n[0] + f.n[1] * f.n[1] + f.n[2] * f.n[2]);
            if (!(f.size > 1e-9f)) continue;  // (a strip's empty triangle)
            faces.push_back(f);
        }
    }
    // a node's direction: its triangles' by their size, the largest first (it says which side counts as out)
    std::vector<std::uint32_t> order(faces.size());
    for (std::uint32_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::uint32_t x, std::uint32_t y) { return faces[x].size != faces[y].size ? faces[x].size > faces[y].size : x < y; });
    const auto dot = [](const std::array<float, 3> &x, const std::array<float, 3> &y) { return x[0] * y[0] + x[1] * y[1] + x[2] * y[2]; };
    for (const std::uint32_t i : order)
        for (const std::uint32_t v : faces[i].v) {
            const float side = dot(nodes[v].n, faces[i].n) >= 0 ? 1.0f : -1.0f;
            for (std::size_t k = 0; k < 3; ++k) nodes[v].n[k] += side * faces[i].n[k];
        }
    for (Node &n : nodes) n.weight = std::sqrt(dot(n.n, n.n));  // (the length, for the test below)
    std::vector<Edge> edges;
    edges.reserve(faces.size() * 3);
    for (const Face &f : faces)
        for (const std::uint32_t v : f.v)
            if (std::fabs(dot(nodes[v].n, f.n)) < 0.8660254f * nodes[v].weight * f.size) nodes[v].hard = true;
    for (const Face &f : faces) {
        for (std::size_t k = 0; k < 3; ++k) {
            const std::size_t m = (k + 1) % 3;
            if (nodes[f.v[k]].hard && nodes[f.v[m]].hard) continue;
            const Node &a = nodes[f.v[k]], &b = nodes[f.v[m]];
            const float d[3] = {a.p[0] - b.p[0], a.p[1] - b.p[1], a.p[2] - b.p[2]};
            const float far = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (far > 1e-6f) edges.push_back({f.v[k], f.v[m], 1.0f / far});  // (the nearer the more: a slope over uneven points stays a slope)
        }
    }
    for (Node &n : nodes) n.weight = 0;
    for (const Edge &e : edges) nodes[e.a].weight += e.weight, nodes[e.b].weight += e.weight;
    for (int pass = 0; pass < kPasses && !edges.empty(); ++pass) {
        for (Node &n : nodes) n.sum = {};
        for (const Edge &e : edges)
            for (std::size_t k = 0; k < 3; ++k) nodes[e.a].sum[k] += e.weight * nodes[e.b].now[k], nodes[e.b].sum[k] += e.weight * nodes[e.a].now[k];
        for (Node &n : nodes) {
            if (n.weight <= 0 || n.hard) continue;
            for (std::size_t k = 0; k < 3; ++k) n.now[k] = std::clamp(0.5f * (n.now[k] + n.sum[k] / n.weight), std::max(n.ea[k] - kHalfStep, 0.0f), n.ea[k] + kHalfStep);
        }
    }
    std::vector<std::vector<Colour>> out(mesh.strips.size());
    for (std::size_t s = 0; s < mesh.strips.size(); ++s) {
        out[s].reserve(at[s].size());
        for (const std::uint32_t n : at[s]) out[s].push_back(nodes[n].now);
    }
    return out;
}

}  // namespace native::colour_smooth
