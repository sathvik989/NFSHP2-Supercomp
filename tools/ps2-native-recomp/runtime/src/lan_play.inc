// LAN play, step 0 (LAN_PLAY_PLAN.md; the lead, 2026-12-21): lockstep. Every machine runs the whole game; only the controllers travel. The emulation
// takes the pads over once a frame (latch_pads) and is the same on every machine given the same pads each frame, so here, each frame:
//   - this machine's pad is noted for frame F + delay and sent (UDP; a packet carries the last kSend frames, so a lost packet costs nothing),
//   - the frame waits until every machine's pad for frame F is here,
//   - session player n's port gets machine n's pad (ports 1 / 2; players 3 / 4 through the extra pads).
// Each game frame the game's own state (the cars, the random seed: native/port/gameplay_oracle.cpp lan_frame) is noted with its frame number, and the
// machines compare the states they both noted for the same frame (not a chain over the game frames: a machine that is late shows fewer of them - the
// same game on other frame numbers - and a chain called that different: three games on one machine, 2026-12-22)
// and the first difference is said. (Not the whole of memory: what a machine draws reaches render-side memory, and each draws its own view.)
//
//   PS2_LAN="<me>;<addr:port>;<addr:port>[;..]"   the session's machines in player order, the same list on all; me = 1 .. (which one this is)
//   PS2_LAN_DELAY=<frames>   2: the pad's delay (the same on all)        PS2_LAN_PAD=<n>   0: the host pad that drives this machine's player
// A machine not heard from for 5 s is lost: its pad stays as nothing pressed (two machines; with more, all must agree on the frame: step 2).

#ifdef __APPLE__
#include <pthread/qos.h>
#endif

