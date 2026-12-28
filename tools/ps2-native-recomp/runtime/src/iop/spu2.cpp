#include "spu2.hpp"

#include "hw.hpp"
#include "iop.hpp"
#include "kernel.hpp"
#include "../load_stats.hpp"
#include "ps2/os.hpp"

#include "ps2/state.hpp"
#include "ps2/system.hpp"

#ifdef __linux__
#include <pthread.h>
#endif
#include <algorithm>
#include <chrono>
#include <cmath>
#if defined(__x86_64__) || defined(__aarch64__)
#include <immintrin.h>
#else
static inline void _mm_pause() {}
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <format>
#include <map>
#include <string>
#include <vector>

namespace ps2::iop::spu2 {

namespace {

constexpr std::uint32_t kRamWords = 1u << 20;
constexpr std::uint32_t kRamMask = kRamWords - 1;
constexpr std::uint64_t kCyclesPerSample = 768;
constexpr unsigned kBatch = 32;
constexpr unsigned kInputFrames = 512;
constexpr std::uint32_t kInputBase[2] = {0x2000u, 0x2400u};
constexpr unsigned kSpuLine = 9;
constexpr std::uint32_t kRingWords = 0x200;
static_assert(kRingWords % kBatch == 0, "a batch must not straddle the ring end");

enum Phase { kOff, kAttack, kDecay, kSustain, kRelease };

struct Envelope {
    int counter = 0;
    std::int32_t level = 0;

