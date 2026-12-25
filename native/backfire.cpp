// Gran Turismo 4's afterfire (backfire.hpp). Its rules: GT4-revisited docs/formats/model.md "The exhaust's flame", sound.md "The afterfire".

#include "backfire.hpp"

#include "audio/native_audio.hpp"
#include "car_classes.hpp"
#include "game/game.hpp"
#include "ghost.hpp"
#include "gt3_body.hpp"
#include "modern_mode.hpp"
#include "paths.hpp"
#include "players.hpp"
#include "compose.hpp"

#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <string>

namespace native::backfire {

namespace {

// the release's Car and CarRenderInfo
constexpr std::uint32_t kCarInfo = 0xCu, kCarOrigin = 0x50u /* on the road, the car models' own */, kCarRows = 0x90u, kCarGear = 0x3C8u, kCarRPM = 0x3D0u, kCarDriver = 0x2Cu,
                        kCarRender = 0x4B0u, kInfoType = 0x534u;
// CarRenderInfo's lists of effect positions, 8 bytes a CarEffectPosition; CARFXPOS_EXHAUST 10 (Car::TriggerEffect: the nitro's XEM_Nitro_FlameA). A node: +0
// next, +4 x forward, y left, z up
constexpr std::uint32_t kExhaustList = 0x448u + 8u * 10u;
// its emitters by CarEffect, CARFX_NITRO 10: AcidEmitter +0x1C its data, +0x14 the texture
constexpr std::uint32_t kNitroEmitters = 0x378u + 8u * 10u;
constexpr std::uint32_t kDriverThrottle = 0x214u /* the pedal: the car's own throttle is cut by the clutch in a change */, kInfoMaxRPM = 0x2B8u;
constexpr int kFirstGear = 2;  // (0 reverse, 1 neutral)
constexpr float kStep = 1.0f / 60.0f;
constexpr float kFlat = 0.9f;  // GT4's: a gear change at over 90 % throttle
// (the lead, 2026-12-20: "there should also be a downshift flame, a flame on off throttle after 77% max rpm")
// (the lead, 2026-12-25: "backfire should place on every gear change and off throttle when rpm is 70% of SHIFT POINT RPM") 70 % of the shift point,
// and every one fires (the class only says whether the car backfires at all)
constexpr float kLiftRPM = 0.70f, kBurbleRPM = 0.5f, kDownRPM = 0.5f /* (a downshift: the engine turning, not the car rolling to a stop) */;

float ldf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }
float env(const char *name, float dflt) { const char *e = std::getenv(name); return e ? static_cast<float>(std::atof(e)) : dflt; }

struct Model {  // the flame, the glow
    std::uint32_t points = 0, triangles = 0, width = 0, height = 0;
    std::vector<std::uint16_t> index;
    float shown[12] = {};       // how much light each key shape shows: its area x its picture's brightness, the most 1
    std::vector<float> vertex;  // 12 key shapes (6 frames of two) x points x (x y z u v)
    TextureRef texture;
};
struct Sound {
    std::uint32_t rate = 0;
    std::vector<float> pcm;
};
struct Files {
    bool ok = false;
    Model model[2];
    Sound sound[2];
    Sound played[2];  // the lead's two (2026-12-25: the 45 % mix ditched - "lets ditch the 45 percent one")
    Sound burble[2];  // the first and the mild mix, short and soft (burbles)
    bool finished = false;  // the played and burble sounds came made in the file (the installer's), not mixed here
};

// (the lead, 2026-12-20, by ear) GT4's first sound alone (its second was "the one that was annoying"), and with the second's crack on it, its tail faded
// away: at 30 % (and at 45 % until 2026-12-25)
void mixes(Files &f) {
    const Sound &a = f.sound[0], &b = f.sound[1];
    const float share[2] = {0.0f, 0.3f}, step = static_cast<float>(b.rate) / static_cast<float>(a.rate);
    for (int k = 0; k < 2; ++k) {
        Sound &o = f.played[k];
        o = a;
        if (share[k] <= 0) continue;
        o.pcm.resize(std::max(a.pcm.size(), static_cast<std::size_t>(static_cast<float>(b.pcm.size()) / step)), 0.0f);
        for (std::size_t i = 0; i < o.pcm.size(); ++i) {
            const float at = static_cast<float>(i) * step, part = at - std::floor(at);
            const std::size_t j = static_cast<std::size_t>(at);
            if (j + 1 >= b.pcm.size()) break;
            o.pcm[i] += share[k] * std::exp(-static_cast<float>(i) / static_cast<float>(a.rate) / 0.18f) * (b.pcm[j] + (b.pcm[j + 1] - b.pcm[j]) * part);
        }
    }
}

// (the lead, 2026-12-20: "nice smooth burbles with 1 and the mild 1 mix", "on throttle off only") each a short soft pop: eased in over 4 ms, its top rolled
// off at about 1.4 kHz, gone in some 0.3 s
void burbles(Files &f) {
    for (int k = 0; k < 2; ++k) {
        const Sound &a = f.played[k];
        Sound &o = f.burble[k];
        o.rate = a.rate;
        const float rate = static_cast<float>(a.rate), keep = std::exp(-6.2831853f * 1400.0f / rate);
        float low = 0, low2 = 0;
        for (std::size_t i = 0; i < a.pcm.size() && static_cast<float>(i) < 0.45f * rate; ++i) {
            const float t = static_cast<float>(i) / rate;
            low = a.pcm[i] + (low - a.pcm[i]) * keep, low2 = low + (low2 - low) * keep;
            o.pcm.push_back(low2 * std::min(1.0f, t / 0.004f) * std::exp(-t / 0.09f) * std::min(1.0f, (0.45f - t) / 0.05f));
        }
        float peak = 0;  // (the filter took most of its height: back to the backfires' own)
        for (const float v : o.pcm) peak = std::max(peak, std::fabs(v));
        for (float &v : o.pcm) v *= peak > 0 ? 0.95f / peak : 1.0f;
        if (std::getenv("NFS_BACKFIRE_LOG")) std::fprintf(stderr, "[backfire] burble %d: its peak was %.2f\n", k + 1, peak);
    }
}

// (the lead, 2026-12-25: "more THUMP than THAMP ... deeper", by ear of three tries: "A for the 30% and B for the other one") GT4's own sound 15 %
// lower with its bright top rolled off above 2.5 kHz (B), the 30 % mix 15 % lower (A); each back to its own peak. The burbles are made before
// this, from the sounds as they were (the lead liked them)
void deepen(Files &f) {
    for (int k = 0; k < 2; ++k) {
        Sound &o = f.played[k];
        if (o.pcm.size() < 2 || !o.rate) continue;
        float peak = 0;
        for (const float v : o.pcm) peak = std::max(peak, std::fabs(v));
        constexpr float kLower = 0.85f;  // (played this much as fast: lower and a little longer)
        std::vector<float> out(static_cast<std::size_t>(static_cast<float>(o.pcm.size()) / kLower));
        for (std::size_t i = 0; i < out.size(); ++i) {
            const float at = static_cast<float>(i) * kLower;
            const std::size_t j = std::min(o.pcm.size() - 2, static_cast<std::size_t>(at));
            out[i] = o.pcm[j] + (o.pcm[j + 1] - o.pcm[j]) * (at - static_cast<float>(j));
        }
        if (k == 0) {  // (B) two poles at 2.5 kHz
            const float keep = std::exp(-6.2831853f * 2500.0f / static_cast<float>(o.rate));
            float a = 0, b = 0;
            for (float &v : out) a = v + (a - v) * keep, b = a + (b - a) * keep, v = b;
        }
        float now = 0;
        for (const float v : out) now = std::max(now, std::fabs(v));
        if (now > 0) for (float &v : out) v *= peak / now;
        o.pcm = std::move(out);
    }
}

bool load(Files &f) {
    const std::string path = native::paths::exports() + "backfire/afterfire.bin";
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    const auto get = [&](void *to, std::size_t n) { return std::fread(to, 1, n, file) == n; };
    char magic[8];
    bool ok = get(magic, 8) && std::memcmp(magic, "GT4FIRE1", 8) == 0;
    for (Model &m : f.model) {
        std::uint32_t head[4] = {};
        ok = ok && get(head, 16) && head[0] > 0 && head[0] < 4096 && head[1] < 4096 && head[2] > 0 && head[2] <= 1024 && head[3] > 0 && head[3] <= 1024;
        if (!ok) break;
        m.points = head[0], m.triangles = head[1], m.width = head[2], m.height = head[3];
        m.index.resize(m.triangles * 3u), m.vertex.resize(12u * m.points * 5u);
        std::vector<std::uint8_t> rgba(std::size_t{m.width} * m.height * 4u);
        ok = get(m.index.data(), m.index.size() * 2) && get(m.vertex.data(), m.vertex.size() * 4) && get(rgba.data(), rgba.size());
        for (const std::uint16_t i : m.index) ok = ok && i < m.points;
        if (!ok) break;
        // (the lead, 2026-12-20: "the intensity will also change based on flame size ... dim based on how much flame is on screen")
        float most = 0;
        for (std::uint32_t k = 0; k < 12; ++k) {
            const float *v = &m.vertex[std::size_t{k} * m.points * 5u];
            for (std::uint32_t t = 0; t < m.triangles; ++t) {
                const float *p[3] = {v + m.index[t * 3] * 5u, v + m.index[t * 3 + 1] * 5u, v + m.index[t * 3 + 2] * 5u};
                float e[2][3], n[3], light = 0;
                for (int j = 0; j < 3; ++j) e[0][j] = p[1][j] - p[0][j], e[1][j] = p[2][j] - p[0][j];
                for (int j = 0; j < 3; ++j) n[j] = e[0][(j + 1) % 3] * e[1][(j + 2) % 3] - e[0][(j + 2) % 3] * e[1][(j + 1) % 3];
                for (int a = 0; a < 8; ++a)
                    for (int b2 = 0; a + b2 < 8; ++b2) {
                        const float x = (static_cast<float>(a) + 0.33f) / 8.0f, y = (static_cast<float>(b2) + 0.33f) / 8.0f, z = 1.0f - x - y;
                        const auto texel = [&](int c, std::uint32_t size) { return std::min(size - 1, static_cast<std::uint32_t>(std::max(0.0f, (p[0][c] * z + p[1][c] * x + p[2][c] * y) * static_cast<float>(size)))); };
                        const std::uint8_t *q = &rgba[(std::size_t{texel(4, m.height)} * m.width + texel(3, m.width)) * 4u];
                        light += static_cast<float>(q[0] + q[1] + q[2]) / (765.0f * 36.0f);
                    }
                m.shown[k] += 0.5f * std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]) * light;
            }
            most = std::max(most, m.shown[k]);
        }
        for (float &x : m.shown) x = most > 0 ? x / most : 1.0f;
        if (std::getenv("NFS_BACKFIRE_LOG")) {
            std::fprintf(stderr, "[backfire] light by key shape:");
            for (const float x : m.shown) std::fprintf(stderr, " %.2f", x);
            std::fputc('\n', stderr);
        }
        for (std::size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 0x80;  // (GS alpha: 0x80 = 1; the pictures have none of their own)
        auto t = std::make_shared<PreparedTexture>();
        t->image.width = static_cast<int>(m.width), t->image.height = static_cast<int>(m.height);
        t->image.rgba = std::move(rgba);
        t->alpha = 0x48, t->fix = 0;  // Cs x As + Cd: added to what is behind, as both models' programs set it
        t->alpha_test = false, t->ok = true;
        m.texture = std::move(t);
    }
    for (Sound &s : f.sound) {
        std::uint32_t head[2] = {};
        ok = ok && get(head, 8) && head[0] > 0 && head[1] > 1 && head[1] < 1u << 20;
        if (!ok) break;
        std::vector<std::int16_t> raw(head[1]);
        ok = get(raw.data(), raw.size() * 2);
        s.rate = head[0];
        for (const std::int16_t v : raw) s.pcm.push_back(static_cast<float>(v) / 32768.0f);
    }
    // (2026-12-25, the lead: "statically done, not compiled at runtime") the sounds as played, made by the installer (scripts/gt4_afterfire.py
    // finished): "MIX1", the two played, the two burbles; a file without them is mixed here as before
    char mix[4];
    f.finished = ok && get(mix, 4) && std::memcmp(mix, "MIX1", 4) == 0;
    for (int k = 0; f.finished && k < 4; ++k) {
        Sound &s = k < 2 ? f.played[k] : f.burble[k - 2];
        std::uint32_t head[2] = {};
        f.finished = get(head, 8) && head[0] > 0 && head[1] > 1 && head[1] < 1u << 20;
        if (!f.finished) break;
        s.rate = head[0], s.pcm.assign(head[1], 0.0f);
        f.finished = get(s.pcm.data(), s.pcm.size() * 4);  // (f32: the mix peaks over full scale, as the game holds it)
    }
    std::fclose(file);
    return ok;
}
const Files &files() {
    static const Files f = [] {
        Files r;
        r.ok = load(r);
        if (r.ok && !r.finished) mixes(r), burbles(r), deepen(r);
        std::fprintf(stderr, "[backfire] Gran Turismo 4's afterfire: %s\n", !r.ok ? "exports/backfire/afterfire.bin missing or damaged (off)" : r.finished ? "read, its sounds made at install" : "read, its sounds mixed now (an older file)");
        return r;
    }();
    return f;
}