namespace lan {

// (the lead, 2026-12-21: up to 16 devices, 16 players at most, up to 4 on a device) machines and players are two things: a machine brings 1 - 4
// pads (its local players, "addr:port*n" in the list); the session's players are the machines' pads in the list's order
constexpr int kMachines = 16, kPlayers = 16, kLocal = 4, kRing = 1024, kSend = 16, kChecks = 256;
constexpr std::uint32_t kMagic = 0x314C464Eu;  // "NFL1"
constexpr std::uint64_t kCheckFrames = 60;

struct Machine {
    sockaddr_in to{};
    PadSample pad[kRing][kLocal];   // its local players' pads
    int locals = 1, first = 0;      // how many players it brings; its first one's number in the session
    std::uint64_t at[kRing] = {};   // the frame each slot holds (0: none)
    std::uint64_t newest = 0;       // the newest frame heard
    std::chrono::steady_clock::time_point heard{};
    bool joined = false, lost = false, bye = false;  // bye: it said it leaves (leave())
    std::uint64_t check_at[kChecks] = {}, check_of[kChecks] = {};  // the game's state it noted, by frame (the ring's slot: frame % kChecks)
};
struct State {
    bool on = false;
    int me = 0, count = 0, fd = -1, local_pad = 0;
    std::uint64_t delay = 2, sent_newest = 0;  // sent_newest: the newest frame of this machine's pads sent
    Machine m[kMachines];
    std::uint64_t compared = 0;  // frames whose state was compared with another machine's since the last report
    std::uint64_t sample = 0, my_check_frame[kChecks] = {}, my_check[kChecks] = {};  // the game's state at the frames it was noted (gameplay()); sample: the newest
    bool different = false;
    // a race is on (the game thread says so each game frame): Start there never reaches the game - a press switches that player's pause, and a paused
    // player's pad is nothing pressed (the race goes on for the others; LAN_PLAY_PLAN.md, the lead 2026-12-21). From the agreed pads: the same on all.
    bool racing = false, paused[kPlayers] = {}, start_held[kPlayers] = {};
    int tap_start = 0;  // frames of Start still to go into this machine's pad (tap_start(): the pause panel's Resume)
    std::uint64_t waited_frames = 0;
    double waited_ms = 0, worst_ms = 0;
    // A session begun while the game runs (begin(); the lead 2026-12-21: the race starts the way the game starts a race, no new process): the pads
    // go by the GAME's step (step(): the game port calls it where the game reads its pads, with the step's number - the same on every machine
    // from the race's first step), not by the video frame: machines that reach the race at other moments still give step n the same pads.
    bool steps = false;
    std::uint64_t key = 0, reports = 0;  // the step under way (0: none yet); steps since the last report
    PadSample out[kPlayers];             // the players' pads of the step under way
    int players = 0, machine_of[kPlayers] = {}, slot_of[kPlayers] = {};  // the session's players: whose machine, which of its pads
    // the LAN recorder (below): the last kRec steps, the session's events, its counts
    struct Rec {
        std::uint64_t step = 0, state = 0;  // state: the game's own state noted in this step (gameplay(); 0 none)
        double at_ms = 0;                   // since the session began
        float waited_ms = 0;
        std::uint16_t waited_for = 0, paused = 0, lost = 0;  // waited_for / lost: bit m = machine m + 1; paused: bit k = player k + 1
        std::int16_t ahead[kMachines] = {};  // how many steps past this one machine k's pads were here when the step began (under 0: waited for)
        std::uint16_t buttons[kPlayers] = {};
        std::uint8_t axes[kPlayers][4] = {};
    };
    std::vector<Rec> rec;
    std::vector<std::string> events;
    std::chrono::steady_clock::time_point began{};
    std::uint64_t packets_out = 0, packets_in[kMachines] = {}, waits_for[kMachines] = {}, steps_all = 0, waited_all = 0, files = 0, slow_files = 0;
    double waited_all_ms = 0, worst_all_ms = 0;
    std::uint64_t first_different = 0;
};
State &g = *new State;

// The LAN recorder (the lead, 2026-12-21: "another version of flight recorder but for testing and debugging the LAN/Internet Races"): each step's time,
// wait (and for whom), every player's pad as the game got it, the game's state, and how far ahead each machine's pads were; the session's events
// (here / lost / left / paused / DIFFERENT / long waits). Written as text to states/lan_<date>_<time>_p<n>_<why>.txt (PS2_LAN_REC_DIR: another folder;
// PS2_LAN_REC=0: off) when the games differ, a machine is lost, a step waits over 500 ms (5 files a session at most) and when the session ends.
// scripts/lan_report.py reads one file, or two machines' files side by side (the first step whose pads or state differ).
constexpr std::size_t kRec = 7200;
bool rec_on() {
    static const bool v = [] { const char *e = std::getenv("PS2_LAN_REC"); return !(e && *e == '0'); }();
    return v;
}
double rec_ms() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g.began).count(); }
void event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void event(const char *fmt, ...) {
    char text[400];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "[lan] %s\n", text);
    if (!rec_on() || g.events.size() >= 4000) return;
    char line[480];
    std::snprintf(line, sizeof line, "%llu %.1f %s", static_cast<unsigned long long>(g.steps ? g.key : g_frames), rec_ms(), text);
    g.events.emplace_back(line);
}
void rec_write(const char *why) {
    if (!rec_on() || g.rec.empty() || g.files >= 12) return;
    ++g.files;
    const char *dir = std::getenv("PS2_LAN_REC_DIR");
    char stamp[64], path[600];
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    std::strftime(stamp, sizeof stamp, "%Y-%m-%d_%H-%M-%S", &tm);
    std::snprintf(path, sizeof path, "%s/lan_%s_p%d_%s.txt", dir && *dir ? dir : "states", stamp, g.me + 1, why);
    std::FILE *out = std::fopen(path, "w");
    if (!out) return static_cast<void>(std::fprintf(stderr, "[lan] the recorder cannot write %s\n", path));
    std::fprintf(out, "lan recorder 2\nwhy %s\nmachine %d of %d\nplayer %d of %d\ndelay %llu\nby %s\n", why, g.me + 1, g.count, g.m[g.me].first + 1, g.players, static_cast<unsigned long long>(g.delay), g.steps ? "steps" : "frames");
    std::fprintf(out, "steps %llu waited %llu waited_ms %.1f worst_ms %.1f seconds %.1f\n", static_cast<unsigned long long>(g.steps_all), static_cast<unsigned long long>(g.waited_all),
                 g.waited_all_ms, g.worst_all_ms, rec_ms() / 1000.0);
    std::fprintf(out, "first_different %llu\npackets_out %llu\n", static_cast<unsigned long long>(g.first_different), static_cast<unsigned long long>(g.packets_out));
    for (int k = 0; k < g.count; ++k)
        if (k != g.me)
            std::fprintf(out, "other %d players %d-%d packets_in %llu waited_for %llu lost %d left %d\n", k + 1, g.m[k].first + 1, g.m[k].first + g.m[k].locals,
                         static_cast<unsigned long long>(g.packets_in[k]), static_cast<unsigned long long>(g.waits_for[k]), g.m[k].lost ? 1 : 0, g.m[k].bye ? 1 : 0);
    std::fprintf(out, "events %zu (step, ms, what)\n", g.events.size());
    for (const std::string &e : g.events) std::fprintf(out, "e %s\n", e.c_str());
    std::fprintf(out, "rows (s step ms waited_ms waited_for paused lost state | each player: buttons axes | each machine: steps ahead)\n");
    std::uint64_t newest = 0;
    for (const State::Rec &r : g.rec) newest = std::max(newest, r.step);
    for (std::uint64_t f = newest >= kRec ? newest - kRec + 1 : 1; f <= newest; ++f) {
        const State::Rec &r = g.rec[f % kRec];
        if (r.step != f) continue;
        std::fprintf(out, "s %llu %.1f %.1f %X %X %X %016llX", static_cast<unsigned long long>(f), r.at_ms, static_cast<double>(r.waited_ms), r.waited_for, r.paused, r.lost,
                     static_cast<unsigned long long>(r.state));
        for (int k = 0; k < g.players; ++k) std::fprintf(out, " | %04X %02X%02X%02X%02X", r.buttons[k], r.axes[k][0], r.axes[k][1], r.axes[k][2], r.axes[k][3]);
        std::fputs(" |", out);
        for (int k = 0; k < g.count; ++k) std::fprintf(out, " %d", r.ahead[k]);
        std::fputc('\n', out);
    }
    std::fclose(out);
    std::fprintf(stderr, "[lan] the recorder's file (%s): %s (scripts/lan_report.py)\n", why, path);
}
std::uint64_t clock_now() { return g.steps ? g.key : g_frames; }  // what the pads and the states are numbered by