    void step(int rate, bool decrease, bool exponential) {
        const int shift = rate >> 2;
        int cycles = 1 << std::max(0, shift - 11);
        if (exponential && !decrease && level > 0x6000) cycles *= 4;
        if (++counter < cycles) return;
        counter = 0;
        int delta = (decrease ? -8 + (rate & 3) : 7 - (rate & 3)) << std::max(0, 11 - shift);
        if (exponential && decrease) delta = delta * level / 0x8000;
        level = std::clamp(level + delta, 0, 0x7FFF);
    }
};

struct Voice {
    std::uint16_t voll = 0, volr = 0, pitch = 0, adsr1 = 0, adsr2 = 0;
    Envelope vol[2];
    std::uint32_t ssa = 0, lsax = 0, next = 0, block[2] = {};
    bool lsax_written = false, key_on = false, end = false;
    Phase phase = kOff;
    Envelope env;
    std::int16_t buffer[56] = {};
    std::int32_t s1 = 0, s2 = 0;
    std::uint32_t position = 0;
};

struct Transfer {
    std::uint32_t madr = 0, bytes = 0;
    int channel = -1;
};

struct Core {
    Voice voices[24];
    std::uint16_t attr = 0, admas = 0;
    std::uint32_t irqa = 0x800u, tsa = 0;
    std::uint16_t mvol[2] = {0x3FFF, 0x3FFF}, bvol[2] = {0x7FFF, 0x7FFF}, avol[2] = {0x7FFF, 0x7FFF}, evol[2] = {};
    bool irq = false;
    std::int16_t input[kInputFrames][2] = {};
    unsigned input_read = 0, input_count = 0;
    std::deque<Transfer> transfers;
    std::uint16_t regs[0x200] = {};
};

std::vector<std::uint16_t> g_ram(kRamWords);
Core g_cores[2];
bool g_block_end[2][24][2];

bool *block_end(const Voice &v) {
    const int c = &v >= g_cores[1].voices ? 1 : 0;
    return g_block_end[c][&v - g_cores[c].voices];
}
std::uint16_t g_spdif_out = 0, g_spdif_mode = 0, g_spdif_media = 0;
std::function<void(const std::int16_t *, std::size_t)> g_sink;
std::function<void(const std::int16_t *, std::size_t, unsigned)> g_sink_layout;  // (with each batch's channel count)
std::function<void(std::int32_t *, std::size_t)> g_mix;  // native voices (set_mix)
// a mixer outside the chip (set_voice_mixer, H125 step 7); a function's static: a game port sets it from a static initialiser
std::function<void(const ps2::VoiceFrame &, std::int16_t *)> &voice_mixer() {
    static std::function<void(const ps2::VoiceFrame &, std::int16_t *)> f;
    return f;
}
// (native audio S5) the batch's output bus while the mixer runs, when the device is wider than stereo (ps2::audio_bus_claim)
thread_local std::int16_t *t_bus = nullptr;
thread_local bool t_bus_taken = false;
// (native audio S2a, NATIVE_AUDIO/core.md 5.2 [M]) a read-only copy of every register write as the chip takes it (write_impl, on
// the thread that runs the chip then), for the game port's voice mirror; kTapReset / kTapLost when the chip is reset / a state
// is loaded. A function's static: a game port sets it from a static initialiser
std::function<void(std::uint32_t, std::uint32_t)> &register_tap() {
    static std::function<void(std::uint32_t, std::uint32_t)> f;
    return f;
}
std::uint64_t g_next_tick = 0;
bool g_reverb_off = false;  // PS2_SPU2_REVERB=0 leaves the reverb out (to compare with the sound from before it existed)
bool g_tick_pending = false;
std::uint64_t g_first_tick = 0, g_last_tick = 0;
std::uint64_t g_irqs = 0, g_dma_in = 0, g_dma_out = 0, g_adma = 0;  // PS2_SPU2_READS (below)

// A 48000 Hz 16-bit stereo WAV file written while the sound is made, so a long run needs no memory for it. The header is
// brought up to date about once a second, so a run that is killed still leaves a file that plays up to that point.
class WavFile {
public:
    ~WavFile() { close(); }
    bool open(const std::string &path) {
        if (file_) return false;
        file_ = os::open(path, "wb");
        if (!file_) {
            std::fprintf(stderr, "[spu2] cannot write %s\n", path.c_str());
            return false;
        }
        path_ = path;
        frames_ = synced_ = 0;
        header();
        return true;
    }
    explicit operator bool() const { return file_ != nullptr; }
    void write(const std::int16_t *samples, std::size_t frames) {
        if (!file_ || frames_ + frames > kMaxFrames) return;
        std::fwrite(samples, 4, frames, file_);
        frames_ += frames;
        if (frames_ - synced_ >= 48000) header();
    }
    // closes the file and says how much went in: the chip makes 48000 samples per second of emulated IOP time from its first
    // sample on, which the second figure checks
    void close() {
        if (!file_) return;
        header();
        std::fclose(file_);
        file_ = nullptr;
        const double emulated = g_first_tick ? static_cast<double>(g_last_tick - g_first_tick) / 36864000.0 + kBatch / 48000.0 : 0.0;
        std::fprintf(stderr, "[spu2] wrote %llu samples (%.2f s) to %s; the chip ran %.2f s of emulated time\n",
                     static_cast<unsigned long long>(frames_), static_cast<double>(frames_) / 48000.0, path_.c_str(), emulated);
    }

private:
    static constexpr std::uint64_t kMaxFrames = (0xFFFFFFFFull - 36) / 4;
    void header() {
        const std::uint32_t bytes = static_cast<std::uint32_t>(frames_ * 4);
        const std::uint32_t words[] = {0x46464952u, 36 + bytes, 0x45564157u, 0x20746D66u, 16,         0x00020001u,
                                       48000,       48000 * 4,  0x00100004u, 0x61746164u, bytes};
        std::fseek(file_, 0, SEEK_SET);
        std::fwrite(words, 4, sizeof words / 4, file_);
        std::fseek(file_, 0, SEEK_END);
        std::fflush(file_);
        synced_ = frames_;
    }
    std::FILE *file_ = nullptr;
    std::string path_;
    std::uint64_t frames_ = 0, synced_ = 0;
};

// PS2_DUMP_AUDIO: everything the sound chip puts out, before the host's sound queue. PS2_AUDIO_DUMP is the sound that goes to
// the sound device: with a device (a window run) the host writes that file itself (host/window.cpp), without one there is no
// queue in between and it is the same chip output, written here.
WavFile g_chip_wav, g_out_wav;

void check_irq(std::uint32_t address, std::uint32_t words) {
    for (Core &k : g_cores) {
        if (!(k.attr & 0x40u) || k.irq) continue;
        if (((k.irqa - address) & kRamMask) >= words) continue;
        k.irq = true;
        static const bool trace = std::getenv("PS2_TRACE_SPU2") != nullptr;
        if (trace) std::fprintf(stderr, "[spu2] core %d irq at 0x%05X (access 0x%05X+%u) time %llu\n", static_cast<int>(&k - g_cores), k.irqa, address, words,
                                static_cast<unsigned long long>(kernel::now()));
        hw::raise_interrupt(kSpuLine);
        ++g_irqs;
    }
}

void decode_block(Voice &v, std::int16_t *out) {
    static const int kFilter[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
    const std::uint32_t at = v.next & kRamMask;
    const std::uint16_t header = g_ram[at];
    const int shift = header & 0xF, filter = std::min((header >> 4) & 0xF, 4);
    const unsigned flags = header >> 8;
    for (int i = 0; i < 28; ++i) {
        const std::uint16_t word = g_ram[(at + 1 + i / 4) & kRamMask];
        std::int32_t sample = static_cast<std::int16_t>(((word >> ((i & 3) * 4)) & 0xF) << 12) >> shift;
        sample += (v.s1 * kFilter[filter][0] + v.s2 * kFilter[filter][1] + 32) >> 6;
        sample = std::clamp(sample, -32768, 32767);
        v.s2 = v.s1;
        v.s1 = sample;
        out[i] = static_cast<std::int16_t>(sample);
    }
    v.block[out == v.buffer ? 0 : 1] = at;
    block_end(v)[out == v.buffer ? 0 : 1] = (flags & 1u) != 0;
    if ((flags & 4u) && !v.lsax_written) v.lsax = at;
    v.next = (at + 8) & kRamMask;
    if (flags & 1u) {
        v.next = v.lsax;
        if (!(flags & 2u)) {
            v.phase = kRelease;
            v.env.level = 0;
        }
    }
}

void key_on(Voice &v) {
    v.key_on = false;
    v.lsax_written = false;
    v.end = false;
    v.next = v.ssa;
    v.s1 = v.s2 = 0;
    v.position = 0;
    v.phase = kAttack;
    v.env = Envelope{};
    decode_block(v, v.buffer);
    decode_block(v, v.buffer + 28);
    check_irq(v.block[0], 8);
}

void update_envelope(Voice &v) {
    Envelope &e = v.env;
    switch (v.phase) {
    case kAttack:
        e.step((v.adsr1 >> 8) & 0x7F, false, v.adsr1 & 0x8000u);
        if (e.level >= 0x7FFF) v.phase = kDecay;
        break;
    case kDecay:
        e.step(((v.adsr1 >> 4) & 0xF) << 2, true, true);
        if (e.level <= ((v.adsr1 & 0xF) + 1) * 0x800) v.phase = kSustain;
        break;
    case kSustain:
        e.step((v.adsr2 >> 6) & 0x7F, v.adsr2 & 0x4000u, v.adsr2 & 0x8000u);
        break;
    case kRelease:
        e.step((v.adsr2 & 0x1F) << 2, true, v.adsr2 & 0x20u);
        if (e.level <= 0) v.phase = kOff;
        break;
    default:
        break;
    }
}

std::int32_t volume(std::uint16_t reg, Envelope &e) {
    if (!(reg & 0x8000u)) return static_cast<std::int16_t>(reg << 1);
    e.step(reg & 0x7F, reg & 0x2000u, reg & 0x4000u);
    return e.level;
}

std::int16_t clamp16(std::int32_t v) { return static_cast<std::int16_t>(std::clamp(v, -32768, 32767)); }

// Where one core sends what it makes (registers VMIXL/VMIXR = dry left/right, VMIXEL/VMIXER = into the reverb, one bit per voice, and
// MMIX for the mixer as a whole: bits 9 and 8 let the voices into the reverb left and right, bits 5 and 4 do the same for the sound
// that comes in by DMA (ADMA)). The reverb is only on while bit 7 of the core's attribute register is set.
struct Routing {
    std::uint32_t dry[2] = {}, wet[2] = {};
    bool input_wet[2] = {};
    bool reverb = false;
};

Routing routing(const Core &k) {
    const auto pair = [&k](std::uint32_t off) { return static_cast<std::uint32_t>(k.regs[off >> 1]) | static_cast<std::uint32_t>(k.regs[(off + 2) >> 1] & 0xFFu) << 16; };
    const std::uint16_t mmix = k.regs[0x198 >> 1];
    Routing r;
    r.reverb = (k.attr & 0x80u) != 0 && !g_reverb_off;
    r.dry[0] = pair(0x188);
    r.dry[1] = pair(0x190);
    if (r.reverb) {
        r.wet[0] = (mmix & 0x200u) ? pair(0x18C) : 0;
        r.wet[1] = (mmix & 0x100u) ? pair(0x194) : 0;
        r.input_wet[0] = (mmix & 0x20u) != 0;
        r.input_wet[1] = (mmix & 0x10u) != 0;
    }
    return r;
}

// (H160, set_voice_quality) what a mixer outside the chip gets for a voice: the decoded samples through a windowed sinc (Kaiser, 32 taps, band-limited when the
// voice plays above the output's rate), 16 source samples behind the chip's position, so nothing is decoded ahead and no state of the chip changes. The
// voices' last samples are kept here, outside the saved state (a loaded state: the first 32 samples are stale)
std::atomic<bool> g_high_voices{false};
constexpr unsigned kSincTaps = 32, kSincPhases = 256, kSincBands = 9;  // (bands: cutoffs 1 .. 1/4, the voices' highest pitch)
struct SincTable {
    float k[kSincBands][kSincPhases + 1][kSincTaps];
    SincTable() {
        const auto bessel0 = [](double x) {
            double s = 1, t = 1;
            for (int i = 1; i < 30; ++i) t *= (x / (2 * i)) * (x / (2 * i)), s += t;
            return s;
        };
        for (unsigned b = 0; b < kSincBands; ++b) {
            const double cut = std::pow(2.0, -static_cast<double>(b) / 4.0);
            for (unsigned p = 0; p <= kSincPhases; ++p) {
                double sum = 0;
                for (unsigned t = 0; t < kSincTaps; ++t) {
                    const double x = static_cast<double>(t) - 15.0 - static_cast<double>(p) / kSincPhases, r = x / 16.0;
                    const double w = std::fabs(r) >= 1.0 ? 0.0 : bessel0(8.0 * std::sqrt(1.0 - r * r)), y = M_PI * x * cut;
                    sum += k[b][p][t] = static_cast<float>(w * (std::fabs(y) < 1e-9 ? 1.0 : std::sin(y) / y));
                }
                for (float &v : k[b][p]) v = static_cast<float>(v / sum);
            }
        }
    }
};
struct VoiceHistory {
    std::int16_t s[kSincTaps + 28] = {};  // the samples before the voice's buffer, then its first block
};
VoiceHistory g_history[2][24];

std::int32_t high_sample(const VoiceHistory &h, std::uint32_t index, std::uint32_t frac, std::uint32_t step) {
    static const SincTable table;
    unsigned band = 0;
    if (step > 0x1000u) band = std::min(kSincBands - 1, static_cast<unsigned>(std::ceil(4.0f * std::log2(static_cast<float>(step) / 4096.0f) - 1e-3f)));
    const float at = static_cast<float>(frac) * (static_cast<float>(kSincPhases) / 4096.0f);
    const unsigned p = static_cast<unsigned>(at);
    const float f = at - static_cast<float>(p);
    const float *a = table.k[band][p], *b = table.k[band][p + 1];
    const std::int16_t *s = h.s + index + 1;  // (the 32 samples up to the chip's own `index`)
    float acc = 0;
    for (unsigned t = 0; t < kSincTaps; ++t) acc += static_cast<float>(s[t]) * (a[t] + (b[t] - a[t]) * f);
    return static_cast<std::int32_t>(std::lrint(std::clamp(acc, -32768.0f, 32767.0f)));
}

// fv: the voice's copy for a mixer outside the chip (set_voice_mixer), or null
void render_voice(Voice &v, unsigned voice, const Routing &route, std::int32_t (*dry)[2], std::int32_t (*wet)[2], std::int16_t *raw, ps2::FrameVoice *fv) {
    VoiceHistory &history = g_history[&v >= g_cores[1].voices ? 1 : 0][voice];
    if (v.key_on) {
        key_on(v);
        history = VoiceHistory{};
    }
    const bool high = fv && g_high_voices.load(std::memory_order_relaxed);
    if (fv) std::memcpy(history.s + kSincTaps, v.buffer, 28 * sizeof(std::int16_t));
    const std::uint32_t bit = 1u << voice;
    if (fv) {
        fv->index = static_cast<std::uint8_t>(voice);
        fv->route = static_cast<std::uint8_t>(((route.dry[0] & bit) ? 1u : 0u) | ((route.dry[1] & bit) ? 2u : 0u) | ((route.wet[0] & bit) ? 4u : 0u) |
                                              ((route.wet[1] & bit) ? 8u : 0u));
        fv->samples = 0;
    }
    const std::uint32_t step = std::min<std::uint32_t>(v.pitch, 0x3FFFu);
    const bool sweep_l = v.voll & 0x8000u, sweep_r = v.volr & 0x8000u;
    const std::int32_t fixed_l = static_cast<std::int16_t>(v.voll << 1), fixed_r = static_cast<std::int16_t>(v.volr << 1);
    std::uint32_t position = v.position;
    for (unsigned n = 0; n < kBatch; ++n) {
        if (v.phase == kOff) break;
        const std::uint32_t index = position >> 12, frac = position & 0xFFFu;
        const std::int32_t sample = (v.buffer[index] * static_cast<std::int32_t>(0x1000 - frac) + v.buffer[index + 1] * static_cast<std::int32_t>(frac)) >> 12;
        const std::int32_t heard = high ? high_sample(history, index, frac, step) : sample;
        position += step;
        while ((position >> 12) >= 28) {
            position -= 28u << 12;
            std::memmove(history.s, history.s + 28, kSincTaps * sizeof(std::int16_t));
            std::memcpy(history.s + kSincTaps, v.buffer + 28, 28 * sizeof(std::int16_t));
            std::memmove(v.buffer, v.buffer + 28, 28 * sizeof(std::int16_t));
            v.end |= block_end(v)[0];
            v.block[0] = v.block[1];
            block_end(v)[0] = block_end(v)[1];
            v.position = position;
            check_irq(v.block[0], 8);
            decode_block(v, v.buffer + 28);
        }
        update_envelope(v);
        const std::int32_t out = sample * v.env.level >> 15;
        if (raw) raw[n] = clamp16(out);
        // the volume sweeps step once per sample whatever the voice is sent to
        const std::int32_t vl = sweep_l ? volume(v.voll, v.vol[0]) : fixed_l, vr = sweep_r ? volume(v.volr, v.vol[1]) : fixed_r;
        const std::int32_t l = out * vl >> 15;
        const std::int32_t r = out * vr >> 15;
        if (fv) {
            fv->out[n] = high ? heard * v.env.level >> 15 : out;
            fv->vol[n][0] = vl;
            fv->vol[n][1] = vr;
            fv->samples = static_cast<std::uint8_t>(n + 1);
        }
        if (route.dry[0] & bit) dry[n][0] += l;
        if (route.dry[1] & bit) dry[n][1] += r;
        if (route.wet[0] & bit) wet[n][0] += l;
        if (route.wet[1] & bit) wet[n][1] += r;
    }
    v.position = position;
}

void feed_input(int core) {
    Core &k = g_cores[core];
    while (!k.transfers.empty() && k.input_count + 256 <= kInputFrames) {
        Transfer &t = k.transfers.front();
        const std::uint32_t chunk = std::min<std::uint32_t>(t.bytes, 1024);
        const std::uint32_t frames = std::max<std::uint32_t>(chunk / 4, 1);
        const std::uint8_t *src = ram_ptr(t.madr);
        static const char *const trace_pieces = std::getenv("PS2_TRACE_ADMA");  // "2": every piece the chip takes in, with the time (see dma())
        if (trace_pieces && trace_pieces[0] == '2')
            std::fprintf(stderr, "[adma-piece] %.5f s core %d reads 0x%06X (%u bytes), %u bytes of the block left, %u frames waiting\n",
                         static_cast<double>(kernel::now()) / 36864000.0, core, t.madr, chunk, t.bytes, k.input_count);
        // PS2_DUMP_ADMA=file (porting work): the sound exactly as the chip takes it in, piece by piece, at the moment it takes it
        static const char *const dump_adma = std::getenv("PS2_DUMP_ADMA");
        if (dump_adma) {
            if (std::FILE *f = std::fopen(dump_adma, "ab")) {
                std::fwrite(src, 1, chunk, f);
                std::fclose(f);
            }
        }
        for (std::uint32_t i = 0; i < frames; ++i) {
            std::int16_t l, r;
            std::memcpy(&l, src + i * 2, 2);
            std::memcpy(&r, src + chunk / 2 + i * 2, 2);
            const unsigned slot = (k.input_read + k.input_count + i) % kInputFrames;
            k.input[slot][0] = l;
            k.input[slot][1] = r;
            g_ram[kInputBase[core] + slot] = static_cast<std::uint16_t>(l);
            g_ram[kInputBase[core] + 0x200 + slot] = static_cast<std::uint16_t>(r);
        }
        k.input_count += frames;
        t.madr += chunk;
        t.bytes -= chunk;
        if (!t.bytes) {
            const int channel = t.channel;
            k.transfers.pop_front();
            if (channel >= 0) kernel::schedule(kernel::now() + 32, kernel::Job{kernel::kJobDmaDone, static_cast<std::uint32_t>(channel)});
        }
    }
}

void render_input(int core, const Routing &route, std::int32_t *dry, std::int32_t *wet, std::int16_t &raw_l, std::int16_t &raw_r) {
    Core &k = g_cores[core];
    if (!k.input_count) return;
    const unsigned slot = k.input_read;
    check_irq(kInputBase[core] + slot, 1);
    raw_l = k.input[slot][0];
    raw_r = k.input[slot][1];
    const std::int32_t l = k.input[slot][0] * static_cast<std::int16_t>(k.bvol[0]) >> 15, r = k.input[slot][1] * static_cast<std::int16_t>(k.bvol[1]) >> 15;
    dry[0] += l;
    dry[1] += r;
    if (route.input_wet[0]) wet[0] += l;
    if (route.input_wet[1]) wet[1] += r;
    k.input_read = (k.input_read + 1) % kInputFrames;
    --k.input_count;
}

std::int32_t master(std::uint16_t reg) { return reg & 0x8000u ? 0x7FFF : static_cast<std::int16_t>(reg << 1); }

// The reverb. The chip's reverb is the one of the first PlayStation's sound chip, written about in the public PlayStation hardware
// documentation (nocash's psx-spx, "SPU Reverb"): a short ring of memory (from ESA to the end given by EEA), two same-side and two
// cross-side reflections with a damping filter, four early echoes (combs) and two all-pass filters, once for the left and once for the
// right side. This version runs one step for every two output samples (24000 steps a second; the register values of the game are
// those of the first chip, counted in 16-bit words) and reads the sum of everything sent to it (the wet side of the mixer). Where
// each register sits (the 22 addresses from 0x2E4, the 10 volumes in the master block from 0x10) is read from what libsd writes:
// the values of its "Studio Large" preset (dAPF1 0x38C = 0xE3 * 4, volumes 6F60 4FA8 BCE0 4510 BEF0 A680 5680 52C0 8000 8000, which sit
// in the master block at 0x14 to 0x26 of each core; 0x10 and 0x12 are two more words nobody here uses).
// The master block from 0x10 on is kept in the unused end of the core's register array (0x3E0 on), so a saved state needs nothing new
// (a state saved before this existed has no volumes in it: its reverb stays silent until the game sets the reverb again).
enum { kRevAddress = 0x2E4, kRevVolume = 0x3E4 };
enum { kApf1Size, kApf2Size, kSameLDst, kSameRDst, kComb1L, kComb1R, kComb2L, kComb2R, kSameLSrc, kSameRSrc, kDiffLDst, kDiffRDst, kComb3L, kComb3R,
       kComb4L, kComb4R, kDiffLSrc, kDiffRSrc, kApf1LDst, kApf1RDst, kApf2LDst, kApf2RDst };
enum { kVolIir, kVolComb1, kVolComb2, kVolComb3, kVolComb4, kVolWall, kVolApf1, kVolApf2, kVolInL, kVolInR };

std::int32_t mul15(std::int32_t sample, std::uint16_t volume) { return sample * static_cast<std::int16_t>(volume) >> 15; }

// The 'out' of 32 samples for the 32 samples of the wet side 'in'. step_base counts the reverb steps from the start of the run.
void run_reverb(Core &k, std::uint64_t step_base, const std::int32_t (*in)[2], std::int32_t (*out)[2], std::int32_t (&last)[2]) {
    const auto reg32 = [&k](std::uint32_t off) { return static_cast<std::uint32_t>(k.regs[off >> 1]) << 16 | k.regs[(off + 2) >> 1]; };
    const std::uint32_t start = reg32(0x2E0) & kRamMask, end = ((static_cast<std::uint32_t>(k.regs[0x33C >> 1]) << 16) | 0xFFFFu) & kRamMask;
    const std::uint64_t size = end >= start ? end - start + 1u : 0u;
    if (size < 64) {
        for (unsigned n = 0; n < kBatch; ++n) out[n][0] = out[n][1] = 0;
        return;
    }
    std::uint32_t address[22];
    for (unsigned i = 0; i < 22; ++i) address[i] = reg32(kRevAddress + i * 4);
    const std::uint16_t *vol = &k.regs[kRevVolume >> 1];
    for (unsigned t = 0; t < kBatch / 2; ++t) {
        const std::uint64_t at = (step_base + t) % size;
        // a cell of the ring, 'offset' words away from where this step is (a step further on, the same cell is one nearer to the writer)
        const auto cell = [&](std::uint32_t offset, int adjust = 0) -> std::uint16_t & { return g_ram[start + (at + offset + size + adjust) % size]; };
        const std::int32_t in_l = mul15((in[t * 2][0] + in[t * 2 + 1][0]) / 2, vol[kVolInL]), in_r = mul15((in[t * 2][1] + in[t * 2 + 1][1]) / 2, vol[kVolInR]);
        const auto reflect = [&](std::int32_t input, std::uint32_t source, std::uint32_t target) {
            const std::int32_t before = static_cast<std::int16_t>(cell(target, -1));
            const std::int32_t sum = input + mul15(static_cast<std::int16_t>(cell(source)), vol[kVolWall]) - before;
            cell(target) = static_cast<std::uint16_t>(clamp16(mul15(sum, vol[kVolIir]) + before));
        };
        reflect(in_l, address[kSameLSrc], address[kSameLDst]);
        reflect(in_r, address[kSameRSrc], address[kSameRDst]);
        reflect(in_l, address[kDiffRSrc], address[kDiffLDst]);
        reflect(in_r, address[kDiffLSrc], address[kDiffRDst]);
        const auto side = [&](unsigned c1, unsigned c2, unsigned c3, unsigned c4, unsigned apf1, unsigned apf2) {
            std::int32_t o = mul15(static_cast<std::int16_t>(cell(address[c1])), vol[kVolComb1]) + mul15(static_cast<std::int16_t>(cell(address[c2])), vol[kVolComb2]) +
                             mul15(static_cast<std::int16_t>(cell(address[c3])), vol[kVolComb3]) + mul15(static_cast<std::int16_t>(cell(address[c4])), vol[kVolComb4]);
            o = clamp16(o);
            const std::uint32_t back1 = address[kApf1Size], back2 = address[kApf2Size];
            const std::int32_t d1 = static_cast<std::int16_t>(cell(address[apf1] + size - back1 % size));
            o = clamp16(o - mul15(d1, vol[kVolApf1]));
            cell(address[apf1]) = static_cast<std::uint16_t>(o);
            o = clamp16(mul15(o, vol[kVolApf1]) + d1);
            const std::int32_t d2 = static_cast<std::int16_t>(cell(address[apf2] + size - back2 % size));
            o = clamp16(o - mul15(d2, vol[kVolApf2]));
            cell(address[apf2]) = static_cast<std::uint16_t>(o);
            return clamp16(mul15(o, vol[kVolApf2]) + d2);
        };
        const std::int32_t left = side(kComb1L, kComb2L, kComb3L, kComb4L, kApf1LDst, kApf2LDst);
        const std::int32_t right = side(kComb1R, kComb2R, kComb3R, kComb4R, kApf1RDst, kApf2RDst);
        // two output samples for one step: halfway from the last step's result, then the new one
        out[t * 2][0] = (last[0] + left) / 2;
        out[t * 2][1] = (last[1] + right) / 2;
        out[t * 2 + 1][0] = left;
        out[t * 2 + 1][1] = right;
        last[0] = left;
        last[1] = right;
    }
}

// Each core streams every sample into fixed rings in SPU RAM, per core c at c*0x800: input L/R (core 1's input is core 0's
// output), voice 1, voice 3; at 0x1000+c*0x800: dry L/R, wet L/R. Those writes trip IRQA, and some games (Burnout 3:
// IRQA 0x400) use that as their audio clock. One range check per ring per batch keeps it cheap.
void write_rings(int core, const std::int16_t (*rings)[kBatch], std::uint64_t next_tick) {
    const auto pos = static_cast<std::uint32_t>(next_tick / (kBatch * kCyclesPerSample) % (kRingWords / kBatch) * kBatch);
    for (std::uint32_t r = 0; r < 8; ++r) {
        const std::uint32_t at = (r < 4 ? 0u : 0x1000u) + core * 0x800u + (r & 3u) * kRingWords + pos;
        for (unsigned n = 0; n < kBatch; ++n) g_ram[at + n] = static_cast<std::uint16_t>(rings[r][n]);
        check_irq(at, kBatch);
    }
}

// One batch of 32 samples: the voices, the input, the reverb, the mix, the rings - 'out' the chip's output. next_tick: the
// batch's moment (g_next_tick); extra: the port's own voices made already (PS2_SPU2_THREAD's sound thread), or null: g_mix
// called here. Runs on the game thread (tick) or the sound thread (PS2_SPU2_THREAD, below), never on both at once.
// bus (kBatch x ps2::kMaxAudioChannels): the batch for a device wider than stereo (S5); returns its channel count, 2 = only `out`.
unsigned mix_tick(std::uint64_t next_tick, const std::int32_t *extra, std::int16_t *out, std::int16_t *bus) {
    std::int32_t sum[2][kBatch][2] = {}, wet[2][kBatch][2] = {}, echo[2][kBatch][2] = {};
    std::int16_t rings[2][8][kBatch] = {};
    static std::int32_t last_echo[2][2] = {};
    static const bool count = std::getenv("PS2_SPU2_COUNT") != nullptr;
    static std::uint64_t ticks = 0, active = 0, phases[5] = {};
    // a mixer outside the chip: the batch's copy with the voices apart (the chip's own mix runs as ever: its rings and reverb are
    // in SPU RAM, where the IOP can look)
    static ps2::VoiceFrame frame;
    static auto &mixer = voice_mixer();
    ps2::VoiceFrame *const fr = mixer ? &frame : nullptr;
    if (fr) fr->voices = 0, fr->tick = next_tick;
    for (int c = 0; c < 2; ++c) {
        const Routing route = routing(g_cores[c]);
        for (int i = 0; i < 24; ++i) {
            Voice &v = g_cores[c].voices[i];
            if (!v.key_on && v.phase == kOff) continue;
            if (count) {
                ++active;
                ++phases[v.phase];
            }
            ps2::FrameVoice *fv = fr ? &fr->voice[fr->voices++] : nullptr;
            if (fv) fv->core = static_cast<std::uint8_t>(c);
            render_voice(v, static_cast<unsigned>(i), route, sum[c], wet[c], i == 1 ? rings[c][2] : i == 3 ? rings[c][3] : nullptr, fv);
        }
        std::int32_t dry_voices[kBatch][2];
        if (fr) std::memcpy(dry_voices, sum[c], sizeof dry_voices);
        for (unsigned n = 0; n < kBatch; ++n) {
            rings[c][4][n] = clamp16(sum[c][n][0]);
            rings[c][5][n] = clamp16(sum[c][n][1]);
        }
        std::int16_t unused[2];
        for (unsigned n = 0; n < kBatch; ++n)
            render_input(c, route, sum[c][n], wet[c][n], c ? unused[0] : rings[0][0][n], c ? unused[1] : rings[0][1][n]);
        if (route.reverb) {
            run_reverb(g_cores[c], next_tick / (2 * kCyclesPerSample), wet[c], echo[c], last_echo[c]);
            for (unsigned n = 0; n < kBatch; ++n) {
                rings[c][6][n] = clamp16(wet[c][n][0]);
                rings[c][7][n] = clamp16(wet[c][n][1]);
                sum[c][n][0] += echo[c][n][0] * master(g_cores[c].evol[0]) >> 15;
                sum[c][n][1] += echo[c][n][1] * master(g_cores[c].evol[1]) >> 15;
            }
        }
        if (fr) {
            // the bed: what the core added to its dry sum after the voices (the input, the reverb's return), as the difference
            for (unsigned n = 0; n < kBatch; ++n)
                for (int s = 0; s < 2; ++s)
                    fr->bed[c][n][s] = static_cast<std::int32_t>(static_cast<std::uint32_t>(sum[c][n][s]) - static_cast<std::uint32_t>(dry_voices[n][s]));
            fr->master[c][0] = master(g_cores[c].mvol[0]);
            fr->master[c][1] = master(g_cores[c].mvol[1]);
        }
    }
    std::int32_t mixed[kBatch * 2];
    for (unsigned n = 0; n < kBatch; ++n) {
        std::int32_t mix[2] = {};
        for (int c = 0; c < 2; ++c) {
            const std::int32_t l = sum[c][n][0] * master(g_cores[c].mvol[0]) >> 15, r = sum[c][n][1] * master(g_cores[c].mvol[1]) >> 15;
            if (!c) {
                rings[1][0][n] = clamp16(l);
                rings[1][1][n] = clamp16(r);
            }
            mix[0] += l;
            mix[1] += r;
        }
        mixed[n * 2] = mix[0], mixed[n * 2 + 1] = mix[1];
    }
    if (fr) {
        // (the port's voices apart too: made into zeros, then added - they only ever add: the same sum)
        std::int32_t ex[kBatch * 2] = {};
        if (extra) std::memcpy(ex, extra, sizeof ex);
        else if (g_mix) g_mix(ex, kBatch);
        for (unsigned n = 0; n < kBatch * 2; ++n) mixed[n] += ex[n];
        std::memcpy(fr->extra, ex, sizeof ex);
    } else if (extra) {
        for (unsigned n = 0; n < kBatch * 2; ++n) mixed[n] += extra[n];  // (they only ever add: the same sum)
    } else if (g_mix) {
        g_mix(mixed, kBatch);  // the game port's own voices
    }
    for (unsigned n = 0; n < kBatch * 2; ++n) out[n] = clamp16(mixed[n]);
    // (S5) a device wider than stereo gets the whole bus: the mixer's when it takes it, else the stereo in front left / right
    const unsigned channels = bus ? std::min(ps2::audio_layout(), ps2::kMaxAudioChannels) : 2u;
    t_bus = channels > 2 ? bus : nullptr, t_bus_taken = false;
    if (fr) mixer(*fr, out);  // the mixer's stereo replaces the chip's (PS2_DUMP_AUDIO / the device get it)
    if (t_bus && !t_bus_taken)
        for (unsigned n = 0; n < kBatch; ++n)
            for (unsigned c = 0; c < channels; ++c) bus[n * channels + c] = c < 2 ? out[n * 2 + c] : 0;
    t_bus = nullptr;
    write_rings(0, rings[0], next_tick);
    write_rings(1, rings[1], next_tick);
    if (count && ++ticks % 15000 == 0)
        std::fprintf(stderr, "[spu2] %.1f voices per batch (attack %.1f decay %.1f sustain %.1f release %.1f)\n", static_cast<double>(active) / ticks,
                     static_cast<double>(phases[1]) / ticks, static_cast<double>(phases[2]) / ticks, static_cast<double>(phases[3]) / ticks, static_cast<double>(phases[4]) / ticks);
    return channels;
}

void tick() {
    const cost::Timer time_it(cost::kSpuTick);
    std::int16_t out[kBatch * 2], bus[kBatch * ps2::kMaxAudioChannels];
    const unsigned channels = mix_tick(g_next_tick, nullptr, out, bus);
    if (!g_first_tick) g_first_tick = kernel::now();
    g_last_tick = kernel::now();
    g_chip_wav.write(out, kBatch);
    g_out_wav.write(out, kBatch);
    if (g_sink_layout) g_sink_layout(channels > 2 ? bus : out, kBatch, channels);
    else if (g_sink) g_sink(channels > 2 ? bus : out, kBatch);
    feed_input(0);
    feed_input(1);
    g_next_tick += kBatch * kCyclesPerSample;
    kernel::schedule(g_next_tick, kernel::Job{kernel::kJobSpuTick});
}

void keep_ticking() {
    if (g_tick_pending) return;
    g_tick_pending = true;
    g_next_tick = kernel::now() + kBatch * kCyclesPerSample;
    kernel::schedule(g_next_tick, kernel::Job{kernel::kJobSpuTick});
}

std::uint32_t set_hi(std::uint32_t address, std::uint32_t v) { return ((v & 0xFu) << 16) | (address & 0xFFFFu); }
std::uint32_t set_lo(std::uint32_t address, std::uint32_t v) { return (address & 0xF0000u) | (v & 0xFFFFu); }

// PS2_SPU2_KEYON (D3, the lines never heard): a voice keyed on starts here at the next batch, up to 0.67 ms later; the chip's own starts
// within 2 samples. EA's STREAM keys a stream on, sleeps 40 us (SOUND_DelayKeyOnOff) and, when the whole line is in SPU RAM already (under
// 64 KB), reads ENVX at once: 0 = ended, the stream stopped (SOUND_CheckStreamSPUStatus) - the shorter radio and announcer lines dropped
// before their first sample. So a voice waiting for its batch answers its envelope 2 samples into the attack. PS2_SPU2_KEYON=0: the old answer.
bool key_on_seen() {
    static const bool on = os::env("PS2_SPU2_KEYON") != "0";
    return on;
}
std::uint32_t started_level(const Voice &v) {
    Envelope e{};
    for (int n = 0; n < 2; ++n) e.step((v.adsr1 >> 8) & 0x7F, false, v.adsr1 & 0x8000u);
    return static_cast<std::uint32_t>(e.level);
}

std::uint32_t read_voice(Core &k, std::uint32_t off) {
    if (off < 0x180u) {
        const Voice &v = k.voices[off >> 4];
        switch (off & 0xFu) {
        case 0x0: return v.voll;
        case 0x2: return v.volr;
        case 0x4: return v.pitch;
        case 0x6: return v.adsr1;
        case 0x8: return v.adsr2;
        case 0xA: return v.key_on && key_on_seen() ? started_level(v) : static_cast<std::uint32_t>(v.env.level);
        case 0xC: return static_cast<std::uint32_t>(v.vol[0].level);
        default: return static_cast<std::uint32_t>(v.vol[1].level);
        }
    }
    const Voice &v = k.voices[(off - 0x1C0u) / 12];
    const std::uint32_t nax = (v.block[0] + 1 + (v.position >> 14)) & kRamMask;
    switch ((off - 0x1C0u) % 12) {
    case 0: return v.ssa >> 16;
    case 2: return v.ssa & 0xFFFFu;
    case 4: return v.lsax >> 16;
    case 6: return v.lsax & 0xFFFFu;
    case 8: return nax >> 16;
    default: return nax & 0xFFFFu;
    }
}

// PS2_TRACE_SPU2 also reports the first few voice volumes written in sweep mode (bit 15), which fades a voice instead of setting it
bool trace_sweep(std::uint32_t value) {
    static const bool trace = std::getenv("PS2_TRACE_SPU2") != nullptr;
    static int reported = 0;
    return trace && (value & 0x8000u) && reported++ < 40;
}

void write_voice(Core &k, std::uint32_t off, std::uint32_t value) {
    if (off < 0x180u) {
        Voice &v = k.voices[off >> 4];
        switch (off & 0xFu) {
        case 0x0:
            if (trace_sweep(value)) std::fprintf(stderr, "[spu2] voice volume sweep L 0x%04X (voice %u)\n", value, off >> 4);
            v.voll = static_cast<std::uint16_t>(value);
            if (!(value & 0x8000u)) v.vol[0].level = static_cast<std::int16_t>(value << 1);
            break;
        case 0x2:
            if (trace_sweep(value)) std::fprintf(stderr, "[spu2] voice volume sweep R 0x%04X (voice %u)\n", value, off >> 4);
            v.volr = static_cast<std::uint16_t>(value);
            if (!(value & 0x8000u)) v.vol[1].level = static_cast<std::int16_t>(value << 1);
            break;
        case 0x4: v.pitch = static_cast<std::uint16_t>(value); break;
        case 0x6: v.adsr1 = static_cast<std::uint16_t>(value); break;
        case 0x8: v.adsr2 = static_cast<std::uint16_t>(value); break;
        case 0xA: v.env.level = static_cast<std::int16_t>(value); break;
        default: break;
        }
        return;
    }
    Voice &v = k.voices[(off - 0x1C0u) / 12];
    switch ((off - 0x1C0u) % 12) {
    case 0: v.ssa = set_hi(v.ssa, value); break;
    case 2: v.ssa = set_lo(v.ssa, value); break;
    case 4: v.lsax = set_hi(v.lsax, value); v.lsax_written = true; break;
    case 6: v.lsax = set_lo(v.lsax, value); v.lsax_written = true; break;
    case 8: v.next = set_hi(v.next, value); break;
    default: v.next = set_lo(v.next, value); break;
    }
}

void key(Core &k, std::uint32_t mask, bool on) {
    for (int i = 0; i < 24; ++i) {
        if (!(mask & (1u << i))) continue;
        Voice &v = k.voices[i];
        if (on) v.key_on = true;
        else if (v.key_on) v.key_on = false;
        else if (v.phase != kOff) v.phase = kRelease;
    }
}

std::uint32_t read_core(int core, std::uint32_t off) {
    Core &k = g_cores[core];
    if (off < 0x180u || (off >= 0x1C0u && off < 0x2E0u)) return read_voice(k, off);
    switch (off) {
    case 0x19A: return k.attr;
    case 0x19C: return k.irqa >> 16;
    case 0x19E: return k.irqa & 0xFFFFu;
    case 0x1A8: return k.tsa >> 16;
    case 0x1AA: return k.tsa & 0xFFFFu;
    case 0x1B0: return k.admas;
    case 0x340:
    case 0x342: {
        std::uint32_t endx = 0;
        for (int i = 0; i < 24; ++i)
            if (k.voices[i].end) endx |= 1u << i;
        return off == 0x340 ? endx & 0xFFFFu : endx >> 16;
    }
    case 0x344: return 0x80u;
    default: return k.regs[off >> 1];
    }
}

void write_core(int core, std::uint32_t off, std::uint32_t value) {
    Core &k = g_cores[core];
    static const bool trace = std::getenv("PS2_TRACE_SPU2") != nullptr;
    if (trace && off >= 0x180u && !(off >= 0x1C0u && off < 0x2E0u) && off != 0x1AC)
        std::fprintf(stderr, "[spu2] %.3f s core %d reg 0x%03X = 0x%04X\n", g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0, core, off,
                     value);
    if (off < 0x180u || (off >= 0x1C0u && off < 0x2E0u)) {
        write_voice(k, off, value);
        return;
    }
    k.regs[off >> 1] = static_cast<std::uint16_t>(value);
    switch (off) {
    case 0x19A:
        k.attr = static_cast<std::uint16_t>(value);
        if (!(value & 0x40u)) k.irq = false;
        break;
    case 0x19C: k.irqa = set_hi(k.irqa, value); break;
    case 0x19E: k.irqa = set_lo(k.irqa, value); break;
    case 0x1A0: key(k, value, true); break;
    case 0x1A2: key(k, value << 16, true); break;
    case 0x1A4: key(k, value, false); break;
    case 0x1A6: key(k, value << 16, false); break;
    case 0x1A8: k.tsa = set_hi(k.tsa, value); break;
    case 0x1AA: k.tsa = set_lo(k.tsa, value); break;
    case 0x1AC:
        check_irq(k.tsa, 1);
        g_ram[k.tsa] = static_cast<std::uint16_t>(value);
        k.tsa = (k.tsa + 1) & kRamMask;
        break;
    case 0x1B0:
        k.admas = static_cast<std::uint16_t>(value);
        if (!value) k.input_count = k.input_read = 0;
        break;
    case 0x340:
        for (int i = 0; i < 16; ++i) k.voices[i].end = false;
        break;
    case 0x342:
        for (int i = 16; i < 24; ++i) k.voices[i].end = false;
        break;
    default: break;
    }
}

std::uint16_t *master_reg(int core, std::uint32_t off) {
    Core &k = g_cores[core];
    switch (off) {
    case 0x0: return &k.mvol[0];
    case 0x2: return &k.mvol[1];
    case 0x4: return &k.evol[0];
    case 0x6: return &k.evol[1];
    case 0x8: return &k.avol[0];
    case 0xA: return &k.avol[1];
    case 0xC: return &k.bvol[0];
    case 0xE: return &k.bvol[1];
    case 0x10: case 0x12: case 0x14: case 0x16: case 0x18: case 0x1A: case 0x1C: case 0x1E: case 0x20: case 0x22: case 0x24: case 0x26:
        return &k.regs[(0x3E0 >> 1) + (off - 0x10) / 2];
    default: return nullptr;
    }
}

std::uint32_t read_global(std::uint32_t off) {
    switch (off) {
    case 0x7C0: return g_spdif_out;
    case 0x7C2: return (g_cores[0].irq ? 4u : 0u) | (g_cores[1].irq ? 8u : 0u);
    case 0x7C6: return g_spdif_mode;
    case 0x7C8: return g_spdif_media;
    default: return 0;
    }
}

void write_global(std::uint32_t off, std::uint32_t value) {
    switch (off) {
    case 0x7C0: g_spdif_out = static_cast<std::uint16_t>(value); break;
    case 0x7C6: g_spdif_mode = static_cast<std::uint16_t>(value); break;
    case 0x7C8: g_spdif_media = static_cast<std::uint16_t>(value); break;
    default: break;
    }
}

// PS2_SPU2_WRITE_LOG=<file> (H125 step 5's check: the native STREAM must give the chip the same stream): every 16-bit register
// write and every DMA into SPU RAM the IOP makes, with the IOP's clock (36.864 MHz cycles), as it makes them - the same with
// the sound thread on or off. Lines: "<cycle> w <offset> <value>" / "<cycle> d <core> <IOP address> <words> <fnv1a of the
// bytes> <to SPU 1 / from 0>" (where in SPU RAM follows from the TSA writes before it: the chip's state is the sound thread's)
std::FILE *write_log() {
    static std::FILE *const f = [] {
        const char *path = std::getenv("PS2_SPU2_WRITE_LOG");
        return path && *path ? std::fopen(path, "w") : nullptr;
    }();
    return f;
}

void log_write(std::uint32_t a, std::uint32_t v) {
    if (std::FILE *f = write_log()) std::fprintf(f, "%llu w %03X %04X\n", static_cast<unsigned long long>(kernel::now()), a & 0x7FEu, v & 0xFFFFu);
}

void log_dma(int core, std::uint32_t madr, std::uint32_t words, bool to_spu) {
    std::FILE *f = write_log();
    if (!f) return;
    std::uint32_t h = 2166136261u;
    for (std::uint32_t i = 0; i < words * 4; ++i) h = (h ^ *ram_ptr(madr + i)) * 16777619u;
    std::fprintf(f, "%llu d %d %06X %u %08X %d\n", static_cast<unsigned long long>(kernel::now()), core, madr, words, h, to_spu ? 1 : 0);
}

// A 16-bit register write (write() without the ticking and the 32-bit split): the game thread's, or the sound thread's
// from the queue (PS2_SPU2_THREAD)
void write_impl(std::uint32_t a, std::uint32_t v) {
    const std::uint32_t off = a & 0x7FEu;
    v &= 0xFFFFu;
    static auto &tap = register_tap();
    if (tap) tap(off, v);
    if (off < 0x760u) write_core((off & 0x400u) ? 1 : 0, off & 0x3FEu, v);
    else if (off < 0x7B0u) {
        if (std::uint16_t *reg = master_reg((off - 0x760u) / 0x28, (off - 0x760u) % 0x28)) *reg = static_cast<std::uint16_t>(v);
        static const bool trace = std::getenv("PS2_TRACE_SPU2") != nullptr;
        if (trace)
            std::fprintf(stderr, "[spu2] %.3f s core %u master reg 0x%02X = 0x%04X\n", g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0,
                         (off - 0x760u) / 0x28, (off - 0x760u) % 0x28, v);
    } else write_global(off, v);
}

// dma()'s copy into SPU RAM (not ADMA), from the IOP's bytes as they were when the DMA came
void dma_in(int core, const std::uint8_t *src, std::uint32_t words) {
    Core &k = g_cores[core];
    const std::uint32_t halfwords = words * 2;
    check_irq(k.tsa, halfwords);
    for (std::uint32_t i = 0; i < halfwords; ++i) std::memcpy(&g_ram[(k.tsa + i) & kRamMask], src + i * 2, 2);
    k.tsa = (k.tsa + halfwords) & kRamMask;
}

// ---- PS2_SPU2_THREAD (H125 step 2, NATIVE_ENGINE_PLAN.md "Phase 1"): the sound chip on a thread of its own ----
// The chip itself is unchanged and there is one of it: the same mix_tick(), write and DMA code on the same state, in the same
// order - only on another thread. The game thread (the IOP) queues what it does to the chip: its register writes, its DMAs
// into SPU RAM (the bytes copied when the DMA comes) and a job per batch (mix_tick at that batch's moment, the port's own
// voices made on the game thread as tick() makes them, their sum added); the sound thread runs the queue. Whenever the game
// thread looks at the chip - a register read (the IOP reads ENVX / NAX / ENDX in bursts, ~2 times a frame in a race), a DMA
// out of SPU RAM, a saved state, a dump - it first waits until the queue is done (split_sync), then reads the chip itself:
// what it sees is what tick() would have left at that moment. The chip's output comes back in the job and the game thread
// hands it on (the wav dumps, the sound device: their threads stay as they were) at its next batch, one batch (0.67 ms) later.
// The queue is used only while nothing the chip does reaches the IOP by itself: no interrupt enabled (a core's attribute bit
// 0x40) and no ADMA (the input DMAs: their transfers and their DMA-done timing come from the batches) - the game thread
// follows both from the writes it queues; otherwise it waits for the queue and runs the old tick() itself. In a race neither
// is on (PS2_SPU2_READS: 0 interrupts, 0 ADMA). PS2_TRACE_SPU2 / PS2_TRACE_ADMA keep the old way (their lines read the IOP's
// clock). On by default since the lead's listen test (2026-12-08: "it sounds good"); PS2_SPU2_THREAD=0: the old path alone,
// kept until the lead signs phase 1 off. Checked: PS2_DUMP_AUDIO identical.
constexpr unsigned kSlots = 64;  // batches in flight at most (~2.5 frames)

struct Op {
    std::uint32_t a, v;  // a write: address, value; a DMA: the core, the words (the bytes in Job::bytes from Op::at)
    std::size_t at;
    bool dma;
};

struct Job {
    std::vector<Op> ops;  // before the batch, in order
    std::vector<std::uint8_t> bytes;
    bool tick = false;
    std::uint64_t next_tick = 0;
    bool extra = false;
    std::int32_t mix[kBatch * 2] = {};
    std::int16_t out[kBatch * 2] = {};
    std::int16_t bus[kBatch * ps2::kMaxAudioChannels] = {};  // (S5) a device wider than stereo
    unsigned channels = 2;
};

struct Split {
    std::vector<Job> jobs = std::vector<Job>(kSlots);
    std::uint64_t head = 0, retired = 0;    // the game thread's: jobs handed over, jobs whose output it handed on
    std::atomic<std::uint64_t> published{0}, done{0};
    std::mutex m;
    std::condition_variable work, finished;
    bool stop = false;
    std::thread thread;
    bool on = false;                         // queueing now (the game thread's)
    std::uint16_t attr[2] = {}, admas[2] = {};  // the game thread's view of the two registers that decide it
    std::uint64_t waits = 0, batches = 0, wait_ns = 0;
    ~Split() {
        if (!thread.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(m);
            stop = true;
        }
        work.notify_one();
        thread.join();
    }
};
Split g_s;
// the sound thread's time for one batch (the chip + a mixer outside it), in 0.1 us steps: avg / p99 at the end (finish)
constexpr std::size_t kBatchBuckets = 2000;
std::uint64_t g_batch_ns[kBatchBuckets] = {};

bool split_wanted() {
    static const bool on = os::env("PS2_SPU2_THREAD") != "0" && !std::getenv("PS2_TRACE_SPU2") && !std::getenv("PS2_TRACE_ADMA");
    return on;
}

void split_loop() {
#ifdef __linux__
    pthread_setname_np(pthread_self(), "spu2");
#endif
    std::uint64_t d = 0;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(g_s.m);
            g_s.work.wait(lock, [&] { return g_s.stop || g_s.published.load(std::memory_order_acquire) != d; });
            if (g_s.stop) return;
        }
        while (d != g_s.published.load(std::memory_order_acquire)) {
            Job &j = g_s.jobs[d % kSlots];
            for (const Op &o : j.ops) {
                if (o.dma) dma_in(static_cast<int>(o.a), j.bytes.data() + o.at, o.v);
                else write_impl(o.a, o.v);
            }
            if (j.tick) {
                const auto t0 = std::chrono::steady_clock::now();
                j.channels = mix_tick(j.next_tick, j.extra ? j.mix : nullptr, j.out, j.bus);
                const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
                ++g_batch_ns[std::min<std::size_t>(static_cast<std::size_t>(ns) / 100u, kBatchBuckets - 1)];
            }
            g_s.done.store(++d, std::memory_order_release);
        }
        std::lock_guard<std::mutex> lock(g_s.m);  // (so a waiter cannot miss the notify between its check and its wait)
        g_s.finished.notify_all();
    }
}

// the finished batches' output handed on as tick() does it: the wav dumps, then the sound device
void split_retire() {
    const std::uint64_t d = g_s.done.load(std::memory_order_acquire);
    for (; g_s.retired < d; ++g_s.retired) {
        const Job &j = g_s.jobs[g_s.retired % kSlots];
        if (!j.tick) continue;
        g_chip_wav.write(j.out, kBatch);
        g_out_wav.write(j.out, kBatch);
        if (g_sink_layout) g_sink_layout(j.channels > 2 ? j.bus : j.out, kBatch, j.channels);
        else if (g_sink) g_sink(j.channels > 2 ? j.bus : j.out, kBatch);
    }
}

void split_publish() {
    ++g_s.head;
    {
        std::lock_guard<std::mutex> lock(g_s.m);
        g_s.published.store(g_s.head, std::memory_order_release);
    }
    g_s.work.notify_one();
    if (g_s.head - g_s.retired >= kSlots) {  // the next slot must be free (its output handed on) before it is filled
        std::unique_lock<std::mutex> lock(g_s.m);
        g_s.finished.wait(lock, [&] { return g_s.done.load(std::memory_order_acquire) > g_s.retired; });
        lock.unlock();
        split_retire();
    }
    Job &next = g_s.jobs[g_s.head % kSlots];
    next.ops.clear(), next.bytes.clear(), next.tick = false;
}

// The queue done: the chip is the game thread's to look at (until it queues again). The batches handed over are waited for
// (a batch is ~13 us: a short spin first, a sleep and a wake-up cost more); the writes queued since the last batch the game
// thread then makes itself - the sound thread is idle, and the IOP's write-then-read (the most common pattern) needs no
// hand-over at all.
void split_sync() {
    if (!g_s.thread.joinable()) return;
    if (g_s.done.load(std::memory_order_acquire) != g_s.head) {
        const auto from = std::chrono::steady_clock::now();
        ++g_s.waits;
        for (int spin = 0; spin < 4000 && g_s.done.load(std::memory_order_acquire) != g_s.head; ++spin) _mm_pause();
        if (g_s.done.load(std::memory_order_acquire) != g_s.head) {
            std::unique_lock<std::mutex> lock(g_s.m);
            g_s.finished.wait(lock, [&] { return g_s.done.load(std::memory_order_acquire) == g_s.head; });
        }
        g_s.wait_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
    }
    Job &open = g_s.jobs[g_s.head % kSlots];
    for (const Op &o : open.ops) {
        if (o.dma) dma_in(static_cast<int>(o.a), open.bytes.data() + o.at, o.v);
        else write_impl(o.a, o.v);
    }
    open.ops.clear(), open.bytes.clear();
    split_retire();
}

// leaving the queue (an interrupt or ADMA switched on, a state loaded, a reset): the chip back on the game thread alone
void split_leave() {
    if (!g_s.on) return;
    split_sync();
    g_s.on = false;
}

// queueing again from this batch on, if the chip has nothing that reaches the IOP by itself (the game thread's alone now)
bool split_enter() {
    if (!split_wanted()) return false;
    for (int c = 0; c < 2; ++c) {
        const Core &k = g_cores[c];
        if ((k.attr & 0x40u) || k.admas || !k.transfers.empty() || k.input_count) return false;
    }
    for (int c = 0; c < 2; ++c) g_s.attr[c] = g_cores[c].attr, g_s.admas[c] = g_cores[c].admas;
    if (!g_s.thread.joinable()) {
        g_s.thread = std::thread(split_loop);
        std::fprintf(stderr, "[spu2] the sound chip runs on its own thread (PS2_SPU2_THREAD=0: on the game thread)\n");
    }
    g_s.on = true;
    return true;
}

bool split_queueing() { return g_s.on && !((g_s.attr[0] | g_s.attr[1]) & 0x40u) && !g_s.admas[0] && !g_s.admas[1]; }

void split_write(std::uint32_t a, std::uint32_t v) {
    const std::uint32_t off = a & 0x7FEu;
    if (off < 0x760u) {  // (the two registers that decide the queue, as the chip will have them)
        const int c = (off & 0x400u) ? 1 : 0;
        if ((off & 0x3FEu) == 0x19A) g_s.attr[c] = static_cast<std::uint16_t>(v);
        if ((off & 0x3FEu) == 0x1B0) g_s.admas[c] = static_cast<std::uint16_t>(v);
    }
    g_s.jobs[g_s.head % kSlots].ops.push_back(Op{a, v & 0xFFFFu, 0, false});
}

void split_dma(int core, std::uint32_t madr, std::uint32_t words) {
    Job &j = g_s.jobs[g_s.head % kSlots];
    const std::size_t at = j.bytes.size();
    j.bytes.resize(at + words * 4);
    for (std::uint32_t i = 0; i < words * 2; ++i) std::memcpy(j.bytes.data() + at + i * 2, ram_ptr(madr + i * 2), 2);  // (as dma() reads them)
    j.ops.push_back(Op{static_cast<std::uint32_t>(core), words, at, true});
}

// a batch: queued (the game thread's side of tick() only), or tick() itself
void split_tick() {
    if (!split_queueing()) {
        split_leave();
        if (!split_enter()) {
            tick();
            return;
        }
    }
    const cost::Timer time_it(cost::kSpuTick);
    split_retire();
    Job &j = g_s.jobs[g_s.head % kSlots];
    j.tick = true;
    j.next_tick = g_next_tick;
    j.extra = static_cast<bool>(g_mix);
    if (j.extra) {
        std::fill(std::begin(j.mix), std::end(j.mix), 0);
        g_mix(j.mix, kBatch);  // the game port's own voices, made here as tick() makes them
    }
    if (!g_first_tick) g_first_tick = kernel::now();
    g_last_tick = kernel::now();
    ++g_s.batches;
    split_publish();
    // (feed_input: nothing to feed without ADMA)
    g_next_tick += kBatch * kCyclesPerSample;
    kernel::schedule(g_next_tick, kernel::Job{kernel::kJobSpuTick});
}

}

