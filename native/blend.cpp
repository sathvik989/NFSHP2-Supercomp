// Blending inputs (blend.hpp, H17).

#include "blend.hpp"

#include "gpu_renderer.hpp"
#include "model_job.hpp"

#include "ps2/system.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace native::blend {

namespace {

using Mat = std::array<float, 16>;

// A rigid transform (rows 0-2 basis, row 3 the translation: row-vector convention) between a (t = 0) and b (t = 1):
// each basis row's length (scale) and the translation interpolated linearly, the rotation by quaternion slerp. t >= 1
// gives b itself (the bytes), t <= 0 a.
struct Quat {
    double w, x, y, z;
};
Quat to_quat(const double r[3][3]) {
    const double trace = r[0][0] + r[1][1] + r[2][2];
    Quat q;
    if (trace > 0) {
        const double s = std::sqrt(trace + 1.0) * 2;
        q = {0.25 * s, (r[1][2] - r[2][1]) / s, (r[2][0] - r[0][2]) / s, (r[0][1] - r[1][0]) / s};
    } else if (r[0][0] > r[1][1] && r[0][0] > r[2][2]) {
        const double s = std::sqrt(1.0 + r[0][0] - r[1][1] - r[2][2]) * 2;
        q = {(r[1][2] - r[2][1]) / s, 0.25 * s, (r[1][0] + r[0][1]) / s, (r[2][0] + r[0][2]) / s};
    } else if (r[1][1] > r[2][2]) {
        const double s = std::sqrt(1.0 + r[1][1] - r[0][0] - r[2][2]) * 2;
        q = {(r[2][0] - r[0][2]) / s, (r[1][0] + r[0][1]) / s, 0.25 * s, (r[2][1] + r[1][2]) / s};
    } else {
        const double s = std::sqrt(1.0 + r[2][2] - r[0][0] - r[1][1]) * 2;
        q = {(r[0][1] - r[1][0]) / s, (r[2][0] + r[0][2]) / s, (r[2][1] + r[1][2]) / s, 0.25 * s};
    }
    return q;
}
void from_quat(const Quat &q, double r[3][3]) {
    const double w = q.w, x = q.x, y = q.y, z = q.z;
    r[0][0] = 1 - 2 * (y * y + z * z), r[0][1] = 2 * (x * y + w * z), r[0][2] = 2 * (x * z - w * y);
    r[1][0] = 2 * (x * y - w * z), r[1][1] = 1 - 2 * (x * x + z * z), r[1][2] = 2 * (y * z + w * x);
    r[2][0] = 2 * (x * z + w * y), r[2][1] = 2 * (y * z - w * x), r[2][2] = 1 - 2 * (x * x + y * y);
}
Quat slerp(Quat a, Quat b, double t) {
    double d = a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
    if (d < 0) b = {-b.w, -b.x, -b.y, -b.z}, d = -d;
    double ka = 1 - t, kb = t;
    if (d < 0.9995) {
        const double angle = std::acos(std::min(d, 1.0)), s = std::sin(angle);
        ka = std::sin((1 - t) * angle) / s, kb = std::sin(t * angle) / s;
    }
    Quat q{a.w * ka + b.w * kb, a.x * ka + b.x * kb, a.y * ka + b.y * kb, a.z * ka + b.z * kb};
    const double n = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
    return n > 0 ? Quat{q.w / n, q.x / n, q.y / n, q.z / n} : a;
}

Mat rigid(const Mat &a, const Mat &b, float t) {
    if (t >= 1.0f) return b;
    if (t <= 0.0f) return a;
    double ra[3][3], rb[3][3], sa[3], sb[3];
    for (int i = 0; i < 3; ++i) {
        sa[i] = std::sqrt(double(a[4 * i]) * a[4 * i] + double(a[4 * i + 1]) * a[4 * i + 1] + double(a[4 * i + 2]) * a[4 * i + 2]);
        sb[i] = std::sqrt(double(b[4 * i]) * b[4 * i] + double(b[4 * i + 1]) * b[4 * i + 1] + double(b[4 * i + 2]) * b[4 * i + 2]);
        for (int j = 0; j < 3; ++j) {
            ra[i][j] = sa[i] > 0 ? a[4 * i + j] / sa[i] : (i == j);
            rb[i][j] = sb[i] > 0 ? b[4 * i + j] / sb[i] : (i == j);
        }
    }
    // a quaternion holds a proper rotation only: mirrored (det < 0) or sheared bases (scenery is often placed mirrored)
    // blend element by element instead; an unmoved object (static scenery) stays exactly as it is
    if (a == b) return b;
    const auto proper = [](const double m[3][3]) {
        double d = 0, e = 0;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) d += std::fabs(m[i][0] * m[j][0] + m[i][1] * m[j][1] + m[i][2] * m[j][2] - (i == j));
        e = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
            m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        return d < 1e-3 && e > 0;
    };
    if (!proper(ra) || !proper(rb)) {
        Mat m{};
        for (int k = 0; k < 16; ++k) m[k] = a[k] + (b[k] - a[k]) * t;
        return m;
    }
    double r[3][3];
    from_quat(slerp(to_quat(ra), to_quat(rb), t), r);
    Mat m{};
    for (int i = 0; i < 3; ++i) {
        const double s = sa[i] + (sb[i] - sa[i]) * t;
        for (int j = 0; j < 3; ++j) m[4 * i + j] = static_cast<float>(r[i][j] * s);
        m[4 * i + 3] = a[4 * i + 3] + (b[4 * i + 3] - a[4 * i + 3]) * t;  // the w column (0 for these)
    }
    for (int j = 0; j < 4; ++j) m[12 + j] = a[12 + j] + (b[12 + j] - a[12 + j]) * t;
    return m;
}

