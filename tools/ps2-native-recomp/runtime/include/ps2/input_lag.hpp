#pragma once

// PS2_INPUT_LAG=1 (stderr) or =<file> (off unless set): input lag of button presses, the whole chain, on the steady clock.
//   host     the host saw the change (set_pad_buttons: the window thread's pad / keyboard read, host/window.cpp poll_port)
//   latch    the emulation handed it to the game's controller port (system.cpp latch_pads, at the frame's vblank)
//   reaction the game reacted: a game-side signal the game port reports (reaction(), e.g. the player car's driver inputs
//            changing; native/port/input_lag.cpp for NFSHP2), the first one at or after the latch frame
//   present  the picture of the reaction's frame was presented: the first present posted at or after that frame
//            returned from the surface present (gs.cpp render_pending)
// A press with no reaction within kReactionFrames frames is reported with the first present after its latch frame instead
// ("no reaction"). Frames are the emulation's frame count (ps2::frame_count); a picture is matched by the frame its present was
// posted at, so the match is good to about one frame. On a replay the pad comes from the recording at the latch, so its presses are measured from there
// (host "-"). One line per press, and once a second the average and worst of each step.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>

namespace ps2::input_lag {

inline std::FILE *out() {
    static std::FILE *const f = [] {
        const char *v = std::getenv("PS2_INPUT_LAG");
        if (!v || !*v || !std::strcmp(v, "0")) return static_cast<std::FILE *>(nullptr);
        if (!std::strcmp(v, "1") || !std::strcmp(v, "stderr")) return stderr;
        std::FILE *file = std::fopen(v, "w");
        return file ? file : stderr;
    }();
    return f;
}
inline bool on() { return out() != nullptr; }

constexpr std::uint64_t kReactionFrames = 30;
using Clock = std::chrono::steady_clock;
inline double ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }

struct Press {
    int port;
    std::uint16_t buttons;          // the newly pressed ones
    bool has_host;
    Clock::time_point host, latch, reaction;
    std::uint64_t latch_frame, reaction_frame;
    bool reacted;
    Clock::time_point first;  // the first present after the latch frame (for a press with no reaction)
    std::uint64_t first_frame = 0;
    Clock::time_point shown;  // the first present after the reaction's frame
    std::uint64_t shown_frame = 0;
};

struct State {
    std::mutex lock;
    Clock::time_point host_at[2]{};  // the host's last new press per port, not yet latched
    std::uint16_t host_buttons[2] = {}, latched[2] = {};
    std::deque<Press> open;
    // this second's sums and worsts: host -> latch, latch -> reaction, reaction -> present, host (else latch) -> present
    Clock::time_point second = Clock::now();
    unsigned presses = 0, hosted = 0, reacted = 0;
    double sum[4] = {}, worst[4] = {};
};
inline State &state() {
    static State &s = *new State;  // never destroyed: the threads may still report at exit
    return s;
}

// Window thread (any host): the pad state it hands over, at the moment it read it.
inline void host_buttons(int port, std::uint16_t pressed) {
    if (!on() || port < 0 || port > 1) return;
    State &s = state();
    std::lock_guard hold(s.lock);
    if (pressed & ~s.host_buttons[port]) s.host_at[port] = Clock::now();
    s.host_buttons[port] = pressed;
}

// Emulation thread, at the vblank that gives the game the pad state of `port` (replay: the recorded one).
inline void latched(int port, std::uint16_t pressed, std::uint64_t frame, bool replay) {
    if (!on() || port < 0 || port > 1) return;
    State &s = state();
    std::lock_guard hold(s.lock);
    const std::uint16_t fresh = pressed & ~s.latched[port];
    s.latched[port] = pressed;
    if (!fresh) return;
    const bool has_host = !replay && s.host_at[port] != Clock::time_point{};
    s.open.push_back(Press{port, fresh, has_host, has_host ? s.host_at[port] : Clock::time_point{}, Clock::now(), {}, frame, 0, false, {}, 0, {}, 0});
    s.host_at[port] = {};
    if (s.open.size() > 64) s.open.pop_front();  // nothing presented (a paused window)
}