void reset() {
    kernel::register_job(kernel::kJobSpuTick, [](const kernel::Job &) { split_wanted() ? split_tick() : tick(); });
    split_leave();
    std::fill(g_ram.begin(), g_ram.end(), 0);
    for (Core &k : g_cores) k = Core{};
    if (register_tap()) register_tap()(kTapReset, 0);
    std::memset(g_block_end, 0, sizeof g_block_end);
    g_spdif_out = g_spdif_mode = g_spdif_media = 0;
    g_next_tick = 0;
    g_reverb_off = os::env("PS2_SPU2_REVERB") == "0";
    g_tick_pending = false;
    g_first_tick = g_last_tick = 0;
    const std::string chip = os::env("PS2_DUMP_AUDIO"), out = os::env("PS2_AUDIO_DUMP");
    if (!chip.empty() && g_chip_wav.open(chip)) std::fprintf(stderr, "[spu2] writing the sound chip's output to %s\n", chip.c_str());
    // the sink is set before the machine resets (host/window.cpp opens the sound device first)
    if (!out.empty() && out != chip && !g_sink && !g_sink_layout && g_out_wav.open(out)) std::fprintf(stderr, "[spu2] writing the sound to %s (no sound device)\n", out.c_str());
}

std::uint16_t *ram() {
    split_sync();
    return g_ram.data();
}

