// The beta's trigger controls in the release (the lead 2026-11-25: "the game is played by throttle on and throttle off via
// the X button ... We can get into modern L2, R2 controls too, the button mappings for which can be found in the beta
// version of the game too. Lets also add the range of input that modern controllers allow for L2 and R2 too. That way we
// can control the wheel spin naturally"). Modern mode only; Original runs the game's tables untouched.
//
// The game maps the pad to its events through ScannerConfigTable (ScannerConfig, 0x24 each: the configuration numbers a row
// belongs to, the event, the scanner function and the pad data bit / byte it reads), per configuration number: a pad type's
// list in ValidJoystickConfigurationTable (the pressure pad, type 0x79: 30..33; the analog pad 0x73: 20..23) times the
// player's choice in the controller options. The beta has a fifth of each, which the release dropped:
//   34 (pressure pad): R2's pressure = THROTTLE_ANALOG, L2's = BRAKE_ANALOG (Scanner_Analog, bits 152 / 144: bytes 19 / 18
//      of the pad data), X = e-brake, the right stick up / down = shift up / down, triangle = look back, circle = camera
//      (and its combinations), square = the HUD, R1 = the horn;
//   24 (analog pad): the same with R2 / L2 digital.
// scripts/controls_from_beta.py made native/game/controls_beta.inc from the beta's table: the release rows that get 24 / 34
// added, and the rows appended after the release's NumScannerConfigs (230 -> 247 of 254). Here, once in Modern mode: those
// rows, NumScannerConfigs, and 34 / 24 in the two pad types' lists (the options then offer a fifth configuration).
// The triggers' range: the host (host/window.cpp) already sends a controller's L2 / R2 axis as the pad's L2 / R2 pressure
// (1..255). The game's calibration for the pressure pad gives the pedals a dead zone of 20 round the middle of the travel
// (ChooseDeadZoneAndHysterysis: (0, 0) (108, 128) (148, 128) (255, 255): pressures 108..148 all read 128) and a hysteresis of
// 12 (a pedal moves in steps of 12 / 255), made for sticks. While a joystick has 34 or 24 chosen its throttle and brake
// calibration is dead zone 0, hysteresis 2 (written each tick, over what the game made at the pad's detection); the
// game's own otherwise, so Modern with the game's own configurations plays as Original. (Setting a joystick's CurrentType
// to -1 to have it detected again does not work: it stays -1 and the pad is dead.)

#include "modern_memory.hpp"
#include "release_build.hpp"
#include "modern_mode.hpp"
#include "players.hpp"

#include "game/game.hpp"

#include "ps2/memory.hpp"
#include "ps2/rt_stats.hpp"
#include "ps2/system.hpp"
#include "ps2/generated.hpp"
#include "ps2/native.hpp"

#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <vector>

