// H109 phase 3a (SPLIT_SCREEN_PLAN.md): the game's joystick system for 4 ports, so players 3 and 4 drive through the game's
// own code (RealDriver's joystick handlers, the scanners, the event queue, the game's replays) like players 1 and 2.
//
// The game knows two ports: JoystickArray[2] (Joystick, 0xCC: the event node list head +0, AnalogJoystickCalibration[4]
// 0x2C each from +8, PortNumber +0xB8, CurrentType +0xBC, PreviousType +0xC0, NumValidTypeDetections +0xC4,
// UserConfigurationNumber +0xC8), CurrentJoystickTypes[2] and the pad ring (PadRingData[2][32], filled from scePadRead).
// With the moved tables (players.hpp moved(): Modern mode, 128 MB):
// - CurrentJoystickTypes is the copy with room for 4 (eerecomp --remaps, native/remaps*.txt: every access is gp-relative);
// - ports 2 and 3 have their own Joystick objects in the reserve, made right after the game's InitJoystick as the game's
//   global constructor makes JoystickArray's, with the TYPE_CHANGED handler InitJoystickTypeMonitoring adds for 0 / 1;
// - the functions that index JoystickArray by port (AddJoyHandler, RemoveJoyHandler, IsJoyHandlerAdded,
//   AddLoggedJoystickEvent, Set/GetJoystickUserConfiguration, GetJoystickDeadzone, Set/GetJoystickCalibration) do the
//   same work on those objects for ports 2 / 3 (the game's own functions called for the rest); ports 0 / 1 run the game's;
// - each ring sample (AdvanceJoystickData: GenerateJoyEvents calls it once per sample, after ports 0 / 1 are scanned)
//   ports 2 / 3 are scanned by the game's Joystick::GenerateEventsFromScanners from a JoyData built from the runtime's
//   pads 3 / 4 (ps2::extra_pad, latched at the frame boundary with ports 1 / 2) in scePadRead's layout, as a DualShock 2 in
//   pressure mode (type 0x79, what the game stores for its own pads; -1 when unplugged); their events go into the game's
//   queue, logged with their port (the logged event's port field is 3 bits), dispatched by the game;
// - SetRumble on ports 2 / 3 goes to the runtime (ps2::set_extra_rumble).
// Original, and Modern without the moved tables: the game's code for everything (no port 2 / 3 ever exists).

#include "game/game.hpp"
#include "car_trace.hpp"
#include "lan_menu.hpp"
#include "modern_memory.hpp"
#include "players.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <bit>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