// PS2_SPU2_READS=1 (porting work, H125 step 2: what of the chip the IOP looks at): once every 600 frames of the chip, every
// register the IOP read (by offset, voices folded: v = voice register) and how often, the interrupts raised and the DMAs.
std::map<std::uint32_t, std::uint64_t> g_read_counts;
bool reads_on() {
    static const bool on = std::getenv("PS2_SPU2_READS") != nullptr;
    return on;
}
void count_read(std::uint32_t off) {
    std::uint32_t key = off;
    if (off < 0x760u) {
        const std::uint32_t o = off & 0x3FEu;
        if (o < 0x180u) key = 0x10000u | (off & 0x400u) | (o & 0xFu);
        else if (o >= 0x1C0u && o < 0x2E0u) key = 0x20000u | (off & 0x400u) | ((o - 0x1C0u) % 12);
    }
    ++g_read_counts[key];
    static std::uint64_t last = 0;
    if (g_last_tick - last < 36864000ull * 10) return;
    last = g_last_tick;
    std::string line;
    for (const auto &[k, n] : g_read_counts)
        line += k >= 0x20000u ? std::format(" c{}v+1C0+{}:{}", (k >> 10) & 1, k & 0xF, n) : k >= 0x10000u ? std::format(" c{}v+{:X}:{}", (k >> 10) & 1, k & 0xF, n) : std::format(" {:03X}:{}", k, n);
    std::fprintf(stderr, "[spu2-reads] 10 s: irqs %llu, dma in %llu out %llu adma %llu; reads%s\n", static_cast<unsigned long long>(g_irqs), static_cast<unsigned long long>(g_dma_in),
                 static_cast<unsigned long long>(g_dma_out), static_cast<unsigned long long>(g_adma), line.c_str());
    g_read_counts.clear();
    g_irqs = g_dma_in = g_dma_out = g_adma = 0;
}