namespace native::trigger_controls {

namespace {

struct AddConfig {
    int row, config;
};
struct NewRow {
    std::uint8_t cfg[8];
    std::uint32_t event, scanner;
    std::uint8_t bits[7];
    std::uint8_t chars[8];
    std::uint32_t name;
};
#if __has_include("game/controls_beta.inc") && !defined(PS2_NO_DISC_TABLES)
#include "game/controls_beta.inc"
constexpr bool kBetaRows = true;
#else  // (a tree without the game-derived tables, or PS2_NO_DISC_TABLES: the feature is off, the game's own tables run)
constexpr std::span<const AddConfig> kAdd{};
constexpr std::span<const NewRow> kNew{};
constexpr bool kBetaRows = false;
#endif

constexpr std::uint32_t kRowSize = 0x24, kValidSize = 0x14, kRows = native::modern_memory::kScannerTableRows, kJoystickSize = 0xCC;
constexpr std::uint32_t kJoyCurrentType = 0xBC, kJoyUserConfiguration = 0xC8;
constexpr std::int32_t kPressurePad = 0x79, kAnalogPad = 0x73;
constexpr std::uint32_t kTable = native::modern_memory::kScannerTable, kTypeChanged = 1;  // (JOY_EVENT_TYPE_CHANGED)

bool g_tables = false;  // the rows and lists are in
int g_smooth = 0;       // port 1's calibration (for the log): 0 the game's, 1 the triggers'

std::uint32_t valid_entry(std::int32_t type) {
    for (std::uint32_t i = 0; i < 7; ++i) {
        const std::uint32_t e = game::ValidJoystickConfigurationTable + i * kValidSize;
        if (static_cast<std::int32_t>(ps2::ld32(e)) == type) return e;
    }
    return 0;
}

void add_config_to_list(std::int32_t type, std::uint8_t config) {
    const std::uint32_t e = valid_entry(type);
    if (!e) return;
    for (std::uint32_t k = 0; k < 10; ++k) {
        const std::uint8_t c = ps2::ld8(e + 4u + k);
        if (c == config) return;
        if (!c) return ps2::st8(e + 4u + k, config);
    }
}

std::uint32_t g_rows = 0;  // rows in our copy

// the game's table copied into the reserve, with the beta's rows: the game's holds 230 rows and
// ValidJoystickConfigurationTable follows it (release 0x002DE558 = the table + 230 x 0x24), so the rows cannot go there;
// FindScannerConfig (both, hooked below) are its only readers
void put_tables() {
    const std::uint32_t n = ps2::ld32(game::NumScannerConfigs);
    for (std::uint32_t k = 0; k < n * kRowSize; k += 4) ps2::st32(kTable + k, ps2::ld32(game::ScannerConfigTable + k));
    g_rows = n;
    if constexpr (game::kRelease) {
        for (const AddConfig &a : kAdd) {
            const std::uint32_t row = kTable + static_cast<std::uint32_t>(a.row) * kRowSize;
            for (std::uint32_t k = 0; k < 8; ++k) {
                const std::uint8_t c = ps2::ld8(row + k);
                if (c == a.config) break;
                if (!c) { ps2::st8(row + k, static_cast<std::uint8_t>(a.config)); break; }
            }
        }
        for (const NewRow &r : kNew) {
            if (g_rows >= kRows) break;
            const std::uint32_t row = kTable + g_rows * kRowSize;
            for (std::uint32_t k = 0; k < 8; ++k) ps2::st8(row + k, r.cfg[k]);
            ps2::st32(row + 8u, r.event);
            ps2::st32(row + 0xCu, r.scanner);
            for (std::uint32_t k = 0; k < 7; ++k) ps2::st8(row + 0x10u + k, r.bits[k]);
            ps2::st8(row + 0x17u, 0);
            for (std::uint32_t k = 0; k < 8; ++k) ps2::st8(row + 0x18u + k, r.chars[k]);
            ps2::st32(row + 0x20u, r.name);
            ++g_rows;
        }
        add_config_to_list(kPressurePad, 34);
        add_config_to_list(kAnalogPad, 24);
    }
    std::fprintf(stderr, "[controls] Modern mode: the beta's trigger configurations (pressure pad 34, analog pad 24): %u input rows\n", g_rows);
    if (const char *e = std::getenv("NFS_CONTROLS_DUMP")) {  // (tests) every row of one configuration: its event, scanner and bits
        const int want = std::atoi(e);
        for (std::uint32_t i = 0; i < g_rows; ++i) {
            const std::uint32_t row = kTable + i * kRowSize;
            bool has = false;
            for (std::uint32_t k = 0; k < 8; ++k) has = has || ps2::ld8(row + k) == want || ps2::ld8(row + k) == 0xFF;
            if (!has) continue;
            std::fprintf(stderr, "[controls] cfg %d row %u: event %u scanner %08X bits %u %u %u %u %u %u %u chars %u %u %u %u %u\n", want, i,
                         ps2::ld32(row + 8u), ps2::ld32(row + 0xCu), ps2::ld8(row + 0x10u), ps2::ld8(row + 0x11u), ps2::ld8(row + 0x12u),
                         ps2::ld8(row + 0x13u), ps2::ld8(row + 0x14u), ps2::ld8(row + 0x15u), ps2::ld8(row + 0x16u), ps2::ld8(row + 0x18u),
                         ps2::ld8(row + 0x19u), ps2::ld8(row + 0x1Au), ps2::ld8(row + 0x1Bu), ps2::ld8(row + 0x1Cu));
        }
    }
}

bool ready() {
    if (g_tables) return true;
    if (!kBetaRows || !native::modern_mode::on() || !native::modern_memory::limits_on()) return false;
    if (native::release_build()) return false;  // (cut 7, RELEASE_CUTS.md: the beta's trigger layouts are not in the release - copyright)
    static const bool off = [] { const char *e = std::getenv("NFS_TRIGGER_CONTROLS"); return e && *e == '0'; }();  // (=0: off)
    if (off) return false;
    g_tables = true;
    put_tables();
    return true;
}

// ChooseJoystickConfigurationNumber (machine code): the type's list in ValidJoystickConfigurationTable; the user's number if
// it is in it, else the list's first; 0 for a type not in the table
std::int32_t choose_configuration(std::int32_t type, std::int32_t user) {
    const std::uint32_t e = valid_entry(type);
    if (!e) return 0;
    std::int32_t first = 0;
    for (std::uint32_t k = 0; k < 10; ++k) {
        const std::int32_t c = static_cast<std::int8_t>(ps2::ld8(e + 4u + k));
        if (!c) continue;
        if (!first) first = c;
        if (c == user) return c;
    }
    return first;
}

bool row_has(std::uint32_t row, std::int32_t config) {
    for (std::uint32_t k = 0; k < 8; ++k) {
        const std::int32_t c = static_cast<std::int8_t>(ps2::ld8(row + k));
        if (c && (c == -1 || c == config)) return true;
    }
    return false;
}

bool same_text(std::uint32_t a, std::uint32_t b) {
    for (;; ++a, ++b) {
        const std::uint8_t x = ps2::ld8(a), y = ps2::ld8(b);
        if (x != y) return false;
        if (!x) return true;
    }
}

// FindScannerConfig(JoyEvent event, int type, int user): the first row for the event in the chosen configuration (with
// configuration 0: only a JOY_EVENT_TYPE_CHANGED row, which the game's loop returns for any of its rows)
bool find_by_event(ps2::Cpu &c) {
    if (!ready()) return false;
    const std::uint32_t event = c.r[4].w[0];
    const std::int32_t config = choose_configuration(static_cast<std::int32_t>(c.r[5].w[0]), static_cast<std::int32_t>(c.r[6].w[0]));
    std::uint32_t found = 0;
    for (std::uint32_t i = 0; i < g_rows && !found; ++i) {
        const std::uint32_t row = kTable + i * kRowSize;
        if (ps2::ld32(row + 8u) != event) continue;
        if (config == 0 ? event == kTypeChanged : row_has(row, config)) found = row;
    }
    c.r[2].d[0] = found;
    return true;
}

// FindScannerConfig(char *name, int type, int user): the same by the row's button name (bStrCmp)
bool find_by_name(ps2::Cpu &c) {
    if (!ready()) return false;
    const std::uint32_t name = c.r[4].w[0];
    const std::int32_t config = choose_configuration(static_cast<std::int32_t>(c.r[5].w[0]), static_cast<std::int32_t>(c.r[6].w[0]));
    std::uint32_t found = 0;
    for (std::uint32_t i = 0; i < g_rows && !found && name; ++i) {
        const std::uint32_t row = kTable + i * kRowSize, text = ps2::ld32(row + 0x20u);
        if (text && same_text(text, name) && row_has(row, config)) found = row;
    }
    c.r[2].d[0] = found;
    return true;
}

bool triggers_chosen(std::uint32_t j) {
    const std::int32_t cfg = static_cast<std::int32_t>(ps2::ld32(j + kJoyUserConfiguration));
    return cfg == 34 || cfg == 24;
}

std::uint32_t joystick(int port);

// DoesJoystickHaveStiffThrottle(port): true for the pressure / analog pads, and RealDriver's throttle and brake handlers
// then take the pedal x 4 (a DualShock 2's pressure button is stiff: a quarter press is full throttle). A trigger has
// its whole travel: false while the port has 34 / 24 chosen; the game's answer otherwise
bool stiff_throttle(ps2::Cpu &c) {
    if (!ready()) return false;
    const int port = static_cast<int>(c.r[4].w[0]);
    const std::uint32_t j = port >= 0 && port < 4 ? joystick(port) : 0u;
    if (!j || !triggers_chosen(j)) return false;
    c.r[2].d[0] = 0;
    return true;
}

PS2_NATIVE(game::DoesJoystickHaveStiffThrottle_hook, "DoesJoystickHaveStiffThrottle", stiff_throttle);
PS2_NATIVE(game::FindScannerConfig_Event_hook, "FindScannerConfig(JoyEvent)", find_by_event);
PS2_NATIVE(game::FindScannerConfig_Name_hook, "FindScannerConfig(char *)", find_by_name);

std::uint32_t joystick(int port) {
    if (port < 2) return game::JoystickArray + static_cast<std::uint32_t>(port) * kJoystickSize;
    return native::players::moved() ? native::players::kJoysticks + static_cast<std::uint32_t>(port - 2) * kJoystickSize : 0u;
}

}  // namespace

// NFS_TEST_DRIVE="<from>:<to>:<r2>:<l2>:<stick x> ..." (test runs): pad 1 from race frame <from> to <to> (frames since
// the race coordinator first reached RACING, *pRaceCoordinator == 3): R2 / L2 pressure
// 0..255 (0 = not pressed), the left stick's x 0..255 (128 centre, 0 full left), nothing else pressed; outside every span
// the pad is left alone
void test_drive() {
    struct Span { std::uint64_t from, to; int r2, l2, x; };
    static const std::vector<Span> spans = [] {
        std::vector<Span> v;
        const char *e = std::getenv("NFS_TEST_DRIVE");
        std::string all = e ? e : "";
        for (std::size_t a = 0; a < all.size();) {
            const std::size_t b = std::min(all.find(' ', a), all.size());
            Span sp{};
            if (std::sscanf(all.substr(a, b - a).c_str(), "%llu:%llu:%d:%d:%d", reinterpret_cast<unsigned long long *>(&sp.from),
                            reinterpret_cast<unsigned long long *>(&sp.to), &sp.r2, &sp.l2, &sp.x) == 5)
                v.push_back(sp);
            a = b + 1;
        }
        return v;
    }();
    if (spans.empty()) return;
    static std::uint64_t start = 0;
    const std::uint32_t rc = ps2::ld32(game::pRaceCoordinator);
    if (!start && rc && ps2::ld32(rc) == 3) start = ps2::frame_count();
    if (!start) return;
    const std::uint64_t f = ps2::frame_count() - start;
    for (const Span &sp : spans)
        if (f >= sp.from && f < sp.to) {
            ps2::set_pad_buttons(static_cast<std::uint16_t>((sp.r2 ? 1u << 9 : 0u) | (sp.l2 ? 1u << 8 : 0u)));
            ps2::set_pad_pressure(9, static_cast<std::uint8_t>(sp.r2 ? sp.r2 : 0xFF));
            ps2::set_pad_pressure(8, static_cast<std::uint8_t>(sp.l2 ? sp.l2 : 0xFF));
            ps2::set_pad_axis(2, static_cast<std::uint8_t>(sp.x));
            return;
        }
}

void tick() {
    if (!ready()) return;
    test_drive();
    // NFS_CONTROLS_LOG=1: the player's pedals as the car gets them (Car::pCarDriver +0x2C: CarDriver Throttle +0x214, Brake
    // +0x218, 0..1) once a second
    static const bool log = [] { const char *e = std::getenv("NFS_CONTROLS_LOG"); return e && *e == '1'; }();
    if (log) {  // the race stage (*pRaceCoordinator: 1 fly-by, 2 pre-race, 3 racing, 6 paused) when it changes
        static int last = -1;
        const std::uint32_t rc = ps2::ld32(game::pRaceCoordinator);
        const int now = rc ? static_cast<int>(ps2::ld32(rc)) : -1;
        if (now != last) last = now, std::fprintf(stderr, "[controls] race stage %d (frame %llu), port 1 type %d\n", now, static_cast<unsigned long long>(ps2::frame_count()), static_cast<int>(ps2::ld32(joystick(0) + kJoyCurrentType)));
    }
    if (log) {
        static unsigned n = 0;
        const std::uint32_t pl = ps2::ld32(native::players::by_index()), car = pl ? ps2::ld32(pl + 4u) : 0u, drv = car ? ps2::ld32(car + 0x2Cu) : 0u;
        if (drv && ++n % 60 == 0)
            std::fprintf(stderr, "[controls] pedals: throttle %.3f brake %.3f\n", std::bit_cast<float>(ps2::ld32(drv + 0x214u)),
                         std::bit_cast<float>(ps2::ld32(drv + 0x218u)));
    }
    // NFS_CONTROLS_CONFIG=<n> (test runs: no menu): the first port's configuration number, held
    static const int forced = [] { const char *e = std::getenv("NFS_CONTROLS_CONFIG"); return e ? std::atoi(e) : 0; }();
    if (forced && ps2::ld32(joystick(0) + kJoyUserConfiguration) != static_cast<std::uint32_t>(forced))
        ps2::st32(joystick(0) + kJoyUserConfiguration, static_cast<std::uint32_t>(forced));
    // each joystick's pedal calibration (AnalogJoystickCalibrationTable[device] +0x08, 0x2C each: vData[1].x +0x08,
    // vData[2].x +0x10, HysterysisAmount +0x28; device 2 takes the pad type's Throttle numbers, 3 its Brake numbers, as
    // ChooseDeadZoneAndHysterysis): the triggers' while that joystick has 34 / 24 chosen, else the game's own
    for (int p = 0; p < 4; ++p) {
        const std::uint32_t j = joystick(p);
        if (!j) continue;
        const std::int32_t type = static_cast<std::int32_t>(ps2::ld32(j + kJoyCurrentType));
        const std::uint32_t e = valid_entry(type);
        if (!e) continue;
        const std::int32_t cfg = static_cast<std::int32_t>(ps2::ld32(j + kJoyUserConfiguration));
        const bool triggers = triggers_chosen(j);
        for (std::uint32_t dev = 2; dev <= 3; ++dev) {
            const std::uint32_t cal = j + 0x08u + dev * 0x2Cu;
            const std::uint8_t hyst = triggers ? 2 : ps2::ld8(e + (dev == 2 ? 0x10u : 0x12u));
            const std::uint8_t dz = triggers ? 0 : ps2::ld8(e + (dev == 2 ? 0x11u : 0x13u));
            const std::uint32_t lo = std::bit_cast<std::uint32_t>(128.0f - dz), hi = std::bit_cast<std::uint32_t>(128.0f + dz);
            if (ps2::ld32(cal + 0x08u) != lo) ps2::st32(cal + 0x08u, lo);
            if (ps2::ld32(cal + 0x10u) != hi) ps2::st32(cal + 0x10u, hi);
            if (ps2::ld8(cal + 0x28u) != hyst) ps2::st8(cal + 0x28u, hyst);
        }
        if (triggers != (g_smooth == 1) && p == 0) {
            g_smooth = triggers;
            std::fprintf(stderr, "[controls] port 1: configuration %d, pedal calibration %s\n", cfg,
                         triggers ? "the triggers' (dead zone 0, hysteresis 2)" : "the game's");
        }
    }
}

}  // namespace native::trigger_controls
