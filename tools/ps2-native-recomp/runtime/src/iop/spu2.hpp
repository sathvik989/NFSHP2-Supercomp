#pragma once
#include "ps2/voice_frame.hpp"

#include <cstdint>
#include <functional>

namespace ps2::state {
class Stream;
}

namespace ps2::iop::spu2 {

void state(ps2::state::Stream &s);

void reset();
std::uint16_t *ram();
std::uint32_t read(std::uint32_t a, unsigned size);
void write(std::uint32_t a, std::uint32_t v, unsigned size);
void dma(int core, std::uint32_t madr, std::uint32_t words, bool to_spu, int channel);
void dma_stop(int core);
void dump_audio(const char *path);
void finish();  // the run ends: PS2_SPU2_THREAD's thread done and stopped
void dump_voices();
void set_sink(std::function<void(const std::int16_t *samples, std::size_t frames)> sink);
void set_sink_layout(std::function<void(const std::int16_t *samples, std::size_t frames, unsigned channels)> sink);
void set_mix(std::function<void(std::int32_t *lr, std::size_t frames)> mix);  // native voices added (ps2::set_audio_mix)
void set_voice_quality(bool high);  // ps2::set_audio_voice_quality
// (native audio S2a) every register write (offset 0..0x7FE, the 16-bit value) as the chip takes it; kTapReset / kTapLost
inline constexpr std::uint32_t kTapReset = 0xFFFFFFFFu, kTapLost = 0xFFFFFFFEu;
void set_register_tap(std::function<void(std::uint32_t off, std::uint32_t value)> tap);  // ps2::set_audio_register_tap
void set_voice_mixer(std::function<void(const ps2::VoiceFrame &frame, std::int16_t *out)> mixer);  // ps2::set_audio_voice_mixer
std::int16_t *bus_claim();  // ps2::audio_bus_claim (S5)

}