bool invert(const Mat &m, double out[16]) {  // general 4x4 inverse, in double
    double a[16];
    for (int i = 0; i < 16; ++i) a[i] = m[i];
    double inv[16];
    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    const double det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (std::fabs(det) < 1e-30) return false;
    for (int i = 0; i < 16; ++i) out[i] = inv[i] / det;
    return true;
}

Mat to_mat(const double *m) {
    Mat r{};
    for (int i = 0; i < 16; ++i) r[i] = static_cast<float>(m[i]);
    return r;
}
void mul_d(const double *a, const double *b, double *r) {
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
}

// The view's world -> X (screen or clip) at t: the camera's pose (view -> world, the inverse of world -> view) blended
// rigidly, this tick's view -> X kept. t >= 1: this tick's matrix itself.
// (H143) prev_world_x: the same matrix of the tick before - its view -> X part (the projection: the field of view, which
// the trackside replay cameras change every tick as they zoom, and the game's own cameras with speed) is blended too.
// Without it a zooming camera's in-between pictures had the tick's zoom on the blended pose: at alpha 0 the car was
// 85 px (of 3840) off the tick before's picture and a different size. All zeros (not kept for this draw): the tick's.
Mat camera(const BlendInfo &b, const Mat &world_x, const Mat &prev_world_x, float t) {
    if (t >= 1.0f) return world_x;
    double pose[16], prev_pose[16];
    if (!invert(b.world_view, pose) || !invert(b.prev_world_view, prev_pose)) return world_x;
    // a camera cut (look back, another camera, a replay angle) is not blended: more than 5 m or 30 degrees in a tick
    // (H22: the alpha-0 check saw matrix changes of thousands)
    const double dx = pose[12] - prev_pose[12], dy = pose[13] - prev_pose[13], dz = pose[14] - prev_pose[14];
    const auto norm = [](const double *r) { return std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]); };
    const double nf = norm(pose + 8) * norm(prev_pose + 8);
    const double facing = nf > 0 ? (pose[8] * prev_pose[8] + pose[9] * prev_pose[9] + pose[10] * prev_pose[10]) / nf : 1.0;
    if (dx * dx + dy * dy + dz * dz > 25.0 || facing < 0.866) return world_x;
    double view_x[16], wx[16];  // view -> X = pose x world -> X
    for (int i = 0; i < 16; ++i) wx[i] = world_x[i];
    mul_d(pose, wx, view_x);
    bool have_prev = false;
    for (int i = 0; i < 16; ++i) have_prev |= prev_world_x[i] != 0.0f;
    if (have_prev) {
        double pwx[16], prev_view_x[16];
        for (int i = 0; i < 16; ++i) pwx[i] = prev_world_x[i];
        mul_d(prev_pose, pwx, prev_view_x);
        for (int i = 0; i < 16; ++i) view_x[i] = prev_view_x[i] + (view_x[i] - prev_view_x[i]) * static_cast<double>(t);
    }
    const Mat blended = rigid(to_mat(prev_pose), to_mat(pose), t);
    double world_view[16];
    if (!invert(blended, world_view)) return world_x;
    double r[16];
    mul_d(world_view, view_x, r);
    return to_mat(r);
}