// the program's random number for the flames (0x578598)
float random01(std::uint32_t &seed) {
    seed = seed * 17u + 17u;
    const std::uint32_t v = seed ^ std::rotl(seed, 16);
    if (!v) return 0.0f;
    const int h = 31 - std::countl_zero(v);
    float frac = 0.0f;
    if (h >= 2) {
        std::uint32_t m = v & ((1u << (h - 1)) - 1u);
        int bits = h - 1;
        if (bits > 23) m >>= (bits - 23), bits = 23;
        frac = static_cast<float>(m) / static_cast<float>(1u << bits);
    }
    return std::ldexp(1.0f + frac, h - 32);
}

// the same seed's bits well mixed (the program's numbers above follow each other: the sounds came round in order)
std::uint32_t mixed(std::uint32_t v) {
    v ^= v >> 16, v *= 0x7FEB352Du, v ^= v >> 15, v *= 0x846CA68Bu;
    return v ^ v >> 16;
}

struct Pipe {
    float at[3], out[3];  // the car's frame; out: which way it blows
};
struct Flame {
    float t = 0, size = 0, roll = 0, rate = 0;
    bool on = false;
};
struct Car {
    std::uint32_t info = 0;
    float chance = 0;
    int type = 0;
    bool gt = false;  // its pipes are its GT body's own
    std::vector<Pipe> pipes;
    int gear = -1;
    float shifted = 0;  // seconds left for a gear change to fire
    bool down = false;  // it was a lower gear
    float pressed = 0;  // seconds left since the pedal was down
    float revs = 0;     // of MaxRPM, when it last was
    Flame flame[4];
    std::uint32_t seed = 0, serial = 0;
    int sound = 0;
    struct Pop {  // what it sounds now: a backfire or a burble, each to its end
        const Sound *sound = nullptr;
        float pitch = 1, gain = 1, left = 0;
        std::uint32_t serial = 0;
    } pops[10];
    float burbling = 0, next = 0;  // seconds of burbles left, to the next one
    float whole = 1;               // how long this run of them is
    std::uint32_t dice = 0;        // the burbles' own numbers
    bool seen = false;
};
std::map<std::uint32_t, Car> g_cars;
std::vector<Shown> g_shown;
std::uint32_t g_order = 0;

