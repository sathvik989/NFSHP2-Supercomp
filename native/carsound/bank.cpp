// The game's car sound data, read from the disc (bank.hpp).

#include "bank.hpp"

#include "ps2/disc.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <optional>

namespace native::carsound {

namespace {

// PlayerEngineSound::Init's engineSubScript: the order of its engineSample[12] (load: l*, coast: c*; *x* the exhaust)
constexpr const char *kSuffix[kEngineSamples] = {"lelo", "lemd", "lehi", "lxlo", "lxmd", "lxhi",
                                                 "ceid", "cemd", "cehi", "cxid", "cxmd", "cxhi"};

std::uint32_t rd32(const std::vector<std::uint8_t> &d, std::size_t at) { std::uint32_t v; std::memcpy(&v, &d[at], 4); return v; }
std::uint16_t rd16(const std::vector<std::uint8_t> &d, std::size_t at) { std::uint16_t v; std::memcpy(&v, &d[at], 2); return v; }

// bStringHash (bWare): h = 0xFFFFFFFF; h = h * 33 + byte
std::uint32_t string_hash(const std::string &s) {
    std::uint32_t h = 0xFFFFFFFFu;
    for (unsigned char c : s) h = h * 33u + c;
    return h;
}

// ZDIR.BIN: 12-byte entries (hash, sector in ZZDATA.BIN, size)
struct Archive {
    bool ok = false;
    std::uint32_t base = 0;  // ZZDATA.BIN's first sector on the disc
    std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> files;
};

const Archive &archive() {
    static const Archive a = [] {
        Archive r;
        const auto dir = ps2::disc::find("NFSHP2/ZDIR.BIN"), data = ps2::disc::find("NFSHP2/ZZDATA.BIN");
        if (!dir || !data) return r;
        std::vector<std::uint8_t> d((dir->size + ps2::disc::kSector - 1) / ps2::disc::kSector * ps2::disc::kSector);
        if (!ps2::disc::read(dir->sector, static_cast<std::uint32_t>(d.size() / ps2::disc::kSector), d.data())) return r;
        for (std::size_t at = 0; at + 12 <= dir->size; at += 12)
            r.files.emplace(rd32(d, at), std::make_pair(rd32(d, at + 4), rd32(d, at + 8)));  // (a hash seen twice: the first)
        r.base = data->sector, r.ok = true;
        return r;
    }();
    return a;
}

std::optional<std::vector<std::uint8_t>> read_file(std::string path) {
    for (char &c : path) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const Archive &a = archive();
    const auto it = a.ok ? a.files.find(string_hash(path)) : a.files.end();
    if (it == a.files.end()) return std::nullopt;
    const auto [sector, size] = it->second;
    std::vector<std::uint8_t> d((size + ps2::disc::kSector - 1) / ps2::disc::kSector * ps2::disc::kSector);
    if (d.empty() || !ps2::disc::read(a.base + sector, static_cast<std::uint32_t>(d.size() / ps2::disc::kSector), d.data())) return std::nullopt;
    d.resize(size);
    return d;
}

// one SPU ADPCM sample from `at` to its end frame (flags 1; looped when that frame also repeats, flags 2)
void decode(const std::vector<std::uint8_t> &d, std::size_t at, std::size_t end, Sample &s) {
    static const int f0[5] = {0, 60, 115, 98, 122}, f1[5] = {0, 0, -52, -55, -60};
    int s1 = 0, s2 = 0;
    for (; at + 16 <= end; at += 16) {
        const int shift = d[at] & 0xF, filter = std::min(4, d[at] >> 4), flags = d[at + 1];
        if (flags & 4) s.loop = s.pcm.size();
        for (int i = 0; i < 28; ++i) {
            const int nib = (d[at + 2 + i / 2] >> ((i & 1) * 4)) & 0xF;
            int v = static_cast<std::int16_t>(nib << 12) >> shift;
            v += (s1 * f0[filter] + s2 * f1[filter] + 32) >> 6;
            v = std::clamp(v, -32768, 32767);
            s2 = s1, s1 = v;
            s.pcm.push_back(static_cast<float>(v) / 32768.0f);
        }
        if (flags & 1) {
            s.loops = (flags & 2) != 0;
            break;
        }
    }
    if (s.loop >= s.pcm.size()) s.loop = 0;
}

bool same(const char *a, const std::string &b) {
    std::size_t i = 0;
    for (; a[i] && i < b.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return !a[i] && i == b.size();
}

std::unique_ptr<Bank> load_bank(const std::string &base, const std::string &prefix) {
    const auto msh = read_file("SOUND\\" + base + ".MSH"), msb = read_file("SOUND\\" + base + ".MSB");
    if (!msh || !msb || msh->size() < 12) return nullptr;
    const std::uint32_t count = rd32(*msh, 8);
    struct Patch { char name[33]; std::uint32_t hz, volume, offset; };
    std::vector<Patch> patches;
    for (std::uint32_t i = 0; i < count && 12 + 52 * (i + 1) <= msh->size(); ++i) {
        const std::size_t o = 12 + 52 * i;
        Patch p{};
        std::memcpy(p.name, &(*msh)[o], 32);
        p.hz = rd16(*msh, o + 0x22), p.volume = rd16(*msh, o + 0x24), p.offset = rd32(*msh, o + 0x28);
        patches.push_back(p);
    }
    auto bank = std::make_unique<Bank>();
    int found = 0;
    for (int k = 0; k < kEngineSamples; ++k)
        for (std::size_t i = 0; i < patches.size(); ++i)
            if (same(patches[i].name, prefix + kSuffix[k])) {
                std::size_t end = msb->size();  // up to the next patch's data
                for (const Patch &q : patches)
                    if (q.offset > patches[i].offset) end = std::min<std::size_t>(end, q.offset);
                Sample &s = bank->engine[k];
                decode(*msb, patches[i].offset, end, s);
                s.rate = static_cast<float>(patches[i].hz ? patches[i].hz : 22050);
                s.volume = static_cast<float>(patches[i].volume) / 16383.0f;
                found += s.ok() ? 1 : 0;
                break;
            }
    bank->ok = found == kEngineSamples;
    std::fprintf(stderr, "[carsound] %s (%s): %d of %d engine samples\n", base.c_str(), prefix.c_str(), found, kEngineSamples);
    return bank;
}

}  // namespace

const Bank *engine_bank(const std::string &base_name, const std::string &prefix) {
    static std::map<std::string, std::unique_ptr<Bank>> banks;
    auto it = banks.find(base_name);
    if (it == banks.end()) it = banks.emplace(base_name, load_bank(base_name, prefix)).first;
    return it->second && it->second->ok ? it->second.get() : nullptr;
}

std::optional<std::vector<std::uint8_t>> read_game_file(const std::string &path) { return read_file(path); }

const Sample *bank_patch(const std::string &bank, const std::string &name) {
    // a bank's files, read once
    struct Files { std::optional<std::vector<std::uint8_t>> msh, msb; };
    static std::map<std::string, Files> files;
    static std::map<std::string, std::unique_ptr<Sample>> samples;
    const std::string key = bank + "/" + name;
    if (const auto it = samples.find(key); it != samples.end()) return it->second.get();
    auto [fit, fresh] = files.try_emplace(bank);
    if (fresh) fit->second.msh = read_file("SOUND\\" + bank + ".MSH"), fit->second.msb = read_file("SOUND\\" + bank + ".MSB");
    const auto &msh = fit->second.msh, &msb = fit->second.msb;
    std::unique_ptr<Sample> out;
    if (msh && msb && msh->size() >= 12) {
        const std::uint32_t count = rd32(*msh, 8);
        std::vector<std::uint32_t> offsets;
        for (std::uint32_t i = 0; i < count && 12 + 52 * (i + 1) <= msh->size(); ++i) offsets.push_back(rd32(*msh, 12 + 52 * i + 0x28));
        for (std::uint32_t i = 0; i < offsets.size(); ++i) {
            char n[33] = {};
            std::memcpy(n, &(*msh)[12 + 52 * i], 32);
            if (!same(n, name)) continue;
            std::size_t end = msb->size();  // up to the next patch's data
            for (const std::uint32_t q : offsets)
                if (q > offsets[i]) end = std::min<std::size_t>(end, q);
            out = std::make_unique<Sample>();
            if (offsets[i] < msb->size()) decode(*msb, offsets[i], end, *out);
            const std::uint16_t hz = rd16(*msh, 12 + 52 * i + 0x22);
            out->rate = static_cast<float>(hz ? hz : 22050);
            out->volume = static_cast<float>(rd16(*msh, 12 + 52 * i + 0x24)) / 16383.0f;
            if (!out->ok()) out.reset();
            break;
        }
    }
    std::fprintf(stderr, "[audio] %s/%s: %s\n", bank.c_str(), name.c_str(),
                 out ? std::format("{} samples, {:.0f} Hz, volume {:.3f}, {}", out->pcm.size(), out->rate, out->volume, out->loops ? "looped" : "once").c_str() : "not on the disc");
    return (samples[key] = std::move(out)).get();
}

const Curves *engine_curves() {
    static const Curves c = [] {
        Curves r;
        const char *names[2] = {"SOUND\\ENGINE.CTB", "SOUND\\ENGINE.LTB"};
        int ok = 0;
        for (int t = 0; t < 2; ++t) {
            const auto d = read_file(names[t]);
            if (!d || d->size() < 0x148) continue;
            for (int i = 0; i < 8; ++i) {
                r.patch[t][i] = static_cast<std::int8_t>((*d)[0x20 + i]);
                const std::size_t at = 0x128u + 4u * i + rd32(*d, 0x128u + 4u * i);
                if (r.patch[t][i] >= 0 && at + kLevels <= d->size()) std::memcpy(r.volume[t][i], &(*d)[at], kLevels);
                else r.patch[t][i] = -1;
            }
            ++ok;
        }
        r.ok = ok == 2;
        std::fprintf(stderr, "[carsound] engine tables (coast, load) %s\n", r.ok ? "read" : "NOT found");
        return r;
    }();
    return c.ok ? &c : nullptr;
}

}  // namespace native::carsound