std::uint32_t read(std::uint32_t a, unsigned size) {
    keep_ticking();
    const std::uint32_t off = a & 0x7FEu;
    if (reads_on()) count_read(off);
    if (g_s.on) split_sync();  // (what the IOP reads: the chip after everything queued before)
    std::uint32_t value = 0;
    if (off < 0x760u) value = read_core((off & 0x400u) ? 1 : 0, off & 0x3FEu);
    else if (off < 0x7B0u) {
        if (const std::uint16_t *reg = master_reg((off - 0x760u) / 0x28, (off - 0x760u) % 0x28)) value = *reg;
    } else value = read_global(off);
    if (size == 4) value |= read(a + 2, 2) << 16;
    return value;
}

void write(std::uint32_t a, std::uint32_t v, unsigned size) {
    keep_ticking();
    if (size == 4) {
        write(a, v & 0xFFFFu, 2);
        write(a + 2, v >> 16, 2);
        return;
    }
    log_write(a, v);
    if (split_queueing()) {
        split_write(a, v);
        return;
    }
    split_leave();
    write_impl(a, v);
}

void dma(int core, std::uint32_t madr, std::uint32_t words, bool to_spu, int channel) {
    keep_ticking();
    log_dma(core, madr, words, to_spu);
    if (to_spu && split_queueing()) {  // (not ADMA: split_queueing means no core has it on)
        ++g_dma_in;
        split_dma(core, madr, words);
        if (channel >= 0) kernel::schedule(kernel::now() + 64 + words / 4, kernel::Job{kernel::kJobDmaDone, static_cast<std::uint32_t>(channel)});
        return;
    }
    split_leave();
    Core &k = g_cores[core];
    if (to_spu && (k.admas & (1u << core))) {
        static const bool trace_adma = std::getenv("PS2_TRACE_ADMA") != nullptr;  // porting work: when each ADMA block starts, and the blocks
        if (trace_adma) std::fprintf(stderr, "[adma] core %d dma of %u bytes from 0x%06X at %.4f s, %u frames already waiting, %zu transfers queued\n", core, words * 4, madr,
                                                        g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0, k.input_count, k.transfers.size());
        ++g_adma;
        k.transfers.push_back(Transfer{madr, words * 4, channel});
        feed_input(core);
        return;
    }
    const std::uint32_t halfwords = words * 2;
    ++(to_spu ? g_dma_in : g_dma_out);
    if (to_spu) check_irq(k.tsa, halfwords);
    for (std::uint32_t i = 0; i < halfwords; ++i) {
        std::uint16_t *spu = &g_ram[(k.tsa + i) & kRamMask];
        std::uint8_t *iop = ram_ptr(madr + i * 2);
        if (to_spu) std::memcpy(spu, iop, 2);
        else std::memcpy(iop, spu, 2);
    }
    k.tsa = (k.tsa + halfwords) & kRamMask;
    if (channel >= 0) kernel::schedule(kernel::now() + 64 + words / 4, kernel::Job{kernel::kJobDmaDone, static_cast<std::uint32_t>(channel)});
}