bool transforms(const BlendInfo &b, float alpha, bool skinned, BlendedTransforms &out) {
    if (b.screen_quads) return false;  // (particle_screens)
    const bool now = alpha >= 1.0f;
    if (!now && !(b.ready.load(std::memory_order_acquire) && b.paired)) return false;
    const Mat model = now ? b.matrix : rigid(b.prev_matrix, b.matrix, alpha);
    out.local_screen = mat_mul(model, camera(b, b.world_screen, b.prev_world_screen, alpha));
    out.local_clip = b.packs ? mat_mul(model, camera(b, b.world_clip, b.prev_world_clip, alpha)) : out.local_screen;
    out.bones = b.bones;
    if (skinned && !now && b.prev_bones.size() == b.bones.size())
        for (std::size_t i = 0; i < b.bones.size(); ++i) out.bones[i] = rigid(b.prev_bones[i], b.bones[i], alpha);
    return true;
}

float alpha_switch() {
    static const float value = [] {
        const char *v = std::getenv("NFS_BLEND_CHECK");
        return v ? static_cast<float>(std::atof(v)) : 0.0f;
    }();
    return value;
}

std::atomic<std::uint64_t> g_checked{0}, g_mismatched{0};
struct Moves {
    float half = 0, full = 0;
};
Moves g_moves[2];  // rigid, skinned (EE thread)
std::uint64_t g_paired = 0;
std::chrono::steady_clock::time_point g_second = std::chrono::steady_clock::now();

}

float check_alpha() { return alpha_switch(); }

std::array<float, 16> rigid_blend(const std::array<float, 16> &a, const std::array<float, 16> &b, float t) { return rigid(a, b, t); }

bool blended_transforms(const GpuDraw &draw, float alpha, BlendedTransforms &out) {
    if (!draw.blend_info) return false;
    return transforms(*draw.blend_info, std::clamp(alpha, 0.0f, 1.0f), !draw.bones.empty(), out);
}

bool particle_screens(const BlendInfo &b, float alpha, std::vector<std::array<float, 4>> &out) {
    out.clear();
    if (!b.screen_quads || !b.particles || alpha >= 1.0f || !(b.ready.load(std::memory_order_acquire) && b.paired)) return false;
    const float t = std::clamp(alpha, 0.0f, 1.0f);
    const Mat &now = b.world_screen, at = camera(b, b.world_screen, b.prev_world_screen, t);
    const auto project = [](const Mat &m, float x, float y, float z, float &sx, float &sy) {  // row vector (x y z 1) x m
        const float w = x * m[3] + y * m[7] + z * m[11] + m[15];
        if (!(w > 1e-6f)) return false;
        sx = (x * m[0] + y * m[4] + z * m[8] + m[12]) / w, sy = (x * m[1] + y * m[5] + z * m[9] + m[13]) / w;
        return true;
    };
    const float nan = std::numeric_limits<float>::quiet_NaN();
    out.reserve(b.particles->size());
    for (const auto &p : *b.particles) {
        std::array<float, 4> s{nan, nan, nan, nan};
        float bx = p[3] + (p[0] - p[3]) * t, by = p[4] + (p[1] - p[4]) * t, bz = p[5] + (p[2] - p[5]) * t;
        if (!project(now, p[0], p[1], p[2], s[0], s[1]) || !project(at, bx, by, bz, s[2], s[3])) s = {nan, nan, nan, nan};
        out.push_back(s);
    }
    return true;
}

