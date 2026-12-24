// The sound mixer outside the chip (H125 step 7; NATIVE_ENGINE_PLAN.md "Surround"; on by default, PS2_RUST_MIXER=0 the
// chip's own output): hands every batch of
// the chip, its voices apart (ps2/voice_frame.hpp), to the Rust mixer (rust_assets src/mixer.rs), whose stereo goes to the
// device and PS2_DUMP_AUDIO in place of the chip's own (shown identical, PS2_DUMP_AUDIO cmp; the lead's listen test 2026-12-08).
#include <ps2/system.hpp>
#include <ps2/voice_frame.hpp>

#include "audio/native_audio.hpp"
#include "modern_mode.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#if defined(NFS_RUST_ASSETS_BUILT)
extern "C" {
void nfs_mixer_configure(std::uint32_t channels);
void nfs_mixer_mix(const ps2::VoiceFrame *frame, std::int16_t *stereo, std::int16_t *bus);
void nfs_mixer_stats(std::uint64_t *out);
void nfs_audio_batch(const ps2::VoiceFrame *frame, bool hq);
}

namespace {

// the mixer's own time a batch on the sound thread, in 0.05 us steps (the master: avg / p99 at the REVIEW)
constexpr std::size_t kBuckets = 4000;
std::uint64_t g_ns[kBuckets] = {};

double percentile(double q) {
    std::uint64_t n = 0, seen = 0;
    for (const std::uint64_t c : g_ns) n += c;
    for (std::size_t i = 0; i < kBuckets; ++i)
        if ((seen += g_ns[i]) >= static_cast<std::uint64_t>(q * static_cast<double>(n))) return static_cast<double>(i * 50 + 25) / 1000.0;
    return static_cast<double>(kBuckets * 50) / 1000.0;
}

// what the mixer has had so far (every 5 s of sound, and at the end: a run cut short still says it)
void report() {
    std::uint64_t s[4];
    nfs_mixer_stats(s);
    std::uint64_t n = 0, sum = 0;
    for (std::size_t i = 0; i < kBuckets; ++i) n += g_ns[i], sum += g_ns[i] * (i * 50 + 25);
    if (n)
        std::fprintf(stderr, "[mixer] its time a batch on the sound thread: avg %.2f us, p99 %.2f us, p99.9 %.2f us\n", static_cast<double>(sum) / static_cast<double>(n) / 1000.0,
                     percentile(0.99), percentile(0.999));
    std::fprintf(stderr, "[mixer] %llu batches mixed, %.1f voices a batch; %llu with a bed (input / reverb return), %llu with the port's voices\n",
                 static_cast<unsigned long long>(s[0]), s[0] ? static_cast<double>(s[1]) / static_cast<double>(s[0]) : 0.0,
                 static_cast<unsigned long long>(s[2]), static_cast<unsigned long long>(s[3]));
}

const bool g_installed = [] {
    const char *v = std::getenv("PS2_RUST_MIXER");
    if (v && *v == '0') return false;  // (on by default since the lead's listen test, 2026-12-08)
    nfs_mixer_configure(2);
    ps2::set_audio_voice_mixer([](const ps2::VoiceFrame &frame, std::int16_t *out) {
        // (H160, the lead 2026-12-17: "upgrade everything") Modern mode: the chip's voices heard through a windowed sinc, not its line between two samples
        // (Original keeps the chip's own; NFS_SOUND_HQ=0: off, to compare)
        static const bool allowed = [] { const char *e = std::getenv("NFS_SOUND_HQ"); return !(e && *e == '0'); }();
        const bool hq = allowed && native::modern_mode::on();
        ps2::set_audio_voice_quality(hq);
        // the bus in the device's layout (told when the device opens); the pipe carries stereo until the surround layouts,
        // so a wider bus hands its front left / right on (mixer.rs nfs_mixer_mix)
        static unsigned layout = 2;
        if (const unsigned now = ps2::audio_layout(); now != layout) layout = now, nfs_mixer_configure(now);
        const auto t0 = std::chrono::steady_clock::now();
        // (native audio S2a) our engine's voices for the batch first: compared with the chip's (NFS_AUDIO_VERIFY), taken in place
        // of the chip's copy by the mixer (NFS_AUDIO_REPLACE)
        static const bool native_audio = native::audio::on();
        static bool frame_hq = false;  // (the frame in hand was made with the quality set at the batch before)
        if (native_audio) nfs_audio_batch(&frame, frame_hq);
        frame_hq = hq;
        nfs_mixer_mix(&frame, out, ps2::audio_bus_claim());  // (S5: the device's whole bus when it is wider than stereo, else null)
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        ++g_ns[std::min<std::size_t>(static_cast<std::size_t>(ns) / 50u, kBuckets - 1)];
        static std::uint64_t n = 0;
        if (++n % 7500 == 0) report();
    });
    std::fprintf(stderr, "[mixer] the sound mixed by the Rust mixer (the chip's voices apart; stereo)\n");
    std::atexit(report);
    return true;
}();

}  // namespace
#endif