// The game stopped the DMA channel of the core (the start bit written as 0): the auto-DMA blocks that were still waiting to go into the
// input buffer are dropped, as the stopped channel would not have sent them. Without this the old blocks stay in the queue, play ahead of
// the blocks of the next transfer and keep the stream one block off for as long as the game streams.
void dma_stop(int core) {
    split_sync();
    Core &k = g_cores[core];
    static const bool trace_adma = std::getenv("PS2_TRACE_ADMA") != nullptr;
    if (trace_adma && !k.transfers.empty())
        std::fprintf(stderr, "[adma] core %d dma stopped at %.4f s, %zu transfers dropped, %u frames waiting\n", core,
                     g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0, k.transfers.size(), k.input_count);
    k.transfers.clear();
}

void set_sink(std::function<void(const std::int16_t *, std::size_t)> sink) { g_sink = std::move(sink); }
void set_sink_layout(std::function<void(const std::int16_t *, std::size_t, unsigned)> sink) { g_sink_layout = std::move(sink); }
void set_mix(std::function<void(std::int32_t *, std::size_t)> mix) { g_mix = std::move(mix); }
void set_voice_quality(bool high) { g_high_voices.store(high, std::memory_order_relaxed); }
void set_voice_mixer(std::function<void(const ps2::VoiceFrame &, std::int16_t *)> mixer) { voice_mixer() = std::move(mixer); }
void set_register_tap(std::function<void(std::uint32_t, std::uint32_t)> tap) { register_tap() = std::move(tap); }
std::int16_t *bus_claim() {
    t_bus_taken = t_bus != nullptr;
    return t_bus;
}

