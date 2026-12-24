// See ps2/fit_log.hpp.

#include "ps2/fit_log.hpp"
#include "ps2/memory.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

namespace ps2::fit {

namespace {
constexpr std::uint32_t kPiece = 64u << 10, kFields = 60;

const std::string &folder() {
    static const std::string dir = [] { const char *v = std::getenv("PS2_FIT_DIR"); return std::string(v ? v : ""); }();
    return dir;
}
std::FILE *open_log(const char *name) {
    std::FILE *f = std::fopen((folder() + "/" + name).c_str(), "w");
    if (f) std::setvbuf(f, nullptr, _IOFBF, 1 << 16);
    return f;
}

std::FILE *inputs() {  // (the emulation thread's alone: the fields and the disc reads are both its)
    static std::FILE *const f = open_log("fit_inputs.log");
    return f;
}

// four lanes of 8 bytes: over 10 GB/s; `bytes` a multiple of 32 but for a disc read's, which are sectors (2048)
std::uint64_t sum(const void *data, std::size_t bytes) {
    const std::uint8_t *p = static_cast<const std::uint8_t *>(data);
    std::uint64_t h[4] = {0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull};
    for (std::size_t i = 0; i + 32 <= bytes; i += 32) {
        std::uint64_t w[4];
        std::memcpy(w, p + i, 32);
        for (int k = 0; k < 4; ++k) h[k] = (h[k] ^ w[k]) * 0x100000001B3ull, h[k] ^= h[k] >> 29;
    }
    std::uint64_t r = bytes;
    for (const std::uint64_t v : h) r = (r ^ v) * 0xFF51AFD7ED558CCDull, r ^= r >> 32;
    return r;
}

template <class Fn>
void math_line(std::FILE *f, const char *name, Fn fn, float lo, float hi) {
    constexpr int kBlocks = 64, kEach = 4096;
    std::fprintf(f, "%s", name);
    for (int b = 0; b < kBlocks; ++b) {
        float out[kEach];
        for (int i = 0; i < kEach; ++i) {
            volatile float x = lo + (hi - lo) * (static_cast<float>(b * kEach + i) / static_cast<float>(kBlocks * kEach));  // (volatile: the library's call, not the compiler's constant)
            out[i] = fn(x);
        }
        std::fprintf(f, " %016llx", static_cast<unsigned long long>(sum(out, sizeof out)));
    }
    std::fputc('\n', f);
}
void math_log() {
    std::FILE *f = open_log("fit_math.log");
    if (!f) return;
    const auto d = [](double (*fn)(double)) { return [fn](float x) { return static_cast<float>(fn(static_cast<double>(x))); }; };
    math_line(f, "identity", [](float x) { return x; }, -10.0f, 10.0f);  // (differs: the inputs themselves do)
    math_line(f, "sinf", [](float x) { return ::sinf(x); }, -10.0f, 10.0f);
    math_line(f, "cosf", [](float x) { return ::cosf(x); }, -10.0f, 10.0f);
    math_line(f, "tanf", [](float x) { return ::tanf(x); }, -1.5f, 1.5f);
    math_line(f, "asinf", [](float x) { return ::asinf(x); }, -1.0f, 1.0f);
    math_line(f, "acosf", [](float x) { return ::acosf(x); }, -1.0f, 1.0f);
    math_line(f, "atanf", [](float x) { return ::atanf(x); }, -50.0f, 50.0f);
    math_line(f, "atan2f", [](float x) { return ::atan2f(x, 3.0f - x * 0.7f); }, -10.0f, 10.0f);
    math_line(f, "sqrtf", [](float x) { return ::sqrtf(x); }, 0.0f, 1000.0f);
    math_line(f, "powf", [](float x) { return ::powf(x, 1.7f); }, 0.0f, 20.0f);
    math_line(f, "expf", [](float x) { return ::expf(x); }, -20.0f, 20.0f);
    math_line(f, "logf", [](float x) { return ::logf(x); }, 0.001f, 100.0f);
    math_line(f, "hypotf", [](float x) { return ::hypotf(x, 2.5f); }, -10.0f, 10.0f);
    math_line(f, "fmodf", [](float x) { return ::fmodf(x, 0.37f); }, -10.0f, 10.0f);
    math_line(f, "sin", d(::sin), -10.0f, 10.0f);
    math_line(f, "cos", d(::cos), -10.0f, 10.0f);
    math_line(f, "atan", d(::atan), -50.0f, 50.0f);
    math_line(f, "exp", d(::exp), -20.0f, 20.0f);
    math_line(f, "log", d(::log), 0.001f, 100.0f);
    std::fclose(f);
}
}  // namespace

bool on() {
    static const bool v = !folder().empty();
    return v;
}

void field(std::uint64_t frame, std::uint64_t cycles, const void *pads, std::size_t pads_size) {
    static std::FILE *const memory = (std::thread(math_log).detach(), open_log("fit_memory.log"));
    if (std::FILE *f = inputs()) {
        std::fprintf(f, "f %llu %llu ", static_cast<unsigned long long>(frame), static_cast<unsigned long long>(cycles));
        for (std::size_t i = 0; i < pads_size; ++i) std::fprintf(f, "%02x", static_cast<const std::uint8_t *>(pads)[i]);
        std::fputc('\n', f);
        if (frame % 60 == 0) std::fflush(f);
    }
    if (!memory) return;
    const std::uint32_t pieces = ram_size() / kPiece, each = (pieces + kFields - 1) / kFields, first = static_cast<std::uint32_t>(frame % kFields) * each;
    if (first < pieces) {
        std::fprintf(memory, "m %llu %u", static_cast<unsigned long long>(frame), first);
        for (std::uint32_t p = first; p < std::min(pieces, first + each); ++p)
            std::fprintf(memory, " %016llx", static_cast<unsigned long long>(sum(PS2_RAM + static_cast<std::size_t>(p) * kPiece, kPiece)));
        std::fputc('\n', memory);
    }
    if (frame % 60 == 0) std::fflush(memory);
}

void disc_read(std::uint64_t frame, std::uint64_t cycles, std::uint32_t sector, std::uint32_t count, const void *data, std::size_t bytes) {
    if (std::FILE *f = inputs())
        std::fprintf(f, "r %llu %llu %u %u %016llx\n", static_cast<unsigned long long>(frame), static_cast<unsigned long long>(cycles), sector, count,
                     static_cast<unsigned long long>(sum(data, bytes)));
}

}  // namespace ps2::fit
