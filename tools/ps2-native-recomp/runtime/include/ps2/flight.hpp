#pragma once

// The flight recorder's events (the lead, 2026-12-14: "theres 10 threads, could we extend it to answer more? maybe a little
// peek and poke by itself?"): what the runtime and the game port already measure, put on one time line beside the threads'
// stacks (host/window.cpp's recorder: PS2_FLIGHT=<ms>). A lock-free ring of the last 32768 events; note() is one relaxed
// load when the recorder is off. The recorder writes the events of a slow frame's window into its file
// (scripts/flight_report.py shows them with the stacks) and reads them for its triggers and its verdicts.

#include <atomic>
#include <cstdint>

namespace ps2::flight {

enum Channel : std::uint8_t {
    kFrame,       // an emulated frame ended: a = wall ms since the frame before, b = the emulation thread's wait for the window
    kPresent,     // a picture reached the screen (its moment): a = picture number, b = kind (0 new, 1 in-between, 2 repeat)
    kGpuPicture,  // a picture's GPU work came back: a = GPU ms, b = the game frame; tag = its largest kind of work
    kAlloc,       // the driver made a texture / buffer: a = ms it took, b = MB; tag = what
    kFaults,      // page faults since the sample before (the recorder, every 16 ms): a = minor, b = major (read from disk)
    kClock,       // the game thread's core: a = its clock in MHz, b = the core
    kSound,       // the sound device ran short: a = ms queued, b = 0
    kWait,        // a thread waited for another: a = ms, b = 0; tag = for what
    kDrawing,     // (H149) the drawing thread ended a picture: a = its busy ms (its waits not in it), b = the driver's ms in its submits; tag = how many, their CPU ms
    kMark,        // anything else worth seeing: a, b, tag as the caller says
    kChannels
};

struct Event {
    std::atomic<std::uint32_t> ready{0};
    std::uint8_t channel = 0;
    std::int32_t tid = 0;
    std::int64_t ns = 0;  // CLOCK_MONOTONIC (the steady clock's)
    double a = 0, b = 0;
    char tag[32] = {};
};

extern std::atomic<bool> g_on;
inline bool on() { return g_on.load(std::memory_order_relaxed); }
void start();  // the recorder turns the ring on

std::int64_t now_ns();
void note_at(std::int64_t ns, Channel channel, double a, double b = 0, const char *tag = nullptr);
inline void note(Channel channel, double a, double b = 0, const char *tag = nullptr) {
    if (on()) note_at(now_ns(), channel, a, b, tag);
}

// (2026-12-14, the lead: "we will use the flight recorder throughout the game, not just the 3d ingame stuff") where in the
// game a catch was - boot, menus, loading, the race: a game port names it (NFSHP2: native/flight_phase.cpp, the game's
// CurrentGameFlowState); without one, "game"
void set_phase_reader(const char *(*reader)());
const char *phase();

// THE POKES (the lead's "peek and poke"): engine switches the recorder may flip while the game runs, to test what it
// suspects - render / present side only, never game state (Original stays exact, the oracles mean what they did). A
// switch is made once where the code reads it (its environment value the start) and read through value() each use;
// `area` says which verdicts it may help ("presenter", "gpu", ...). PS2_FLIGHT_POKE=1 lets the recorder flip them.
struct Switch {
    const char *name = nullptr, *area = nullptr;
    int initial = 0, other = 1;  // its start, and the value an experiment tries (live_switch's -1: the opposite of the start)
    std::atomic<int> value{0};
};
Switch &live_switch(const char *name, const char *area, int initial, int other);
int switch_count();
Switch *switch_at(int i);

// the events in [from_ns, to_ns], oldest first
void each(std::int64_t from_ns, std::int64_t to_ns, void (*fn)(const Event &, void *), void *context);
const char *channel_name(std::uint8_t channel);

}  // namespace ps2::flight