void dump_voices() {
    split_sync();
    for (int c = 0; c < 2; ++c) {
        const Core &k = g_cores[c];
        std::fprintf(stderr, "[spu2] core %d master volume %04X %04X dry %04X %04X wet %04X %04X input %04X %04X attr %04X admas %04X\n", c, k.mvol[0], k.mvol[1], k.avol[0], k.avol[1],
                     k.evol[0], k.evol[1], k.bvol[0], k.bvol[1], k.attr, k.admas);
        std::fprintf(stderr, "[spu2] core %d registers from 0x180:", c);
        for (std::uint32_t off = 0x180; off < 0x400; off += 2)
            if (!(off >= 0x1C0 && off < 0x2E0) && k.regs[off >> 1]) std::fprintf(stderr, " %03X=%04X", off, k.regs[off >> 1]);
        std::fprintf(stderr, "\n");
    }
    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < 24; ++i) {
            const Voice &v = g_cores[c].voices[i];
            if (v.phase == kOff && !v.end) continue;
            const std::uint16_t header = g_ram[v.block[0] & kRamMask];
            std::fprintf(stderr, "[spu2] core %d voice %d phase %d ssa 0x%05X lsax 0x%05X block 0x%05X flags %X next 0x%05X pitch 0x%04X env %d end %d\n", c, i,
                         static_cast<int>(v.phase), v.ssa, v.lsax, v.block[0], header >> 8, v.next, v.pitch, v.env.level, v.end ? 1 : 0);
        }
}

