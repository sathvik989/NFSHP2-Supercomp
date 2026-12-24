// The port's sound mixer (mixer.hpp).

#include "mixer.hpp"

#include "audio/native_audio.hpp"

#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unordered_map>

namespace native::mixer {

namespace {

constexpr double kOutRate = 48000.0;  // the SPU2's

std::mutex g_lock;  // the published frame (game thread writes, the mixer's thread copies)
std::vector<Source> g_published;
Listener g_listeners[kMaxListeners];
std::vector<std::function<void(std::int32_t *, std::size_t)>> g_clients;
float g_pan_law[256];
std::atomic<bool> g_pan_law_set{false};

// the resampler: a Kaiser-windowed sinc, kTaps wide at the source's rate (wider when band-limiting below it), read from a
// table of kPhases steps a tap (linear between them)
constexpr int kTaps = 32, kPhases = 512, kMaxTaps = 4 * kTaps;  // (4: a sample played up to two octaves above the output)
constexpr double kBeta = 9.0;                                 // the window's (side lobes ~-90 dB)
struct Kernel {
    float k[kTaps / 2 * kPhases + 2];  // the kernel's right half, x = 0 .. kTaps / 2 in kPhases steps
    Kernel() {
        auto bessel0 = [](double x) {
            double s = 1, t = 1;
            for (int i = 1; i < 30; ++i) t *= (x / (2 * i)) * (x / (2 * i)), s += t;
            return s;
        };
        const double half = kTaps / 2.0, norm = bessel0(kBeta);
        for (int i = 0; i < kTaps / 2 * kPhases + 2; ++i) {
            const double x = static_cast<double>(i) / kPhases, r = x / half;
            const double sinc = x == 0 ? 1.0 : std::sin(M_PI * x) / (M_PI * x);
            k[i] = r >= 1.0 ? 0.0f : static_cast<float>(sinc * bessel0(kBeta * std::sqrt(1.0 - r * r)) / norm);
        }
    }
    float at(double x) const {  // x in taps of the (band-limited) kernel, either side
        x = std::fabs(x) * kPhases;
        const std::size_t i = static_cast<std::size_t>(x);
        if (i >= kTaps / 2 * kPhases) return 0.0f;
        const float f = static_cast<float>(x - static_cast<double>(i));
        return k[i] + (k[i + 1] - k[i]) * f;
    }
};
const Kernel g_kernel;

// the mixer's thread only
struct Playing {
    double pos = 0;
    float gain[2] = {};  // the gains it played the last batch with (eased from)
    bool seen = false;
    bool looped = false;  // been round its loop
};
std::unordered_map<std::uint32_t, Playing> g_playing;
std::vector<Source> g_frame;
std::vector<float> g_acc;  // the batch, float, interleaved L / R

// the speaker layout (stereo): a source's gains on the left / right by the game's pan law (GetVolumesFromPan: left =
// table[pan + 127], right = table[127 - pan]); equal power until the game's table is read
void layout(const Source &s, float out[2]) {
    const float p = std::clamp(s.pan, -1.0f, 1.0f) * 127.0f;
    if (g_pan_law_set.load(std::memory_order_acquire)) {
        auto law = [](float at) {
            const int i = std::clamp(static_cast<int>(at), 0, 254);
            const float f = std::clamp(at - static_cast<float>(i), 0.0f, 1.0f);
            return g_pan_law[i] + (g_pan_law[i + 1] - g_pan_law[i]) * f;
        };
        out[0] = s.gain * law(127.0f + p), out[1] = s.gain * law(127.0f - p);
    } else {
        const float a = (p / 127.0f + 1.0f) * 0.78539816f;
        out[0] = s.gain * std::cos(a), out[1] = s.gain * std::sin(a);
    }
}

// one sample of a looped sound at position `pos` (frames), band-limited to `cutoff` (1: the source's own Nyquist)
float sample_at(const Sound &s, double pos, float cutoff, bool looped) {
    const std::size_t n = s.length, loop = std::min(s.loop, n - 1), span = n - loop;
    const int half = std::min(kMaxTaps / 2, static_cast<int>(std::ceil(kTaps / 2.0 / cutoff)));
    const long base = static_cast<long>(std::floor(pos));
    const double frac = pos - static_cast<double>(base);
    float acc = 0.0f;
    for (int t = -half + 1; t <= half; ++t) {
        long i = base + t;
        // the loop's ring: past the end wraps to the loop start, before the loop start (once round) to its end; before the first frame is silence
        if (i >= static_cast<long>(n)) i = static_cast<long>(loop) + (i - static_cast<long>(loop)) % static_cast<long>(span);
        else if (looped && i < static_cast<long>(loop)) i = static_cast<long>(n) - 1 - (static_cast<long>(loop) - 1 - i) % static_cast<long>(span);
        if (i < 0) continue;
        acc += s.pcm[i] * g_kernel.at((static_cast<double>(t) - frac) * cutoff);
    }
    return acc * cutoff;
}

void mix(std::int32_t *lr, std::size_t frames) {
    Listener listeners[kMaxListeners];
    static std::vector<std::function<void(std::int32_t *, std::size_t)>> clients;
    {
        std::lock_guard<std::mutex> hold(g_lock);
        g_frame = g_published;
        std::copy(std::begin(g_listeners), std::end(g_listeners), listeners);
        if (clients.size() != g_clients.size()) clients = g_clients;  // (only ever added to)
    }
    static const float master = [] { const char *e = std::getenv("NFS_CARSOUND_VOLUME"); return e ? static_cast<float>(std::atof(e)) : 1.0f; }();
    g_acc.assign(frames * 2, 0.0f);
    for (auto &p : g_playing) p.second.seen = false;
    for (const Source &s : g_frame) {
        if (!s.sound.pcm || s.sound.length < 2) continue;
        auto [it, fresh] = g_playing.try_emplace(s.id);
        Playing &p = it->second;
        if (fresh) p.pos = static_cast<double>(s.sound.loop);
        p.seen = true;
        float g1[2];
        layout(s, g1);
        g1[0] *= master, g1[1] *= master;
        const double step = static_cast<double>(s.rate) / kOutRate;
        const float cutoff = step > 1.0 ? static_cast<float>(1.0 / step) : 1.0f;  // band-limit to the output's Nyquist
        const double n = static_cast<double>(s.sound.length), span = n - static_cast<double>(std::min(s.sound.loop, s.sound.length - 1));
        for (std::size_t i = 0; i < frames; ++i) {
            const float t = static_cast<float>(i + 1) / static_cast<float>(frames);
            const float v = sample_at(s.sound, p.pos, cutoff, p.looped);
            g_acc[i * 2] += v * (p.gain[0] + (g1[0] - p.gain[0]) * t);
            g_acc[i * 2 + 1] += v * (p.gain[1] + (g1[1] - p.gain[1]) * t);
            p.pos += step;
            while (p.pos >= n) p.pos -= span, p.looped = true;
        }
        p.gain[0] = g1[0], p.gain[1] = g1[1];
    }
    for (auto it = g_playing.begin(); it != g_playing.end();)  // gone from the frame: stopped
        it = it->second.seen ? std::next(it) : g_playing.erase(it);
    // NFS_CARSOUND_LOG=1: the levels once a second, the game's (the SPU2's output) against ours (calibration)
    static const bool log = std::getenv("NFS_CARSOUND_LOG") != nullptr;
    static double game_sq = 0, ours_sq = 0;
    static std::size_t counted = 0;
    for (std::size_t i = 0; i < frames * 2; ++i) {
        const float o = g_acc[i] * 32767.0f;
        if (log) game_sq += static_cast<double>(lr[i]) * lr[i], ours_sq += static_cast<double>(o) * o;
        lr[i] += static_cast<std::int32_t>(std::lrint(o));
    }
    if (log && (counted += frames) >= 48000) {
        std::fprintf(stderr, "[carsound] level rms: game %.0f, ours %.0f (%zu sources)\n", std::sqrt(game_sq / (2.0 * counted)),
                     std::sqrt(ours_sq / (2.0 * counted)), g_frame.size());
        game_sq = ours_sq = 0, counted = 0;
    }
    for (const auto &client : clients) client(lr, frames);
}

void ensure_hooked() {
    static bool hooked = false;
    if (!hooked) hooked = true, ps2::set_audio_mix(mix);
}

}  // namespace

void publish(const std::vector<Source> &sources, const Listener (&listeners)[kMaxListeners]) {
    // (native audio S2b) with the Rust mixer the sources are voices of the native engine, on its bus (rust_assets src/voices.rs:
    // the same sinc, the game's pan law, placed from every player's camera with NFS_AUDIO_3D); the clients stay here
    if (native::audio::rust_mixer()) {
        static const float master = [] { const char *e = std::getenv("NFS_CARSOUND_VOLUME"); return e ? static_cast<float>(std::atof(e)) : 1.0f; }();
        static std::vector<native::audio::Voice> voices;
        voices.clear();
        for (const Source &s : sources) {
            if (!s.sound.pcm || s.sound.length < 2) continue;
            native::audio::Voice v;
            v.id = s.id;  // (0x100 x (player + 1) + sample: below car_voices.cpp's)
            v.pcm = s.sound.pcm, v.length = static_cast<std::uint32_t>(s.sound.length), v.loop = static_cast<std::uint32_t>(std::min(s.sound.loop, s.sound.length - 1));
            v.looping = 1, v.start = v.loop;  // (a fresh source starts at its loop, as here)
            v.rate = s.rate, v.gain = s.gain * master, v.pan = s.pan;
            std::copy(std::begin(s.position), std::end(s.position), v.position);
            v.positioned = 1, v.owner = s.owner, v.kind = 0;
            voices.push_back(v);
        }
        native::audio::set_voices(native::audio::kCarsound, voices);
        return;
    }
    ensure_hooked();
    std::lock_guard<std::mutex> hold(g_lock);
    g_published = sources;
    std::copy(std::begin(listeners), std::end(listeners), g_listeners);
}

void set_pan_law(const float (&table)[256]) {
    if (g_pan_law_set.load(std::memory_order_acquire)) return;
    std::copy(std::begin(table), std::end(table), g_pan_law);
    g_pan_law_set.store(true, std::memory_order_release);
}

void add_client(std::function<void(std::int32_t *lr, std::size_t frames)> client) {
    {
        std::lock_guard<std::mutex> hold(g_lock);  // (set up on the game thread before it plays)
        g_clients.push_back(std::move(client));
    }
    ensure_hooked();
}

float resample(const Sound &sound, double pos, double step, bool looped) { return sample_at(sound, pos, step > 1.0 ? static_cast<float>(1.0 / step) : 1.0f, looped); }

}  // namespace native::mixer