// Emulation thread, game port: the game reacted to input in game frame `frame` (its signal changed).
inline void reaction(std::uint64_t frame) {
    if (!on()) return;
    State &s = state();
    std::lock_guard hold(s.lock);
    for (Press &p : s.open)
        if (!p.reacted && !p.shown_frame && frame >= p.latch_frame && frame <= p.latch_frame + kReactionFrames) {
            p.reacted = true, p.reaction_frame = frame, p.reaction = Clock::now();
            break;
        }
}

// Render thread: the picture posted at emulation frame `frame` was presented (the surface present returned).
inline void presented(std::uint64_t frame) {
    if (!on()) return;
    State &s = state();
    std::lock_guard hold(s.lock);
    const Clock::time_point now = Clock::now();
    // a reaction's picture is the first present posted after the reaction's frame (the game draws that frame's picture during
    // it); without a reaction, once the game had its kReactionFrames, the first present after the latch frame
    for (Press &p : s.open) {
        if (!p.first_frame && frame > p.latch_frame) p.first = now, p.first_frame = frame;
        if (p.reacted && !p.shown_frame && frame > p.reaction_frame) p.shown = now, p.shown_frame = frame;
        if (!p.reacted && !p.shown_frame && frame > p.latch_frame + kReactionFrames) p.shown = p.first, p.shown_frame = p.first_frame;
    }
    while (!s.open.empty() && s.open.front().shown_frame) {  // in press order
        const Press &p = s.open.front();
        const Clock::time_point from = p.has_host ? p.host : p.latch, shown = p.shown;
        const std::uint64_t shown_frame = p.shown_frame;
        const double step[4] = {p.has_host ? ms(p.host, p.latch) : -1, p.reacted ? ms(p.latch, p.reaction) : -1,
                                p.reacted ? ms(p.reaction, shown) : -1, ms(from, shown)};
        char host[32] = "-", reacted[96] = "no reaction";
        if (p.has_host) std::snprintf(host, sizeof host, "%.1f ms", step[0]);
        if (p.reacted)
            std::snprintf(reacted, sizeof reacted, "%.1f ms (%llu frames), reaction -> present %.1f ms", step[1],
                          static_cast<unsigned long long>(p.reaction_frame - p.latch_frame), step[2]);
        std::fprintf(out(), "[input-lag] port %d press %04X at frame %llu, presented with frame %llu: host -> latch %s, latch -> reaction %s, %s -> present %.1f ms\n",
                     p.port + 1, p.buttons, static_cast<unsigned long long>(p.latch_frame), static_cast<unsigned long long>(shown_frame), host, reacted,
                     p.has_host ? "host" : "latch", step[3]);
        ++s.presses;
        if (p.has_host) ++s.hosted;
        if (p.reacted) ++s.reacted;
        for (int k = 0; k < 4; ++k)
            if (step[k] >= 0) s.sum[k] += step[k], s.worst[k] = step[k] > s.worst[k] ? step[k] : s.worst[k];
        s.open.pop_front();
    }
    if (ms(s.second, now) < 1000.0) return;
    if (s.presses) {
        auto avg = [](double sum, unsigned n) { return n ? sum / n : 0.0; };
        std::fprintf(out(), "[input-lag] second to frame %llu: %u presses (%u from the host, %u reacted): host -> latch %.1f (worst %.1f) ms, latch -> reaction %.1f (%.1f), reaction -> present %.1f (%.1f), total %.1f (%.1f)\n",
                     static_cast<unsigned long long>(frame), s.presses, s.hosted, s.reacted, avg(s.sum[0], s.hosted), s.worst[0], avg(s.sum[1], s.reacted),
                     s.worst[1], avg(s.sum[2], s.reacted), s.worst[2], avg(s.sum[3], s.presses), s.worst[3]);
        std::fflush(out());
    }
    s.second = now, s.presses = s.hosted = s.reacted = 0;
    for (int k = 0; k < 4; ++k) s.sum[k] = s.worst[k] = 0;
}

}  // namespace ps2::input_lag