// GT4 goes by the car's power (0.25 .. 0.75 a gear change); here by its class (the lead: C, B and A only)
float chance_of(const char *cls) {
    static const float all = env("NFS_BACKFIRE_CHANCE", -1.0f);  // (a test aid)
    const int i = native::car_classes::index_of(cls);
    static constexpr float kChance[native::car_classes::kCount] = {0.0f, 0.0f, 0.0f, 0.35f, 0.45f, 0.6f, 0.75f};  // E D2 D1 C2 C1 B A
    return i < 0 || kChance[i] <= 0.0f ? 0.0f : all >= 0.0f ? all : kChance[i];
}

// cars the game has no exhaust positions for (none in their lists): here, by type name or our number
struct Own {
    const char *name;
    int number;
    int count;
    float at[4][3];
};
constexpr Own kOwn[] = {
    {"MCLAREN", -1, 4, {{-2.10f, 0.27f, 0.24f}, {-2.10f, -0.14f, 0.24f}, {-2.10f, 0.15f, 0.24f}, {-2.10f, -0.28f, 0.24f}}},  // (the LM's: the same tail)
    {"MCLARENHP", -1, 4, {{-2.10f, 0.27f, 0.24f}, {-2.10f, -0.14f, 0.24f}, {-2.10f, 0.15f, 0.24f}, {-2.10f, -0.28f, 0.24f}}},
    {"VANQUISH", -1, 2, {{-2.28f, 0.60f, 0.20f}, {-2.28f, -0.60f, 0.20f}}},
    {"VANQUISHHP", -1, 2, {{-2.28f, 0.60f, 0.20f}, {-2.28f, -0.60f, 0.20f}}},
    {"", 139, 2, {{-2.25f, 0.30f, 0.35f}, {-2.25f, -0.30f, 0.35f}}},  // the Ford GT90
};