void put(std::uint8_t *b, const PadSample &s) {
    b[0] = static_cast<std::uint8_t>(s.buttons), b[1] = static_cast<std::uint8_t>(s.buttons >> 8), std::memcpy(b + 2, s.axes, 4), b[6] = s.l2, b[7] = s.r2, b[8] = s.connected ? 1 : 0;
}
PadSample get(const std::uint8_t *b) {
    PadSample s;
    s.buttons = static_cast<std::uint16_t>(b[0] | b[1] << 8), std::memcpy(s.axes, b + 2, 4), s.l2 = b[6], s.r2 = b[7], s.connected = b[8] != 0;
    return s;
}
PadSample nothing() {
    PadSample s;
    s.connected = true;
    return s;
}

bool start(const std::string &spec) {
    if (spec.empty()) return false;
    std::vector<std::string> parts;
    for (std::size_t at = 0; at <= spec.size();) {
        const std::size_t end = std::min(spec.find(';', at), spec.size());
        parts.push_back(spec.substr(at, end - at));
        at = end + 1;
    }
    g.me = std::atoi(parts[0].c_str()) - 1, g.count = static_cast<int>(parts.size()) - 1;
    if (g.count < 2 || g.count > kMachines || g.me < 0 || g.me >= g.count) {
        std::fprintf(stderr, "[lan] PS2_LAN=\"%s\": not \"<me>;<addr:port>;<addr:port>[;..]\" with 2 - %d machines: no session\n", spec.c_str(), kMachines);
        return false;
    }
    for (int k = 0; k < g.count; ++k) {
        const std::string &a = parts[static_cast<std::size_t>(k) + 1];
        const std::size_t colon = a.rfind(':');
        g.m[k].to.sin_family = AF_INET;
        const std::size_t star = a.rfind('*');  // "addr:port*n": n players on that machine (1 without)
        g.m[k].locals = star != std::string::npos && star > colon ? std::clamp(std::atoi(a.c_str() + star + 1), 1, kLocal) : 1;
        g.m[k].first = g.players;
        for (int j = 0; j < g.m[k].locals && g.players < kPlayers; ++j) g.machine_of[g.players] = k, g.slot_of[g.players] = j, ++g.players;
        if (g.m[k].first + g.m[k].locals > kPlayers) {
            std::fprintf(stderr, "[lan] more than %d players in the list: no session\n", kPlayers);
            return false;
        }
        if (colon == std::string::npos || inet_pton(AF_INET, a.substr(0, colon).c_str(), &g.m[k].to.sin_addr) != 1) {
            std::fprintf(stderr, "[lan] \"%s\" is not an address:port: no session\n", a.c_str());
            return false;
        }
        g.m[k].to.sin_port = htons(static_cast<std::uint16_t>(std::atoi(a.c_str() + colon + 1)));
    }
    g.fd = ps2::sock::open_udp();
    sockaddr_in here{};
    here.sin_family = AF_INET, here.sin_addr.s_addr = htonl(INADDR_ANY), here.sin_port = g.m[g.me].to.sin_port;
    if (g.fd < 0 || ps2::sock::bind_to(g.fd, here) != 0) {
        std::fprintf(stderr, "[lan] port %u cannot be opened (%s): no session\n", ntohs(here.sin_port), std::strerror(errno));
        return false;
    }
    const std::string d = os::env("PS2_LAN_DELAY"), p = os::env("PS2_LAN_PAD");
    if (!d.empty()) g.delay = std::min<std::uint64_t>(std::strtoull(d.c_str(), nullptr, 10), 30);
    if (!p.empty()) g.local_pad = std::clamp(std::atoi(p.c_str()), 0, kHostPads - 1);
    g.m[g.me].joined = true;
    std::fprintf(stderr, "[lan] a session of %d machines, this one player %d (port %u, host pad %d), the pads %llu frames late; %d players, %d on this machine\n", g.count,
                 g.m[g.me].first + 1, ntohs(here.sin_port), g.local_pad + 1, static_cast<unsigned long long>(g.delay), g.players, g.m[g.me].locals);
    return true;
}
bool on() {
    static const bool once = [] { return g.on = start(os::env("PS2_LAN")); }();  // (PS2_LAN: a session from the process's first frame, by the video frame)
    (void)once;
    return g.on;
}
void send_all(std::uint64_t newest, bool bye);
bool begin(const std::string &spec) {
    (void)on();
    if (g.on) return false;  // (a session is on already)
    if (g.fd >= 0) ps2::sock::shut(g.fd);
    g.~State(), new (&g) State;
    g.steps = true;
    g.on = start(spec);
    g.began = std::chrono::steady_clock::now();
    if (g.on && rec_on()) g.rec.assign(kRec, State::Rec{});
    if (!g.on && g.fd >= 0) ps2::sock::shut(g.fd), g.fd = -1;
    if (!g.on) g.steps = false;
    return g.on;
}
void end() {
    if (!g.on || !g.steps) return;
    for (int i = 0; i < 5; ++i) send_all(g.sent_newest, true);
    ps2::sock::shut(g.fd);
    event("the session is over");
    rec_write("end");
    g.fd = -1, g.on = false, g.steps = false;
}
bool by_steps() { return g.on && g.steps; }
PadSample pad_of(int player) { return player >= 0 && player < kPlayers ? g.out[player] : PadSample{}; }
int local_pad() { return g.local_pad; }
void gameplay(std::uint64_t hash) {  // (the game thread = the emulation's)
    const std::uint64_t f = clock_now();
    if (f == 0) return;
    g.my_check[f % kChecks] = hash, g.my_check_frame[f % kChecks] = f, g.sample = f;
    if (!g.rec.empty() && g.rec[f % kRec].step == f) g.rec[f % kRec].state = hash;
}
int player() { return g.m[g.me].first; }  // this machine's first player
int local_players() { return g.m[g.me].locals; }
int machines() { return g.count; }
bool paused(int player) { return player >= 0 && player < g.players && g.paused[player]; }
void racing(bool on) { g.racing = on; }
void tap_start() { if (g.tap_start == 0) g.tap_start = 3; }
int players() { return g.players; }
bool lost(int player) { return player >= 0 && player < g.players && g.m[g.machine_of[player]].lost; }