namespace native::joysticks {

namespace {

namespace mm = native::modern_memory;
using native::players::kJoysticks;
using native::players::kJoyTypes;

constexpr std::uint32_t kJoystickSize = 0xCCu, kCalibrationSize = 0x2Cu;
constexpr std::uint32_t kListPrev = 0x4u, kCalibrations = 0x8u, kPortNumber = 0xB8u, kCurrentType = 0xBCu, kPreviousType = 0xC0u,
                        kNumValidTypeDetections = 0xC4u, kUserConfiguration = 0xC8u;
// EventNode (0x24): bNode Next +0 / Prev +4, Event +8, Config +0xC, Handler +0x10, HandlerObject +0x14, PreviousValue +0x18,
// FirstTime +0x1C, UserParam +0x20
constexpr std::uint32_t kJoyDataSize = 0x54u, kJoyDataStride = 0x60u;  // JoyData: scePadRead's 32 bytes, RegularControllerType +0x24, LogitechDeviceID +0x28
constexpr std::uint32_t kJoyEventTypeChanged = 1u;
constexpr std::uint32_t kPadType = 0x79u;  // 'y': a DualShock 2 in pressure mode, as ReadRegularController stores it
// our state in the reserve (players.hpp): the ready mark, the sample selector, the JoyData buffers (2 a port: this
// sample's and the previous one's); in guest memory so a save state carries it
constexpr std::uint32_t kReady = native::players::kJoyState, kReadyMagic = 0x4A593334u;  // "43YJ"
constexpr std::uint32_t kSelector = kReady + 4u;
constexpr std::uint32_t kJoyData = native::players::kJoyData;

bool g_reentry_init = false;

bool on() { return native::players::moved(); }
bool ready() { return on() && ps2::ld32(kReady) == kReadyMagic; }
std::uint32_t joystick(std::uint32_t port) { return kJoysticks + (port - 2u) * kJoystickSize; }
std::uint32_t calibration(std::uint32_t port, std::uint32_t device) { return joystick(port) + kCalibrations + device * kCalibrationSize; }
bool extra(std::uint32_t port) { return port >= 2u && port < static_cast<std::uint32_t>(native::players::kMaxPlayers) && ready(); }

float ldf(std::uint32_t a) { return std::bit_cast<float>(ps2::ld32(a)); }
void stf(std::uint32_t a, float v) { ps2::st32(a, std::bit_cast<std::uint32_t>(v)); }

// a call of game code from a hook, the caller's registers kept
std::uint32_t call(ps2::Cpu &c, std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
    const ps2::Cpu saved = c;
    std::uint32_t v;
    {
        ps2::NoUnwind hold;
        int r = 4;
        for (std::uint32_t a : args) c.r[r++].sd[0] = static_cast<std::int32_t>(a);
        ps2::call(c, fn, 32);
        v = c.r[2].w[0];
    }
    c = saved;
    return v;
}

void set_result(ps2::Cpu &c, std::uint32_t v) { c.r[2].sd[0] = static_cast<std::int32_t>(v); }

// ports 2 / 3's Joystick objects, as the game's global constructor makes JoystickArray's and InitJoystick numbers them;
// their types unplugged (0xFF) and the type monitoring's handler added, as InitJoystickTypeMonitoring does for 0 / 1
void make_extra_joysticks(ps2::Cpu &c) {
    for (std::uint32_t port = 2; port < static_cast<std::uint32_t>(native::players::kMaxPlayers); ++port) {
        const std::uint32_t j = joystick(port);
        for (std::uint32_t i = 0; i < kJoystickSize; i += 4) ps2::st32(j + i, 0);
        ps2::st32(j, j);
        ps2::st32(j + kListPrev, j);
        for (std::uint32_t d = 0; d < 4; ++d) {
            const std::uint32_t p = calibration(port, d);  // bVector2 points[4], Graph (+0x20) over them, HysterysisAmount (+0x28)
            call(c, game::Graph_ctor, {p + 0x20u, p, 4u});
            const float x[4] = {0.0f, 128.0f, 128.0f, 255.0f};
            for (std::uint32_t k = 0; k < 4; ++k) {
                stf(p + k * 8u, x[k]);
                stf(p + k * 8u + 4u, x[k]);
            }
            ps2::st8(p + 0x28u, 0);
        }
        ps2::st32(j + kUserConfiguration, 0);
        ps2::st32(j + kCurrentType, 0xFFFFFFFFu);
        ps2::st32(j + kPreviousType, 0xFFFFFFFFu);
        ps2::st32(j + kNumValidTypeDetections, 0);
        ps2::st32(j + kPortNumber, port);
        ps2::st8(kJoyTypes + port, 0xFF);
        for (std::uint32_t b = 0; b < 2; ++b)
            for (std::uint32_t i = 0; i < kJoyDataStride; i += 4) ps2::st32(kJoyData + ((port - 2u) * 2u + b) * kJoyDataStride + i, 0);
    }
    ps2::st32(kSelector, 0);
    ps2::st32(kReady, kReadyMagic);
    for (std::uint32_t port = 2; port < static_cast<std::uint32_t>(native::players::kMaxPlayers); ++port)
        call(c, game::AddJoyHandler, {port, kJoyEventTypeChanged, game::TypeChangedHandler, 0u});  // through add_joy_handler below
    std::fprintf(stderr, "[players] joystick ports 3 and 4 made (the game's joystick system for %d ports)\n", native::players::kMaxPlayers);
}

// InitJoystick(void): the game's, then ports 2 / 3
bool init_joystick(ps2::Cpu &c) {
    if (g_reentry_init || !on()) return false;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_init = true;
        ps2::call(c, game::InitJoystick, 32);
        g_reentry_init = false;
    }
    c.r[31] = ra;
    make_extra_joysticks(c);
    return true;
}

// a handler on port 2 / 3 (as the game's AddJoyHandler does it for JoystickArray[port])
void add_on(ps2::Cpu &c, std::uint32_t port, std::uint32_t event, std::uint32_t handler, std::uint32_t object) {
    const std::uint32_t j = joystick(port);
    call(c, game::Joystick_FindEventNode, {j, event});  // (as the game: its result unused)
    const std::uint32_t node = call(c, game::bOMalloc, {ps2::ld32(game::EventNodeSlotPool)});
    if (!node) {
        std::fprintf(stderr, "[players] port %u: no EventNode left for event %u (EventNodeSlotPool full)\n", port + 1, event);
        return;
    }
    const std::uint32_t prev = ps2::ld32(j + kListPrev);
    ps2::st32(node + 0x8u, event);
    ps2::st32(prev, node);
    ps2::st32(j + kListPrev, node);
    ps2::st32(node + 0x10u, handler);
    ps2::st32(node + 0x14u, object);
    ps2::st32(node, j);
    ps2::st32(node + 0x4u, prev);
    ps2::st32(node + 0xCu, 0);
    ps2::st32(node + 0x1Cu, 0);
    ps2::st32(node + 0x18u, 0);
    ps2::st32(node + 0x20u, 0);
    call(c, game::Joystick_ConnectEventNodeConfig, {j, node});
}

// a handler off port 2 / 3 (RemoveJoyHandler's work)
void remove_on(ps2::Cpu &c, std::uint32_t port, std::uint32_t event) {
    call(c, game::QueuedJoystickEvents_RemoveEvent, {game::TheQueuedJoystickEvents, port, event});
    const std::uint32_t node = call(c, game::Joystick_FindEventNode, {joystick(port), event});
    if (node) {
        const std::uint32_t next = ps2::ld32(node), prev = ps2::ld32(node + 0x4u);
        ps2::st32(prev, next);
        ps2::st32(next + 0x4u, prev);
        call(c, game::EventNode_dtor, {node, 3u});
    }
}

// The menus (the lead, 2026-11-18: "controllers 3 and 4 control the menu just like controllers 1 and 2"): the game adds
// the menus' handler (FlailerScreenList::JoyHandler: FlailerScreenList::ChangeToScreen, AddNormalMenuJoyHandlers) on ports
// 1 / 2 (0 / 1) for each menu event; port 2's are mirrored on ports 3 / 4, added and removed with it. The handler takes
// any port: a screen filtered to one (the pause menu: the pauser's, PauseMenu::EnterPause) answers that port only, as for
// players 1 / 2. Its LastLoopCounterByPort[2] (one event a loop a port, indexed by the port in TwoPlayerScreenMode) has
// room for 4 (--remaps: players.hpp kMenuLoopCounters).
bool mirrored_menu(std::uint32_t port, std::uint32_t handler) { return port == 1u && ready() && handler == game::FlailerScreenList_JoyHandler; }

// AddJoyHandler(JoystickPort, JoyEvent, handler, void *handler_object) (both overloads: the second jumps to the first)
bool add_joy_handler(ps2::Cpu &c) {
    const std::uint32_t port = c.r[4].w[0], event = c.r[5].w[0], handler = c.r[6].w[0], object = c.r[7].w[0];
    if (mirrored_menu(port, handler))
        for (std::uint32_t p = 2; p < static_cast<std::uint32_t>(native::players::kMaxPlayers); ++p) add_on(c, p, event, handler, object);
    if (!extra(port)) return false;
    add_on(c, port, event, handler, object);
    return true;
}

// RemoveJoyHandler(JoystickPort, JoyEvent)
bool remove_joy_handler(ps2::Cpu &c) {
    const std::uint32_t port = c.r[4].w[0], event = c.r[5].w[0];
    if (port == 1u && ready())
        for (std::uint32_t p = 2; p < static_cast<std::uint32_t>(native::players::kMaxPlayers); ++p) {
            const std::uint32_t node = call(c, game::Joystick_FindEventNode, {joystick(p), event});
            if (node && mirrored_menu(port, ps2::ld32(node + 0x10u))) remove_on(c, p, event);
        }
    if (!extra(port)) return false;
    remove_on(c, port, event);
    return true;
}

// int IsJoyHandlerAdded(JoystickPort, JoyEvent)
bool is_joy_handler_added(ps2::Cpu &c) {
    const std::uint32_t port = c.r[4].w[0];
    if (!extra(port)) return false;
    set_result(c, call(c, game::Joystick_FindEventNode, {joystick(port), c.r[5].w[0]}) != 0 ? 1u : 0u);
    return true;
}

// AddLoggedJoystickEvent(uint32 logged_event, QueuedJoystickEvents &, int came_from_joylog): event + param << 8 + port << 16
bool add_logged_joystick_event(ps2::Cpu &c) {
    const std::uint32_t logged = c.r[4].w[0], port = logged >> 16;
    if (!extra(port)) return false;
    const std::uint32_t queue = c.r[5].w[0];
    const std::uint32_t node = call(c, game::Joystick_FindEventNode, {joystick(port), logged & 0xFFu});
    if (node) call(c, game::QueuedJoystickEvents_AddEvent, {queue, port, logged & 0xFFFFu, node});
    return true;
}

// SetJoystickUserConfiguration(JoystickPort, int) / int GetJoystickUserConfiguration(JoystickPort)
bool set_user_configuration(ps2::Cpu &c) {
    const std::uint32_t port = c.r[4].w[0];
    if (!extra(port)) return false;
    ps2::st32(joystick(port) + kUserConfiguration, c.r[5].w[0]);
    return true;
}
bool get_user_configuration(ps2::Cpu &c) {
    const std::uint32_t port = c.r[4].w[0];
    if (!extra(port)) return false;
    set_result(c, ps2::ld32(joystick(port) + kUserConfiguration));
    return true;
}

// uint8 GetJoystickDeadzone(JoystickPort, int device): (int)(calibration.vData[2].x - 128)
bool get_deadzone(ps2::Cpu &c) {
    const std::uint32_t port = c.r[4].w[0];
    if (!extra(port)) return false;
    const float x = ldf(calibration(port, c.r[5].w[0]) + 0x10u);
    set_result(c, static_cast<std::uint32_t>(static_cast<std::int32_t>(x - 128.0f)) & 0xFFu);
    return true;
}

// SetJoystickCalibration(JoystickPort, int device, uint8 low, uint8 high): vData[0].x = low, vData[3].x = high
bool set_calibration(ps2::Cpu &c) {
    const std::uint32_t port = c.r[4].w[0];
    if (!extra(port)) return false;
    const std::uint32_t p = calibration(port, c.r[5].w[0]);
    stf(p + 0x18u, static_cast<float>(c.r[7].w[0] & 0xFFu));
    stf(p, static_cast<float>(c.r[6].w[0] & 0xFFu));
    return true;
}
// GetJoystickCalibration(JoystickPort, int device, uint8 *low, uint8 *high)
bool get_calibration(ps2::Cpu &c) {
    const std::uint32_t port = c.r[4].w[0];
    if (!extra(port)) return false;
    const std::uint32_t p = calibration(port, c.r[5].w[0]);
    ps2::st8(c.r[6].w[0], static_cast<std::uint8_t>(static_cast<std::int32_t>(ldf(p))));
    ps2::st8(c.r[7].w[0], static_cast<std::uint8_t>(static_cast<std::int32_t>(ldf(p + 0x18u))));
    return true;
}

// SetRumble(int port, uint8 small, uint8 large): the game aligns motor 0 (small, on / off) to act byte 0 and motor 1
// (large, 0-255) to byte 1; the runtime's value is small | large << 8 (as pad_rumble's)
bool set_rumble(ps2::Cpu &c) {
    const std::uint32_t port = c.r[4].w[0];
    if (!extra(port)) return false;
    ps2::set_extra_rumble(static_cast<int>(port), static_cast<std::uint16_t>((c.r[5].w[0] & 1u) | ((c.r[6].w[0] & 0xFFu) << 8)));
    return true;
}

// port's JoyData for this sample from the runtime's pad, in scePadRead's layout: [0] 0 (read), [1] the mode (0x79),
// [2..3] the buttons active low, [4..7] right x, right y, left x, left y, [8..19] the pressures (right, left, up, down,
// triangle, circle, cross, square, L1, R1, L2, R2: 0xFF pressed (L2 / R2 their own), 0 released); the type the game reads
// (+0x24) 0x79, or -1 when unplugged; LogitechDeviceID (+0x28) -1
std::uint32_t fill_joy_data(std::uint32_t data, std::uint32_t port) {
    // (a LAN session by steps: every player's pad is the session's for this game step - lan_generate below)
    const ps2::ExtraPad pad = ps2::lan_by_steps() ? ps2::lan_pad(static_cast<int>(port)) : ps2::extra_pad(static_cast<int>(port));
    for (std::uint32_t i = 0; i < kJoyDataSize; i += 4) ps2::st32(data + i, 0);
    const std::uint32_t type = pad.connected ? kPadType : 0xFFFFFFFFu;
    if (pad.connected) {
        ps2::st8(data + 1, kPadType);
        ps2::st16(data + 2, static_cast<std::uint16_t>(~pad.buttons));
        for (std::uint32_t a = 0; a < 4; ++a) ps2::st8(data + 4 + a, pad.axes[a]);
        static constexpr int kBits[12] = {5, 7, 4, 6, 12, 13, 14, 15, 10, 11, 8, 9};
        for (std::uint32_t i = 0; i < 12; ++i) {
            const int bit = kBits[i];
            const std::uint8_t full = bit == 8 ? pad.l2 : bit == 9 ? pad.r2 : 0xFF;
            ps2::st8(data + 8 + i, (pad.buttons >> bit) & 1u ? full : 0x00);
        }
    }
    ps2::st32(data + 0x24u, type);
    ps2::st32(data + 0x28u, 0xFFFFFFFFu);
    return type;
}

// ---- LAN play by steps (LAN_PLAY_PLAN.md "The race from the lobby the game's own way"; runtime lan_play.inc step()) ----
// A session begun while the game runs gives the pads by the GAME's step. GenerateJoyEvents' entry (each loop, where the game reads its pads): the step's
// number - 1 at the race's first step on every machine: WorldLoopCounter from where the race's world was first seen (it goes on by one each step the
// world makes), 0 while there is no world (loading) - is told to the session, which waits there until every machine's pad for it is in. Ports 0 / 1
// then read OUR JoyData (GetJoystickTypeAndData's entry: the buffers below, a DualShock 2 always - libpad's own state, which goes by the IOP's timing,
// never reaches the race), ports 2 / 3 theirs as always (fill_joy_data). A step asked for again (the world did not move on) and a second ring sample in
// one loop see current == previous: no button event twice.
constexpr std::uint32_t kLanJoyData = mm::kLanTexts + 0xC00u;  // [port 0 / 1][current, previous], kJoyDataStride each
constexpr std::uint32_t kRingTop = game::JoystickRingBufferBottom - 4u, kRingReadByHandler = game::JoystickRingBufferBottom + 0xCu;
std::uint32_t g_lan_base = 0, g_lan_key = 0, g_lan_types[2] = {};
bool g_lan_world = false, g_lan_fresh = false;

// void GenerateJoyEvents(void), at its entry
bool lan_generate(ps2::Cpu &c) {
    if (const std::uint32_t ra = native::lan_menu::take_generate_ra(); ra) c.r[31].sd[0] = static_cast<std::int32_t>(ra);  // (back from pause_jump's screen change)
    else if (native::lan_menu::start_jump(c) || native::lan_menu::lobby_jump(c) || native::lan_menu::pause_jump(c)) return true;  // (the lobby's race start: this call becomes the game's own FrontendDatabase::StartRace)
    if (!ps2::lan_by_steps()) {
        g_lan_world = false, g_lan_key = 0;
        return false;
    }
    const bool world = ps2::ld32(game::pCurrentWorld) != 0 && ps2::ld32(game::pRaceCoordinator) != 0;
    const std::uint32_t loops = ps2::ld32(game::WorldLoopCounter);
    if (world && (!g_lan_world || loops < g_lan_base)) {
        g_lan_base = loops;
        std::fprintf(stderr, "[lan] the race's world is here: its steps counted from loop %u (frame %llu)\n", loops, static_cast<unsigned long long>(ps2::frame_count()));
    }
    g_lan_world = world;
    const std::uint32_t key = world ? loops - g_lan_base + 1u : 0u;
    ps2::lan_step(key);
    if (key && key != g_lan_key) native::car_trace::autodrive(c, true);  // (NFS_AUTODRIVE=1 in a LAN race: at a step, the same one on every machine)
    for (std::uint32_t port = 0; port < 2; ++port) {
        const std::uint32_t current = kLanJoyData + port * 2u * kJoyDataStride, previous = current + kJoyDataStride;
        if (key != g_lan_key || key == 0)
            for (std::uint32_t i = 0; i < kJoyDataSize; i += 4) ps2::st32(previous + i, ps2::ld32(current + i));
        g_lan_types[port] = fill_joy_data(current, port);
        if (key == g_lan_key || key == 0)  // (no new step: nothing changes, nothing is pressed anew)
            for (std::uint32_t i = 0; i < kJoyDataSize; i += 4) ps2::st32(previous + i, ps2::ld32(current + i));
    }
    g_lan_key = key, g_lan_fresh = true;
    // at least one sample for the game's loop over its ring (and never more than one: advance_joystick_data ends the loop after the first). The
    // RELEASE's ring: Top 0x0032FBF0, Bottom +4, PreparedTop +8 (the symbol table's JoystickRingBufferTop maps to 0x0032FC00 there, which is another
    // thing - a flag: zero = PrepareToGetJoystickData reads the pads itself (rel_new_0011C950: one sample added there), else a handler fills the ring;
    // Bottom and PreparedTop map right; mips_tools dis release 0011ca78, 2026-12-21)
    if (ps2::ld32(kRingReadByHandler) != 0)
        if (const std::uint32_t top = ps2::ld32(kRingTop); top == ps2::ld32(game::JoystickRingBufferBottom)) ps2::st32(game::JoystickRingBufferBottom, (top - 1u) & 0x1Fu);
    return false;
}

// unsigned char *GetJoystickTypeAndData(int port, int *type, unsigned char **ppPreviousData)
bool lan_joy_data(ps2::Cpu &c) {
    const std::uint32_t port = c.r[4].w[0];
    if (!ps2::lan_by_steps() || port > 1u) return false;
    const std::uint32_t current = kLanJoyData + port * 2u * kJoyDataStride;
    ps2::st32(c.r[5].w[0], g_lan_types[port]);
    ps2::st32(c.r[6].w[0], g_lan_fresh ? current + kJoyDataStride : current);
    c.r[2].sd[0] = static_cast<std::int32_t>(current);
    return true;
}

// AdvanceJoystickData(void): GenerateJoyEvents has just scanned ports 0 / 1 for this sample; ports 2 / 3 now
bool advance_joystick_data(ps2::Cpu &c) {
    g_lan_fresh = false;
    // (a session by steps: ONE sample a loop, whatever the samples since the last loop were - their number is this machine's timing, and a held
    // button or a stick would be scanned once here and twice there: the game's own advance, after this, lands on the prepared top)
    if (ps2::lan_by_steps()) ps2::st32(game::JoystickRingBufferBottom, (ps2::ld32(game::JoystickRingBufferPreparedTop) - 1u) & 0x1Fu);
    // (this machine's player's Pause Menu in a LAN race: its buttons as menu events, queued here - GenerateJoyEvents hands the queue to the
    // handlers itself right after its loop over the samples)
    native::lan_menu::pause_events(c);
    if (!ready()) return false;
    const std::uint32_t sel = ps2::ld32(kSelector) & 1u;
    for (std::uint32_t port = 2; port < static_cast<std::uint32_t>(native::players::kMaxPlayers); ++port) {
        const std::uint32_t base = kJoyData + (port - 2u) * 2u * kJoyDataStride;
        const std::uint32_t data = base + sel * kJoyDataStride, previous = base + (sel ^ 1u) * kJoyDataStride;
        const std::uint32_t type = fill_joy_data(data, port);
        call(c, game::Joystick_GenerateEventsFromScanners, {joystick(port), type, data, previous, game::TheQueuedJoystickEvents});
    }
    ps2::st32(kSelector, sel ^ 1u);
    return false;  // the game's AdvanceJoystickData moves its ring on
}

// FlailerScreenList::JoyHandler(JoystickPort, JoyEvent, uint8, FlailerScreenList *) for ports 3 / 4 (the lead, 2026-11-18:
// controllers 3 / 4 "don't launch into the race at the map screen"): a two-player screen (the track select's) is made of
// FlailerScreens on ports 1 and 2 (FlailerScreen +0x10, -1 any port), so the handler gave ports 3 / 4's events to none.
// When neither the screen node (FlailerScreenList +0x19C: its screens' list at +8) nor an open popup (+0x188, two: its port
// +0x3C) takes the port, the event is player 2's (port 2: a screen of player 1's alone still ignores it, as player 2's)
bool menu_joy_handler(ps2::Cpu &c) {
    const std::uint32_t port = c.r[4].w[0], list = c.r[7].w[0];
    // (the lead's run 2026-11-17, fixed 2026-12-18) the pause menu in a race of 3 / 4: its screens answer the pauser's port
    // only (PauseMenu::EnterPause: SetScreenFilterPort(PAUSE_*, PauserPort)); paused while C had the first controller on
    // player 3 / 4, then C again, nobody drove that port: nothing could unpause. With 3 / 4 players any controller works the
    // pause menu as the pauser (pPauseMenu State +0 not ePAUSE_NOT_PAUSED; PauserPort +8). Two players: the game's rule
    if (ready() && port < static_cast<std::uint32_t>(native::players::kMaxPlayers) && native::players::wanted_players() >= 3)
        if (const std::uint32_t menu = ps2::ld32(game::pPauseMenu); menu && ps2::ld32(menu) != 0u) {
            const std::uint32_t pauser = ps2::ld32(menu + 0x8u);
            if (pauser < static_cast<std::uint32_t>(native::players::kMaxPlayers) && pauser != port) {
                c.r[4].sd[0] = static_cast<std::int32_t>(pauser);
                return false;
            }
        }
    if (!ready() || port < 2u || port >= static_cast<std::uint32_t>(native::players::kMaxPlayers) || !list) return false;
    auto takes = [port](std::uint32_t p) { return p == port || p == 0xFFFFFFFFu; };
    for (std::uint32_t k = 0; k < 2; ++k) {
        const std::uint32_t popup = ps2::ld32(list + 0x188u + 4u * k);
        if (popup && ps2::ld32(popup) && takes(ps2::ld32(popup + 0x3Cu))) return false;
    }
    if (const std::uint32_t node = ps2::ld32(list + 0x19Cu)) {
        const std::uint32_t head = node + 8u;
        int guard = 0;
        for (std::uint32_t s = ps2::ld32(head); s && s != head && guard < 64; s = ps2::ld32(s), ++guard)
            if (takes(ps2::ld32(s + 0x10u))) return false;
    }
    c.r[4].sd[0] = 1;  // player 2's
    return false;
}

// bool SelectTrackScreen::PassJoystickTest(SelectTrackScreen *, int port): the game's lets port 1 through, port 2 with two
// players, so controllers 3 / 4 could move on the track select but not start the race (the lead, 2026-11-18): as port 2
bool pass_joystick_test(ps2::Cpu &c) {
    const std::uint32_t port = c.r[5].w[0];
    if (!ready() || port < 2u || port >= static_cast<std::uint32_t>(native::players::kMaxPlayers)) return false;
    c.r[5].sd[0] = 1;
    return false;
}

}  // namespace

}  // namespace native::joysticks