void tell(const Car &c, const char *name, const char *whose) {  // NFS_BACKFIRE_LOG=1
    static const bool log = std::getenv("NFS_BACKFIRE_LOG") != nullptr;
    if (!log) return;
    std::fprintf(stderr, "[backfire] car %d %s: chance %.2f, %zu pipes (%s)", c.type, name, c.chance, c.pipes.size(), whose);
    for (const Pipe &p : c.pipes) std::fprintf(stderr, " (%.2f %.2f %.2f)", p.at[0], p.at[1], p.at[2]);
    std::fputc('\n', stderr);
}

void pipes_of(std::uint32_t car, Car &c, const std::string &name, int type) {
    const auto add = [&](float x, float y, float z) {
        Pipe p{{x, y, z}, {-1.0f, 0.0f, 0.0f}};  // (the game keeps no direction)
        if (x > -1.4f && std::fabs(y) > 0.6f) p.out[0] = 0.0f, p.out[1] = y > 0 ? 1.0f : -1.0f;  // (a side pipe: the Mustang's)
        c.pipes.push_back(p);
    };
    const std::uint32_t render = ps2::ld32(car + kCarRender), head = render + kExhaustList;
    if (render)
        for (std::uint32_t n = ps2::ld32(head); n && n != head && c.pipes.size() < 8; n = ps2::ld32(n)) add(ldf(n + 4), ldf(n + 8), ldf(n + 12));
    const bool game = !c.pipes.empty();
    if (!game)
        for (const Own &o : kOwn)
            if (o.number == type || (o.number < 0 && type < 64 && name == o.name))
                for (int i = 0; i < o.count; ++i) add(o.at[i][0], o.at[i][1], o.at[i][2]);
    tell(c, name.c_str(), game ? "the game's" : c.pipes.empty() ? "NONE" : "ours");
}