void send_all(std::uint64_t newest, bool bye = false);
void send_all(std::uint64_t newest, bool bye) {
    std::uint8_t b[32 + 9 * kLocal * kSend];
    const std::uint64_t first = newest >= kSend ? newest - kSend + 1 : 1, n = newest - first + 1;
    std::memcpy(b, &kMagic, 4);
    b[4] = static_cast<std::uint8_t>(g.me), b[5] = static_cast<std::uint8_t>(n), b[6] = bye ? 1 : 0, b[7] = static_cast<std::uint8_t>(g.m[g.me].locals);  // [6]: this machine leaves after these frames (leave())
    std::memcpy(b + 8, &newest, 8);
    if (!bye) g.sent_newest = newest;
    const std::uint64_t slot = g.sample % kChecks;
    std::memcpy(b + 16, &g.my_check_frame[slot], 8), std::memcpy(b + 24, &g.my_check[slot], 8);
    const Machine &mine = g.m[g.me];
    const std::uint64_t each = 9u * static_cast<std::uint64_t>(mine.locals);  // a frame's bytes: its local players' pads
    for (std::uint64_t k = 0; k < n; ++k)
        for (int j = 0; j < mine.locals; ++j) put(b + 32 + each * k + 9 * j, mine.at[(first + k) % kRing] == first + k ? mine.pad[(first + k) % kRing][j] : nothing());
    for (int k = 0; k < g.count; ++k)
        if (k != g.me && !g.m[k].lost) ps2::sock::send_to(g.fd, b, static_cast<std::size_t>(32 + each * n), g.m[k].to), ++g.packets_out;
}
// this machine leaves the race now: the others are told (a few times: UDP), with the last pads it sent
void leave() {
    if (!g.on || g.fd < 0) return;
    for (int i = 0; i < 5; ++i) send_all(g.sent_newest, true);
}
// the states this machine and machine k both noted for the same frame, among the last frames
void compare(Machine &m, int k) {
    if (g.different) return;
    for (std::uint64_t d = 1; d <= 32 && d < clock_now(); ++d) {
        const std::uint64_t f = clock_now() - d, slot = f % kChecks;
        if (m.check_at[slot] != f || g.my_check_frame[slot] != f) continue;
        if (g.my_check[slot] == m.check_of[slot]) {
            if (d == 16) ++g.compared;  // (each frame counted once)
            continue;
        }
        g.different = true, g.first_different = f;
        event("DIFFERENT: at frame %llu this machine's game is not player %d's machine's (state %016llX, theirs %016llX)",
              static_cast<unsigned long long>(f), m.first + 1, static_cast<unsigned long long>(g.my_check[slot]), static_cast<unsigned long long>(m.check_of[slot]));
        rec_write("different");
        return;
    }
}
void receive() {
    std::uint8_t b[32 + 9 * kLocal * kSend];
    for (;;) {
        const long got = ps2::sock::receive(g.fd, b, sizeof b);
        if (got < 32) return;
        std::uint32_t magic;
        std::memcpy(&magic, b, 4);
        const int from = b[4], n = b[5];
        if (magic != kMagic || from >= g.count || from == g.me || n > kSend) continue;
        Machine &m = g.m[from];
        const int each = 9 * m.locals;
        if (b[7] != m.locals || got < 32 + each * n) continue;  // (not this session's list)
        std::uint64_t newest;
        std::memcpy(&newest, b + 8, 8);
        ++g.packets_in[from];
        if (!m.joined) event("player %d's machine is here", m.first + 1);
        m.joined = true, m.heard = std::chrono::steady_clock::now();
        if (b[6] == 1 && !m.bye) m.bye = true, event("player %d left the race", m.first + 1);
        for (int k = 0; k < n; ++k) {
            const std::uint64_t f = newest - static_cast<std::uint64_t>(n - 1 - k);
            if (f + kRing <= clock_now() || m.at[f % kRing] == f) continue;
            for (int j = 0; j < m.locals; ++j) m.pad[f % kRing][j] = get(b + 32 + each * k + 9 * j);
            m.at[f % kRing] = f;
        }
        m.newest = std::max(m.newest, newest);
        std::uint64_t frame, check;
        std::memcpy(&frame, b + 16, 8), std::memcpy(&check, b + 24, 8);
        if (frame) m.check_at[frame % kChecks] = frame, m.check_of[frame % kChecks] = check;
    }
}

