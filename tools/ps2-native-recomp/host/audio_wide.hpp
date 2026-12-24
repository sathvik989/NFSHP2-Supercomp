// The sound device with more than 8 channels (native audio, the speaker layouts with ceiling speakers or wides): SDL2 opens
// at most 8 and names them 7.1, so a wide layout goes out through ALSA instead (libasound loaded at run time; on a PipeWire
// desktop its "pipewire" device), the whole 9.1.4 with every channel labelled (snd_pcm_set_chmap):
//   FL FR FC LFE, back L R, front wide L R, side L R, ceiling front L R, ceiling back L R   (audio_layout.rs L914)
// A thread asks for blocks as SDL's device thread does (the same callback) and writes them; the device paces it.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

#if defined(__linux__) && __has_include(<alsa/asoundlib.h>)
#define PS2_AUDIO_WIDE 1
#include <alsa/asoundlib.h>
#include <dlfcn.h>

#include <atomic>
#include <cstdlib>
#include <thread>
#include <vector>
#endif

namespace ps2sound {

constexpr unsigned kWideChannels = 14;

class WideDevice {
public:
    using Fill = void (*)(void *, std::uint8_t *, int);  // SDL's callback
    ~WideDevice() { close(); }

#if defined(PS2_AUDIO_WIDE)
    // `node`: the sink to play to (a PipeWire node's name; empty: the default one)
    bool open(const std::string &node, Fill fill) {
        close();
        if (!load()) return false;
        const std::string device = node.empty() ? "pipewire" : "pipewire:NODE=\"" + node + "\"";
        if (const int e = open_(&pcm_, device.c_str(), SND_PCM_STREAM_PLAYBACK, 0); e < 0) return fail("open", e);
        // (soft resampling allowed, 60 ms of buffer: about what SDL's two 1024-frame blocks keep)
        if (const int e = params_(pcm_, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, kWideChannels, 48000, 1, 60000); e < 0) return fail("parameters", e);
        struct { unsigned channels; unsigned pos[kWideChannels]; } map = {kWideChannels,
            {SND_CHMAP_FL, SND_CHMAP_FR, SND_CHMAP_FC, SND_CHMAP_LFE, SND_CHMAP_RL, SND_CHMAP_RR, SND_CHMAP_FLW, SND_CHMAP_FRW, SND_CHMAP_SL, SND_CHMAP_SR,
             SND_CHMAP_TFL, SND_CHMAP_TFR, SND_CHMAP_TRL, SND_CHMAP_TRR}};
        if (const int e = chmap_(pcm_, reinterpret_cast<const snd_pcm_chmap_t *>(&map)); e < 0) return fail("channel labels", e);
        if (const int e = prepare_(pcm_); e < 0) return fail("prepare", e);
        run_ = true;
        thread_ = std::thread([this, fill] {
            std::vector<std::int16_t> block(kBlock * kWideChannels);
            while (run_) {
                fill(nullptr, reinterpret_cast<std::uint8_t *>(block.data()), static_cast<int>(block.size() * 2));
                for (snd_pcm_uframes_t at = 0; run_ && at < kBlock;) {
                    const snd_pcm_sframes_t n = write_(pcm_, block.data() + at * kWideChannels, kBlock - at);
                    if (n >= 0) at += static_cast<snd_pcm_uframes_t>(n);
                    else if (const int e = recover_(pcm_, static_cast<int>(n), 1); e < 0) {
                        std::fprintf(stderr, "[audio] the 14-channel device stopped: %s\n", error_(e));
                        run_ = false;
                    }
                }
            }
        });
        return true;
    }

    void close() {
        run_ = false;
        if (thread_.joinable()) thread_.join();
        if (pcm_) close_(pcm_);
        pcm_ = nullptr;
    }
    bool is_open() const { return pcm_ != nullptr; }

private:
    static constexpr snd_pcm_uframes_t kBlock = 512;

    bool fail(const char *what, int e) {
        std::fprintf(stderr, "[audio] 14 channels: %s: %s\n", what, error_(e));
        if (pcm_) close_(pcm_);
        pcm_ = nullptr;
        return false;
    }
    bool load() {
        static void *lib = dlopen("libasound.so.2", RTLD_NOW);
        if (!lib) return false;
        const auto get = [](auto &f, const char *name) { return (f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(dlsym(lib, name))) != nullptr; };
        return get(open_, "snd_pcm_open") && get(params_, "snd_pcm_set_params") && get(chmap_, "snd_pcm_set_chmap") && get(prepare_, "snd_pcm_prepare") &&
               get(write_, "snd_pcm_writei") && get(recover_, "snd_pcm_recover") && get(close_, "snd_pcm_close") && get(error_, "snd_strerror");
    }

    decltype(&snd_pcm_open) open_ = nullptr;
    decltype(&snd_pcm_set_params) params_ = nullptr;
    decltype(&snd_pcm_set_chmap) chmap_ = nullptr;
    decltype(&snd_pcm_prepare) prepare_ = nullptr;
    decltype(&snd_pcm_writei) write_ = nullptr;
    decltype(&snd_pcm_recover) recover_ = nullptr;
    decltype(&snd_pcm_close) close_ = nullptr;
    decltype(&snd_strerror) error_ = nullptr;
    snd_pcm_t *pcm_ = nullptr;
    std::thread thread_;
    std::atomic<bool> run_{false};
#else
    bool open(const std::string &, Fill) { return false; }
    void close() {}
    bool is_open() const { return false; }
#endif
};

}  // namespace ps2sound