// an added car wears a GT body on one of the game's cars, whose pipes are not its own: GT4's for it, once its body is fitted
void gt_pipes(Car &c) {
    if (c.gt || c.type < 64) return;
    std::vector<std::array<float, 6>> ends;
    if (!native::gt3_body::exhausts(c.type, ends)) return;
    c.gt = true, c.pipes.clear();
    for (const std::array<float, 6> &e : ends) c.pipes.push_back({{e[0], e[1], e[2]}, {e[3], e[4], e[5]}});
    tell(c, "", "GT4's");
}

void pop(Car &c, const Sound &sound, float pitch, float gain) {  // in a free place, else the one nearest its end
    Car::Pop *at = &c.pops[0];
    for (Car::Pop &p : c.pops)
        if (p.left < at->left) at = &p;
    *at = {&sound, pitch, gain, static_cast<float>(sound.pcm.size()) / (static_cast<float>(sound.rate) * pitch), ++c.serial};
}

void start(Car &c) {
    for (Flame &f : c.flame) {
        if (f.on) continue;
        f.on = true;
        f.rate = 1.0f / (random01(c.seed) * 0.1f + 0.1f);
        f.t = -f.rate * (random01(c.seed) * 0.02f + 0.01f);
        f.roll = random01(c.seed) * 6.2831853f;
        f.size = random01(c.seed) * 0.4f + 0.8f;
    }
    // GT4 takes one of its two at random; the lead's two at random too (three until 2026-12-25: never the same twice running), the pitch a
    // little other each time
    static const int only = static_cast<int>(env("NFS_BACKFIRE_SOUND", 0.0f));  // (1 .. 2: that one alone)
    c.sound = only >= 1 && only <= 2 ? only - 1 : static_cast<int>(mixed(c.seed) & 1u);
    pop(c, files().played[c.sound], 0.95f + 0.10f * static_cast<float>(mixed(c.seed + 1u) & 0xFFFFu) / 65535.0f, 1.0f);
}

// (the lead, 2026-12-20: "by 77% of rpm I mean from where the car's shift points are, not its redline") the rpm the gearbox shifts up at in this gear:
// PhysicsCar (Car +0x30) pDriveTrain +0x44, ShiftUpRPM[gear] +0x50 (CalculateShiftPoints; none for the top gear: the one below's). Not driven by the
// physics (a far AI car): MaxRPM x 0.8
float shift_point(std::uint32_t car, const Car &c, int gear) {
    const float most = std::max(1.0f, ldf(c.info + kInfoMaxRPM));
    const std::uint32_t mover = ps2::ld32(car + 0x24u) == 1 /* PHYSICS_MOVEMENT */ ? ps2::ld32(car + 0x30u) : 0, train = mover ? ps2::ld32(mover + 0x44u) : 0;
    if (train >= 0x100000u && train < 0x8000000u)
        for (int g = std::clamp(gear, kFirstGear, 8); g >= kFirstGear; --g)
            if (const float at = ldf(train + 0x50u + 4u * static_cast<std::uint32_t>(g)); at > 0.4f * most && at <= 1.05f * most) return at;
    return 0.8f * most;
}

void fire(std::uint32_t car, Car &c, const char *why) {
    const bool burning = std::any_of(std::begin(c.flame), std::end(c.flame), [](const Flame &f) { return f.on; });
    (void)burning;
    const bool fires = true;  // (2026-12-25: every gear change and every lift over kLiftRPM; before: one in the class's chance, none while a flame burned)
    if (fires) start(c);
    static const bool log = std::getenv("NFS_BACKFIRE_LOG") != nullptr;
    if (log) std::fprintf(stderr, "[backfire] frame %llu car %08X %s, gear %d, %.0f rpm, shifts up at %.0f: %s, sound %d\n", static_cast<unsigned long long>(ps2::frame_count()), car, why, c.gear - 1,
                          ldf(car + kCarRPM), shift_point(car, c, c.gear), fires ? "fires" : "none", c.sound + 1);
}