// Called when the run ends (with PS2_DUMP_AUDIO set): closes the files the sound went into while it ran, the one path names
// included. A file left open is closed when the program exits normally, or keeps its last header update.
void dump_audio(const char *) {
    split_sync();
    g_chip_wav.close();
    g_out_wav.close();
}

}

namespace ps2::iop::spu2 {

void state(ps2::state::Stream &s) {
    split_leave();  // (the chip the game thread's alone; queueing again from the next batch)
    s.tag("spu2");
    s.vec(g_ram);
    for (Core &k : g_cores) {
        s.pod(k.voices);
        if (s.loading())
            for (const Voice &v : k.voices)
                for (int i = 0; i < 2; ++i) block_end(v)[i] = (g_ram[v.block[i] & kRamMask] >> 8) & 1u;
        s.pod(k.attr);
        s.pod(k.admas);
        s.pod(k.irqa);
        s.pod(k.tsa);
        s.pod(k.mvol);
        s.pod(k.bvol);
        s.pod(k.avol);
        s.pod(k.evol);
        s.pod(k.irq);
        s.pod(k.input);
        s.pod(k.input_read);
        s.pod(k.input_count);
        s.deque(k.transfers, [&s](Transfer &t) {
            s.pod(t.madr);
            s.pod(t.bytes);
            s.pod(t.channel);
        });
        s.pod(k.regs);
    }
    s.pod(g_spdif_out);
    s.pod(g_spdif_mode);
    s.pod(g_spdif_media);
    s.pod(g_next_tick);
    s.pod(g_tick_pending);
    if (s.loading() && register_tap()) {
        // (native audio S2a) the voice mirror told the state was replaced, then handed the loaded registers as writes (the key
        // on / off, ENDX and the TSA data port left out: they act, they are not state)
        auto &tap = register_tap();
        tap(kTapLost, 0);
        for (std::uint32_t c = 0; c < 2; ++c) {
            const Core &k = g_cores[c];
            const std::uint32_t at = c * 0x400u;
            for (std::uint32_t i = 0; i < 24; ++i) {
                const Voice &v = k.voices[i];
                const std::uint32_t regs[] = {v.voll, v.volr, v.pitch, v.adsr1, v.adsr2};
                for (std::uint32_t r = 0; r < 5; ++r) tap(at + i * 0x10u + r * 2u, regs[r]);
                const std::uint32_t addr = at + 0x1C0u + i * 12u;
                tap(addr, v.ssa >> 16), tap(addr + 2, v.ssa & 0xFFFFu), tap(addr + 4, v.lsax >> 16), tap(addr + 6, v.lsax & 0xFFFFu);
            }
            for (std::uint32_t off = 0x180; off < (c ? 0x360u : 0x400u); off += 2) {  // (core 1's from 0x360 on: the master block's addresses)
                if ((off >= 0x1C0 && off < 0x2E0) || (off >= 0x1A0 && off <= 0x1A6) || off == 0x1AC || off == 0x340 || off == 0x342) continue;
                tap(at + off, k.regs[off >> 1]);
            }
            tap(0x760u + c * 0x28u, k.mvol[0]), tap(0x762u + c * 0x28u, k.mvol[1]);
        }
    }
}

// The run's end: the queue done and its output handed on, the thread stopped (before the host's sound device goes)
void finish() {
    split_leave();
    if (!g_s.thread.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(g_s.m);
        g_s.stop = true;
    }
    g_s.work.notify_one();
    g_s.thread.join();
    std::fprintf(stderr, "[spu2] the sound thread ran %llu batches; the game thread waited for it %llu times, %.1f ms in all (%.4f ms a frame)\n",
                 static_cast<unsigned long long>(g_s.batches), static_cast<unsigned long long>(g_s.waits), static_cast<double>(g_s.wait_ns) / 1e6,
                 g_s.batches ? static_cast<double>(g_s.wait_ns) / 1e6 / (static_cast<double>(g_s.batches) / 25.0) : 0.0);
    std::uint64_t n = 0, sum = 0;
    for (std::size_t i = 0; i < kBatchBuckets; ++i) n += g_batch_ns[i], sum += g_batch_ns[i] * (i * 100 + 50);
    if (n) {
        const auto pct = [&](double q) {
            std::uint64_t seen = 0;
            for (std::size_t i = 0; i < kBatchBuckets; ++i)
                if ((seen += g_batch_ns[i]) >= static_cast<std::uint64_t>(q * static_cast<double>(n))) return static_cast<double>(i * 100 + 50) / 1000.0;
            return static_cast<double>(kBatchBuckets * 100) / 1000.0;
        };
        std::fprintf(stderr, "[spu2] a batch on the sound thread (the chip + a mixer outside it): avg %.2f us, p99 %.2f us, p99.9 %.2f us (%llu batches)\n",
                     static_cast<double>(sum) / static_cast<double>(n) / 1000.0, pct(0.99), pct(0.999), static_cast<unsigned long long>(n));
    }
}

}