// frame (or step) f's pads into g.out: `mine_now` is this machine's, as the host holds it now
void exchange(std::uint64_t f, const PadSample *mine_now) {  // (mine_now: kLocal pads, this machine's players')
    for (int k = 0; k < g.count; ++k)
        if (k != g.me) compare(g.m[k], k);
    Machine &me = g.m[g.me];
    PadSample s[kLocal];
    for (int j = 0; j < kLocal; ++j) s[j] = j < me.locals ? mine_now[j] : nothing(), s[j].connected = true;
    // PS2_LAN_TEST_INPUT=1 (tests): this machine's player holds Cross and steers left / right by the field's number, another way each field - input that
    // tells at once when two machines' games take a field's pads in different steps
    if (static const bool test = std::getenv("PS2_LAN_TEST_INPUT") != nullptr; test) {
        for (int j = 0; j < me.locals; ++j) {
            std::uint64_t h = (f + 1) * 0x9E3779B97F4A7C15ull + static_cast<std::uint64_t>(me.first + j) * 0xD1B54A32D192ED03ull;
            h ^= h >> 29, h *= 0xBF58476D1CE4E5B9ull, h ^= h >> 32;
            s[j].buttons = static_cast<std::uint16_t>(0x4000u | ((h & 3u) == 0 ? 0x80u : (h & 3u) == 1 ? 0x20u : 0u));
        }
    }
    if (g.tap_start > 0) s[0].buttons |= 8u, --g.tap_start;
    else if (g.tap_start < 0) s[0].buttons &= static_cast<std::uint16_t>(~8u), ++g.tap_start;  // (then a few frames without it: a held key is a new press after)
    // (a step the game did not ask for - none now, joysticks.cpp lan_generate - must not leave a hole: the others would get the ring's old sample for it,
    // 1024 steps old, and this machine "nothing": the games parted, 2026-12-21)
    for (std::uint64_t q = me.newest + 1 > f ? me.newest + 1 : f; q < f + g.delay; ++q)
        if (me.at[q % kRing] != q) std::copy(s, s + kLocal, me.pad[q % kRing]), me.at[q % kRing] = q;
    std::copy(s, s + kLocal, me.pad[(f + g.delay) % kRing]), me.at[(f + g.delay) % kRing] = f + g.delay, me.newest = f + g.delay;
    send_all(f + g.delay);
    const auto have = [&] {
        if (f <= g.delay) return true;  // (the first frames: nothing pressed, for all)
        for (int k = 0; k < g.count; ++k)
            if (k != g.me && !g.m[k].lost && g.m[k].at[f % kRing] != f) return false;
        return true;
    };
    const auto t0 = std::chrono::steady_clock::now();
    auto sent = t0, said = t0;
    receive();
    bool lost_now = false;
    State::Rec row;
    row.step = f, row.at_ms = rec_ms();
    for (int k = 0; k < g.count; ++k) {
        row.ahead[k] = static_cast<std::int16_t>(std::clamp<std::int64_t>(static_cast<std::int64_t>(g.m[k].newest) - static_cast<std::int64_t>(f), -30000, 30000));
        if (k != g.me && !g.m[k].lost && f > g.delay && g.m[k].at[f % kRing] != f) row.waited_for |= static_cast<std::uint16_t>(1u << k);
    }
    while (!have() && !g_halted) {
        ps2::sock::wait_readable(g.fd, 2);
        receive();
        const auto now_ = std::chrono::steady_clock::now();
        if (now_ - sent > std::chrono::milliseconds(8)) send_all(f + g.delay), sent = now_;
        for (int k = 0; k < g.count; ++k) {
            Machine &m = g.m[k];
            if (k == g.me || m.lost || m.at[f % kRing] == f) continue;
            // (gone with a word: no wait; never came - its game did not start: 20 s, at the same first frame on every machine)
            // (by steps: a machine still loading the race sends from its loop, which may stand for seconds: 20 s until its first step is heard)
            const auto quiet = std::chrono::seconds(g.steps && m.newest == 0 ? 20 : 5), never = std::chrono::seconds(g.steps ? 45 : 20);
            if ((m.joined && (m.bye || now_ - m.heard > quiet)) || (!m.joined && now_ - t0 > never)) {
                m.lost = true;
                event("player %d's machine is lost at frame %llu: its car is left as it is", m.first + 1, static_cast<unsigned long long>(f));
                rec_write("lost"), lost_now = true;
            } else if (now_ - said > std::chrono::seconds(2)) {
                event("frame %llu waits for player %d's machine%s", static_cast<unsigned long long>(f), m.first + 1, m.joined ? "" : " (not here yet)");
                said = now_;
            }
        }
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (ms > 0.5) ++g.waited_frames, g.waited_ms += ms;
    g.worst_ms = std::max(g.worst_ms, ms);
    // the recorder's counts (the race's own steps: the wait for the others to load is not a slow step)
    ++g.steps_all;
    const bool counted = f > 600;
    if (ms > 0.5 && counted) {
        ++g.waited_all, g.waited_all_ms += ms, g.worst_all_ms = std::max(g.worst_all_ms, ms);
        for (int k = 0; k < g.count; ++k)
            if (row.waited_for >> k & 1) ++g.waits_for[k];
    }
    row.waited_ms = static_cast<float>(ms);
    const bool slow = counted && ms > 500.0 && g.slow_files < 5 && !lost_now;
    if (slow) event("a slow step: frame %llu waited %.0f ms (for the machines %X: a bit each)", static_cast<unsigned long long>(f), ms, row.waited_for);
    if (g.steps ? ++g.reports % 600 == 0 : f % 600 == 0) {
        std::fprintf(stderr, "[lan] frames %llu-%llu: %llu waited for the others (%.1f ms in all, the longest %.1f)%s (%llu states compared)\n", static_cast<unsigned long long>(f - 599),
                     static_cast<unsigned long long>(f), static_cast<unsigned long long>(g.waited_frames), g.waited_ms, g.worst_ms, g.different ? "; THE GAMES DIFFER" : g.compared ? "; the games are the same" : "; nothing to compare",
                     static_cast<unsigned long long>(g.compared));
        g.compared = 0, g.waited_frames = 0, g.waited_ms = g.worst_ms = 0;
    }
    for (int k = 0; k < g.players; ++k) {
        const Machine &m = g.m[g.machine_of[k]];
        PadSample v = f > g.delay && m.at[f % kRing] == f ? m.pad[f % kRing][g.slot_of[k]] : nothing();
        const bool start = (v.buttons & 8u) != 0;
        if (!g.racing) g.paused[k] = false;
        else {
            if (start && !g.start_held[k]) {
                g.paused[k] = !g.paused[k];
                event("player %d %s at frame %llu", k + 1, g.paused[k] ? "paused" : "goes on", static_cast<unsigned long long>(f));
            }
            v.buttons &= static_cast<std::uint16_t>(~8u);
            if (g.paused[k]) v = nothing();
        }
        g.start_held[k] = start;
        g.out[k] = v;
        row.buttons[k] = v.buttons, std::memcpy(row.axes[k], v.axes, 4);
        if (g.paused[k]) row.paused |= static_cast<std::uint16_t>(1u << k);
        if (m.lost) row.lost |= static_cast<std::uint16_t>(1u << g.machine_of[k]);
    }
    if (!g.rec.empty()) g.rec[f % kRec] = row;
    if (slow) ++g.slow_files, rec_write("slow");
}
// this video frame's pads (a session from the first frame, PS2_LAN)
void pads_hook(PadSample (&pads)[2], const PadSample *mine_now, unsigned &apply) {
    if (g.steps) return;  // (by steps: the game port takes the pads at the game's own read, step())
    exchange(g_frames, mine_now);
    for (int k = 0; k < g.players && k < kHostPads; ++k) {
        if (k < 2) pads[k] = g.out[k];
        else g_extra_latched[k - 2] = g.out[k];
    }
    apply = 3;
}
// The game's step `key` (1 ..: the same number at the same step on every machine; 0: no step - the race is loading) is about to read its pads:
// the players' pads for it (pad_of) from here on. A step asked for again (the world did not move on) keeps its pads. Without a step the others
// are only told this machine is here
void step(std::uint64_t key, const PadSample *mine_now) {
    if (!g.on || !g.steps) return;
    if (key == 0 || key == g.key) {
        static auto sent = std::chrono::steady_clock::now();
        if (const auto now_ = std::chrono::steady_clock::now(); now_ - sent > std::chrono::milliseconds(50)) sent = now_, send_all(g.sent_newest), receive();
        if (key == 0)
            for (PadSample &s : g.out) s = nothing();
        return;
    }
    g.key = key;
    exchange(key, mine_now);
}

}  // namespace lan