void step(std::uint32_t car, Car &c, float seconds) {
    const int gear = static_cast<int>(ps2::ld32(car + kCarGear));
    const std::uint32_t driver = ps2::ld32(car + kCarDriver);
    const float pedal = driver ? ldf(driver + kDriverThrottle) : 0.0f, revs = ldf(car + kCarRPM) / shift_point(car, c, gear);  // (1: where it shifts up)
    static const bool trace = env("NFS_BACKFIRE_LOG", 0) >= 2;
    if (trace) std::fprintf(stderr, "[pedal] %llu pedal %.2f car %.2f gear %d revs %.2f\n", static_cast<unsigned long long>(ps2::frame_count()), pedal, ldf(car + 0x3CCu), gear, revs);
    if (gear >= kFirstGear) {
        if (c.gear >= kFirstGear && gear != c.gear) c.shifted = 0.15f, c.down = gear < c.gear;
        c.gear = gear;
    } else if (gear == 0) {
        c.gear = -1, c.shifted = 0;
    }
    if (c.shifted > 0) {
        c.shifted -= seconds;
        c.shifted = 0, fire(car, c, c.down ? "down" : "up");  // (every gear change: 2026-12-25; before only flat out up / over kDownRPM down)
    }
    // off the throttle: the pedal let go within 0.7 s of being down (a trigger comes up slowly), by the revs it had then
    if (pedal > 0.5f) c.pressed = 0.7f, c.revs = revs;
    else c.pressed = std::max(0.0f, c.pressed - seconds);
    if (pedal < 0.2f && c.pressed > 0) {
        c.pressed = 0;
        if (c.revs > kLiftRPM && c.gear >= kFirstGear) fire(car, c, "off the throttle");
        static const float share = env("NFS_BURBLE_VOLUME", 0.6f);  // (of a backfire's)
        if (share > 0 && c.revs > kBurbleRPM && c.gear >= kFirstGear) c.whole = c.burbling = 0.7f + 1.1f * std::min(1.0f, (c.revs - kBurbleRPM) / (1.0f - kBurbleRPM)), c.next = 0.10f;
    }
    if (c.burbling > 0) {  // as long as the pedal stays up, quick and full at first, then fewer and softer
        static const float share = env("NFS_BURBLE_VOLUME", 0.6f);
        c.burbling = pedal > 0.3f || revs < 0.25f ? 0.0f : c.burbling - seconds;
        c.next -= seconds;
        if (c.burbling > 0 && c.next <= 0) {
            const auto dice = [&] { return static_cast<float>(mixed(++c.dice + c.seed) & 0xFFFFu) / 65535.0f; };
            const float gone = 1.0f - c.burbling / c.whole;
            const int which = dice() < 0.6f ? 0 : 1;
            const float pitch = 0.85f + 0.35f * dice(), loud = share * (0.55f + 0.45f * dice()) * (1.0f - 0.75f * gone);
            pop(c, files().burble[which], pitch, loud);
            c.next = 0.055f + 0.07f * dice() + 0.10f * gone * dice();
        }
    }
    for (Flame &f : c.flame)
        if (f.on && (f.t += seconds * f.rate) > 1.0f) f.t = 0, f.on = false;
    for (Car::Pop &p : c.pops) p.left = std::max(0.0f, p.left - seconds);
}

// a model at a place: its frame and the blend between its two key shapes by the flame's life, x / y / z its axes in the car's frame
void place(const Model &m, const Flame &f, const float (&axis)[3][3], const float (&at)[3], std::vector<GpuDraw::PolyVertex> &out) {
    const float life = f.t * 6.0f;
    const int k = static_cast<int>(life);
    if (k < 0 || k > 5) return;
    const float w = std::clamp(life - static_cast<float>(k), 0.0f, 1.0f);
    const float *a = &m.vertex[static_cast<std::size_t>(2 * k) * m.points * 5u], *b = a + std::size_t{m.points} * 5u;
    static const float bright = std::clamp(env("NFS_BACKFIRE_BRIGHT", 1.0f), 0.0f, 1.9f);
    const auto point = [&](std::uint32_t i) {
        const float *p = a + i * 5u, *q = b + i * 5u;
        float v[3];
        for (int j = 0; j < 3; ++j) v[j] = (p[j] + (q[j] - p[j]) * w) * f.size;
        GpuDraw::PolyVertex o;
        o.x = at[0] + axis[0][0] * v[0] + axis[1][0] * v[1] + axis[2][0] * v[2];
        o.y = at[1] + axis[0][1] * v[0] + axis[1][1] * v[1] + axis[2][1] * v[2];
        o.z = at[2] + axis[0][2] * v[0] + axis[1][2] * v[1] + axis[2][2] * v[2];
        o.s = p[3] + (q[3] - p[3]) * w, o.t = p[4] + (q[4] - p[4]) * w;
        // the courses' flame colour (0.52, 0.47, 0.45 under the race picture's scale of 2)
        o.r = static_cast<std::uint8_t>(133.0f * bright), o.g = static_cast<std::uint8_t>(120.0f * bright), o.b = static_cast<std::uint8_t>(115.0f * bright), o.a = 0x80;
        out.push_back(o);
    };
    for (std::uint32_t t = 0; t < m.triangles; ++t) point(m.index[t * 3]), point(m.index[t * 3 + 1]), point(m.index[t * 3 + 2]), point(m.index[t * 3 + 2]);
}