NFS_NATIVE(game::FlailerScreenList_JoyHandler_hook, "FlailerScreenList::JoyHandler", native::joysticks::menu_joy_handler);
NFS_NATIVE(game::SelectTrackScreen_PassJoystickTest_hook, "SelectTrackScreen::PassJoystickTest", native::joysticks::pass_joystick_test);
NFS_NATIVE(game::InitJoystick_hook, "InitJoystick", native::joysticks::init_joystick);
NFS_NATIVE(game::AddJoyHandler_hook, "AddJoyHandler", native::joysticks::add_joy_handler);
NFS_NATIVE(game::AddJoyHandlerAlternate_hook, "AddJoyHandler (int port)", native::joysticks::add_joy_handler);
NFS_NATIVE(game::RemoveJoyHandler_hook, "RemoveJoyHandler", native::joysticks::remove_joy_handler);
NFS_NATIVE(game::IsJoyHandlerAdded_hook, "IsJoyHandlerAdded", native::joysticks::is_joy_handler_added);
NFS_NATIVE(game::AddLoggedJoystickEvent_hook, "AddLoggedJoystickEvent", native::joysticks::add_logged_joystick_event);
NFS_NATIVE(game::SetJoystickUserConfiguration_hook, "SetJoystickUserConfiguration", native::joysticks::set_user_configuration);
NFS_NATIVE(game::GetJoystickUserConfiguration_hook, "GetJoystickUserConfiguration", native::joysticks::get_user_configuration);
NFS_NATIVE(game::GetJoystickDeadzone_hook, "GetJoystickDeadzone", native::joysticks::get_deadzone);
NFS_NATIVE(game::SetJoystickCalibration_hook, "SetJoystickCalibration", native::joysticks::set_calibration);
NFS_NATIVE(game::GetJoystickCalibration_hook, "GetJoystickCalibration", native::joysticks::get_calibration);
NFS_NATIVE(game::SetRumble_hook, "SetRumble", native::joysticks::set_rumble);
NFS_NATIVE(game::AdvanceJoystickData_hook, "AdvanceJoystickData", native::joysticks::advance_joystick_data);
NFS_NATIVE(game::GenerateJoyEvents_hook, "GenerateJoyEvents", native::joysticks::lan_generate);
NFS_NATIVE(game::GetJoystickTypeAndData_hook, "GetJoystickTypeAndData", native::joysticks::lan_joy_data);