bool blended_transforms(const BlendInfo &info, bool skinned, float alpha, BlendedTransforms &out) {
    return transforms(info, std::clamp(alpha, 0.0f, 1.0f), skinned, out);
}

void check_built(const GpuDraw &draw) {
    if (alpha_switch() != 1.0f || !draw.blend_info) return;
    BlendedTransforms t;
    blended_transforms(draw, 1.0f, t);
    g_checked.fetch_add(1, std::memory_order_relaxed);
    const bool same = std::memcmp(t.local_screen.data(), draw.local_screen.data(), 64) == 0 &&
                      std::memcmp(t.local_clip.data(), draw.local_clip.data(), 64) == 0 && t.bones.size() == draw.bones.size() &&
                      (t.bones.empty() || std::memcmp(t.bones.data(), draw.bones.data(), t.bones.size() * 64) == 0);
    if (!same) g_mismatched.fetch_add(1, std::memory_order_relaxed);
}

void check_paired(const BlendInfo &info, bool skinned) {
    const float alpha = alpha_switch();
    if (alpha <= 0.0f || alpha >= 1.0f || !info.paired) return;
    ++g_paired;
    BlendedTransforms at, zero, one;
    if (!transforms(info, alpha, skinned, at) || !transforms(info, 0.0f, skinned, zero) || !transforms(info, 1.0f, skinned, one)) return;
    // the model's origin in GS screen pixels (local_screen's row 3, divided by w)
    auto origin = [](const BlendedTransforms &x, float &sx, float &sy) {
        const float w = x.local_screen[15];
        if (!(w > 0.0f)) return false;
        sx = x.local_screen[12] / w, sy = x.local_screen[13] / w;
        return true;
    };
    float ax, ay, zx, zy, ox, oy;
    if (!origin(at, ax, ay) || !origin(zero, zx, zy) || !origin(one, ox, oy)) return;
    const float half = std::hypot(ax - ox, ay - oy), full = std::hypot(zx - ox, zy - oy);
    Moves &m = g_moves[skinned ? 1 : 0];
    if (half > m.half) m.half = half, m.full = full;
}

void frame() {
    const float alpha = alpha_switch();
    if (alpha <= 0.0f) return;
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - g_second).count() < 1.0) return;
    g_second = now;
    if (alpha >= 1.0f) {
        std::fprintf(stderr, "[blend] frame %llu: %llu model draws checked at alpha 1, %llu differ from the queued bytes\n",
                     static_cast<unsigned long long>(ps2::frame_count()), static_cast<unsigned long long>(g_checked.exchange(0)),
                     static_cast<unsigned long long>(g_mismatched.exchange(0)));
    } else {
        std::fprintf(stderr,
                     "[blend] frame %llu: %llu paired model draws at alpha %.2f; largest origin move rigid %.2f px (the full tick there %.2f), "
                     "skinned %.2f px (full %.2f)\n",
                     static_cast<unsigned long long>(ps2::frame_count()), static_cast<unsigned long long>(g_paired), alpha, g_moves[0].half,
                     g_moves[0].full, g_moves[1].half, g_moves[1].full);
        g_paired = 0;
        g_moves[0] = g_moves[1] = Moves{};
    }
}

}