void draw(std::uint32_t car, const Car &c) {
    bool any = false;
    for (const Flame &f : c.flame) any = any || (f.on && f.t > 0);
    if (!any || c.pipes.empty()) return;
    Shown s[2];
    for (Shown &x : s) {
        x.key = car + kCarRows;
        for (std::uint32_t i = 0; i < 12; ++i) x.matrix[i] = ldf(car + kCarRows + 4u * i);
        for (std::uint32_t i = 0; i < 3; ++i) x.matrix[12 + i] = ldf(car + kCarOrigin + 4u * i);
        x.matrix[3] = x.matrix[7] = x.matrix[11] = 0.0f, x.matrix[15] = 1.0f;
    }
    for (std::size_t i = 0; i < c.pipes.size(); ++i) {
        const Flame &f = c.flame[i & 3];
        if (!f.on || !(f.t > 0)) continue;
        const Pipe &p = c.pipes[i];
        // +z along the pipe, y up, x across; the flame rolled about z
        const float across = std::max(1e-4f, std::hypot(p.out[0], p.out[1])), z[3] = {p.out[0] / across, p.out[1] / across, 0.0f}, x[3] = {-z[1], z[0], 0.0f}, cr = std::cos(f.roll), sr = std::sin(f.roll);
        const float flame[3][3] = {{x[0] * cr, x[1] * cr, sr}, {-x[0] * sr, -x[1] * sr, cr}, {z[0], z[1], 0.0f}};
        const float glow[3][3] = {{x[0], x[1], 0.0f}, {0.0f, 0.0f, 1.0f}, {z[0], z[1], 0.0f}};
        const float road[3] = {p.at[0], p.at[1], 0.02f};
        place(files().model[0], f, flame, p.at, s[0].points);
        // its light: with ray tracing on the cars and everything round it, from the flame's middle; else GT4's glow on the road
        static const float gain = env("NFS_BACKFIRE_LIGHT", 1.0f);
        const float life = std::clamp(f.t, 0.0f, 0.9999f) * 6.0f;
        const std::size_t shape = static_cast<std::size_t>(life);
        const float *amount = files().model[0].shown + 2u * shape, seen = amount[0] + (amount[1] - amount[0]) * (life - static_cast<float>(shape));
        // (the flame is at its largest as it goes out: the last fifth of its life fades the light, so it does not cut off)
        const float strong = 6.5f * gain * seen * f.size * f.size * std::min(1.0f, (6.0f - life) / 1.2f) / std::sqrt(static_cast<float>(c.pipes.size()));
        float in[3], world[3], way[3];
        for (int k = 0; k < 3; ++k) in[k] = p.at[k] + p.out[k] * (0.12f + 0.06f * life);
        for (std::size_t k = 0; k < 3; ++k) world[k] = in[0] * s[0].matrix[k] + in[1] * s[0].matrix[4 + k] + in[2] * s[0].matrix[8 + k] + s[0].matrix[12 + k], way[k] = p.out[0] * s[0].matrix[k] + p.out[1] * s[0].matrix[4 + k] + p.out[2] * s[0].matrix[8 + k];
        if (!rt_flame_light(native::render_tick(), {world[0], world[1], world[2]}, {way[0], way[1], way[2]}, 0.12f + 0.06f * life, {strong, strong * 0.62f, strong * 0.32f}, 9.0f)) place(files().model[1], f, glow, road, s[1].points);
    }
    const std::uint32_t head = ps2::ld32(car + kCarRender) + kNitroEmitters, emitter = ps2::ld32(head), data = emitter && emitter != head ? ps2::ld32(emitter + 0x1Cu) : 0;
    if (!data || !(g_order = ps2::ld32(data + 0x14u))) return;
    for (int i = 1; i >= 0; --i)
        if (!s[i].points.empty()) s[i].texture = files().model[i].texture, g_shown.push_back(std::move(s[i]));
}

void voice(std::uint32_t car, const Car &c, std::vector<native::audio::Voice> &out) {
    if (std::none_of(std::begin(c.pops), std::end(c.pops), [](const Car::Pop &p) { return p.left > 0; })) return;
    static const float volume = env("NFS_BACKFIRE_VOLUME", 0.5f);
    native::audio::Voice v;
    const int slots = native::players::moved() ? native::players::kMaxPlayers : 2;
    float nearest = 1e9f;
    for (int i = 0; i < 3; ++i) v.position[i] = ldf(car + kCarOrigin + 4u * static_cast<std::uint32_t>(i));
    for (int n = 0; n < slots; ++n) {
        const std::uint32_t player = ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n)), own = player ? ps2::ld32(player + 4u) : 0;
        if (!own) continue;
        if (own == car) v.owner = n;
        float d = 0;
        for (int i = 0; i < 3; ++i) d += (ldf(own + kCarOrigin + 4u * static_cast<std::uint32_t>(i)) - v.position[i]) * (ldf(own + kCarOrigin + 4u * static_cast<std::uint32_t>(i)) - v.position[i]);
        nearest = std::min(nearest, std::sqrt(d));
    }
    if (nearest > 150.0f) return;
    v.positioned = 1, v.kind = 3, v.loop = 0, v.looping = 0, v.start = 0;
    for (std::uint32_t k = 0; k < std::size(c.pops); ++k) {  // (a voice's id by its place: each keeps its own until it ends)
        const Car::Pop &p = c.pops[k];
        if (p.left <= 0 || !p.sound) continue;
        v.id = 0x900000u + (k << 20) + (car >> 4 & 0xFFFFFu), v.serial = p.serial;
        v.pcm = p.sound->pcm.data(), v.length = static_cast<std::uint32_t>(p.sound->pcm.size()), v.rate = static_cast<float>(p.sound->rate) * p.pitch;
        v.gain = volume * p.gain / (1.0f + nearest / 12.0f);
        out.push_back(v);
    }
}

}  // namespace

bool burning(std::uint32_t car) {
    const auto it = g_cars.find(car);
    return it != g_cars.end() && std::any_of(std::begin(it->second.flame), std::end(it->second.flame), [](const Flame &f) { return f.on; });
}
bool showing() { return !g_shown.empty(); }
const std::vector<Shown> &shown() { return g_shown; }
std::uint32_t order_texture() { return g_order; }

void frame() {
    static const bool wanted = [] { const char *e = std::getenv("NFS_BACKFIRE"); return !e || *e != '0'; }();
    // (2026-12-25) the file read on a thread of its own at the game's first frame, not at the race's first (it was read there, and mixed)
    static std::once_flag read_ahead;
    if (wanted) std::call_once(read_ahead, [] { std::thread([] { files(); }).detach(); });
    static std::vector<native::audio::Voice> voices;
    static std::uint32_t last = 0;
    static bool quiet = true;
    g_shown.clear(), voices.clear();
    const std::uint32_t world = wanted && native::modern_mode::on() && ps2::ld32(game::CurrentGameFlowState) == 6 && ps2::ld32(game::InGameFlag) ? ps2::ld32(game::pCurrentWorld) : 0;
    if (!world || !files().ok) {
        g_cars.clear();
        if (!quiet) quiet = true, native::audio::set_voices(native::audio::kBackfire, voices);
        return;
    }
    const std::uint32_t timer = ps2::ld32(game::WorldTimer);  // 4,000 a second; it stands while paused
    const float passed = std::clamp(static_cast<float>(static_cast<std::int32_t>(timer - last)) * 0.00025f, 0.0f, 0.1f);
    last = timer;
    for (auto &c : g_cars) c.second.seen = false;
    std::uint32_t car = ps2::ld32(world);
    for (int k = 0; car && car != world && k < 96; car = ps2::ld32(car), ++k) {
        const std::uint32_t info = ps2::ld32(car + kCarInfo);
        if (!info) continue;
        Car &c = g_cars[car];
        if (c.info != info) {
            c = Car{}, c.info = info, c.seed = 0x54321098u + car;
            std::string name;
            for (std::uint32_t i = 0; i < 24 && ps2::ld8(info + i); ++i) name += static_cast<char>(ps2::ld8(info + i));
            const int type = static_cast<int>(ps2::ld32(info + kInfoType));
            c.type = type;
            c.chance = chance_of(native::car_classes::of(type, name.c_str()));
            if (c.chance > 0) pipes_of(car, c, name, type);
        }
        c.seen = true;
        if (c.chance > 0) gt_pipes(c);
        if (c.chance <= 0 || c.pipes.empty()) continue;
        if (passed > 0) {  // in steps of about 1/60 s, as GT4's
            const int n = std::max(1, static_cast<int>(std::lround(passed / kStep)));
            const bool ghost = native::ghost::is_ghost(car);  // (its recorded flames, the flame only: the lead, 2026-12-20)
            if (ghost && native::ghost::flame(car) && std::none_of(std::begin(c.flame), std::end(c.flame), [](const Flame &f) { return f.on; })) start(c);
            for (int i = 0; i < n; ++i) {
                if (!ghost) step(car, c, passed / static_cast<float>(n));
                else for (Flame &f : c.flame)
                    if (f.on && (f.t += passed / static_cast<float>(n) * f.rate) > 1.0f) f.t = 0, f.on = false;
            }
        }
        draw(car, c);
        if (passed > 0 && !native::ghost::is_ghost(car)) voice(car, c, voices);
    }
    std::erase_if(g_cars, [](const auto &c) { return !c.second.seen; });
    if (voices.empty() && quiet) return;
    quiet = voices.empty();
    native::audio::set_voices(native::audio::kBackfire, voices);
}

}  // namespace native::backfire
