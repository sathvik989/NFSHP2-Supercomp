// Modern mode's records (RECORDS_PLAN.md R1 / R2; the lead 2026-12-17: "the lap times for track and etc are not recorded, the list is empty").
//
// The game's records are Fred's ChallengeHighScores (HighScoreTable: TotalTimesTable +0, LapTimesTable +0xE100): 16 layouts x 5 car classes x 2 directions x
// (9 lap counts + the lap) x 5 places, FredHighScore 8 bytes each (Timer PackedTime +0, int16 NameIndex +4, int16 CarType +6; empty: 0x7FFFFFFF). No room in it
// for our tracks, our cars, nine laps or the seven classes (car_classes.hpp). Every reader and writer goes through HighScoreTable::GetTotalTimesIndex /
// GetLapTimesIndex and adds the index to its own table, so in Modern the two answer the index that lands in OUR table (the reserve's kRecords: the table's
// address modulo 8): the game's own code records, sorts and shows it. Original: the game's code and Fred's table, untouched (the lead: Modern's are separate).
//
// Whose class: the game passes the car's class letter (five), which cannot tell C1 from C2; and its two lists after the race ask for the class of
// pRacingCars[0] - the race's WINNER (the table is in race order) - the same for a whole grid on the PS2, not in Modern's: the player's own records were not
// the ones listed. So the car is found here by who asks: the one being recorded, the best placed player (the lists), the car of the speech, the player the
// HUD's record is set for, player 1's choice (the track select).
//
// Kept in the save's RECS chunk (save_file.hpp): "NFSRECS1", u32 version 1, u32 entries; per entry s32 layout (a new track's number; -1 - HighScoreIndex for
// the game's 16), u8 class (0 E .. 6 A), u8 direction, u8 laps (0: a lap time), u8 place, s32 time, s16 name (Fred's HighScoreNameTable), s16 car type.
// Without one, an older save's TREC chunk (the new tracks' records by the five letters, until 2026-12-17) is taken over, each entry under its car's class.
#include "records.hpp"

#include "car_classes.hpp"
#include "game/game.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "new_tracks.hpp"
#include "save_file.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <vector>

namespace native::records {

namespace {

constexpr std::uint32_t kEmpty = 0x7FFFFFFFu, kPlaces = 5, kLapSlots = 11, kClasses = 7;  // (lap slots 0 .. 9: races of 1 .. 10 laps; 10: the lap times)
constexpr std::uint32_t kEntries = kClasses * 2u * kLapSlots * kPlaces, kLayoutSize = 8u + kEntries * 8u, kLayouts = 28;
constexpr std::uint32_t kStamp = 0x31434552u;  // "REC1": the block is filled (a save state made before it has none)
constexpr std::uint32_t kBlock = native::modern_memory::kRecords, kNowhere = kBlock + 8u, kFirst = kNowhere + kPlaces * 8u;  // the stamp; five places nothing is kept in; the layouts
static_assert(kFirst + kLayouts * kLayoutSize <= kBlock + native::modern_memory::kRecordsSize && kFirst % 8u == 0);
constexpr std::uint32_t kLapTimes = 0xE100u, kFredPlayers = 0x10738u, kFredPlayerSize = 0x6D0u, kFredGameType = 0x1072Cu;
constexpr std::uint32_t kInfoSize = 0x560u;  // CarTypeInfo
constexpr std::uint32_t kNumRacingCars = 0x18u, kRacingCars = 0x12C0u;  // Race (moved by the raised limits: toggles.txt)
constexpr std::uint32_t kPlayerSettings = 0x28Cu, kPlayerSettingsSize = 0x30u;  // TheRaceParameters

bool g_loaded = false, g_reentry = false, g_recording = false;
std::int32_t g_recorded = -1;  // the car type being recorded

// a layout's block: { s32 key, u32 1 }, then its entries; made when first asked for. 0: no room
std::uint32_t block_of(std::int32_t key) {
    for (std::uint32_t k = 0; k < kLayouts; ++k) {
        const std::uint32_t at = kFirst + k * kLayoutSize;
        if (ps2::ld32(at + 4) == 1u) {
            if (static_cast<std::int32_t>(ps2::ld32(at)) == key) return at + 8;
            continue;
        }
        ps2::st32(at, static_cast<std::uint32_t>(key)), ps2::st32(at + 4, 1u);
        for (std::uint32_t e = 0; e < kEntries; ++e) ps2::st32(at + 8 + e * 8, kEmpty), ps2::st32(at + 12 + e * 8, 0);
        return at + 8;
    }
    return 0;
}
std::uint32_t inside(int cls, bool reverse, std::uint32_t lap_slot) { return ((static_cast<std::uint32_t>(cls) * 2u + (reverse ? 1u : 0u)) * kLapSlots + lap_slot) * kPlaces; }

// a car's class of the seven (0 E .. 6 A); -1: none (the police, traffic)
int class_of(std::int32_t type) {
    const std::uint32_t cars = ps2::ld32(game::CarTypeInfoArray);
    if (type < 0 || type >= 256 || !cars) return -1;
    char name[33] = {};
    if (type < 64)
        for (std::uint32_t i = 0; i < 32; ++i) name[i] = static_cast<char>(ps2::ld8(cars + static_cast<std::uint32_t>(type) * kInfoSize + i));
    return native::car_classes::index_of(native::car_classes::of(type, name));
}

// (a time under those of its five places, in order; the sixth falls out)
void put_in(std::uint32_t five, std::uint32_t time, std::uint32_t who) {
    for (std::uint32_t p = 0; p < kPlaces; ++p) {
        if (ps2::ld32(five + p * 8) <= time) continue;
        for (std::uint32_t q = kPlaces - 1; q > p; --q) ps2::st32(five + q * 8, ps2::ld32(five + q * 8 - 8)), ps2::st32(five + q * 8 + 4, ps2::ld32(five + q * 8 - 4));
        ps2::st32(five + p * 8, time), ps2::st32(five + p * 8 + 4, who);
        return;
    }
}

void take_old(const native::save_file::Bytes &b) {  // TREC: "NFSTREC1", u32 1, u32 layouts; per layout s32 track, s32 0, 450 totals, 50 laps
    const auto word = [&](std::size_t at) { std::uint32_t v; std::memcpy(&v, b.data() + at, 4); return v; };
    if (b.size() < 16 || std::memcmp(b.data(), "NFSTREC1", 8) != 0 || word(8) != 1) return;
    int got = 0;
    for (std::size_t at = 16; at + 8 + 4000 <= b.size(); at += 8 + 4000)
        for (std::uint32_t e = 0; e < 500; ++e) {
            const std::uint32_t time = word(at + 8 + e * 8), who = word(at + 12 + e * 8);
            if (time == 0 || time >= kEmpty) continue;
            const bool lap = e >= 450;
            const std::uint32_t in = lap ? e - 450 : e, letter = in / (lap ? 10 : 90), slot = lap ? 10 : in % 45 / 5;
            static const int kOfLetter[5] = {6, 5, 4, 2, 0};  // (A, B, C1, D1, E: only for a car without one of its own)
            int cls = class_of(static_cast<std::int16_t>(who >> 16));
            if (cls < 0) cls = kOfLetter[letter];
            const bool reverse = lap ? in % 10 >= 5 : in % 90 >= 45;
            if (const std::uint32_t to = block_of(static_cast<std::int32_t>(word(at)))) put_in(to + inside(cls, reverse, lap ? 10 : slot == 8 ? 9 : slot) * 8, time, who), ++got;
        }
    std::fprintf(stderr, "[records] %d times taken over from the new tracks' old list\n", got);
}

void load() {
    if (g_loaded && ps2::ld32(kBlock) == kStamp) return;
    g_loaded = true;
    for (std::uint32_t k = 0; k < kLayouts; ++k) ps2::st32(kFirst + k * kLayoutSize + 4, 0);
    ps2::st32(kBlock, kStamp);
    const auto file = native::save_file::saved("RECS", ".records");
    if (!file) {
        if (const auto old = native::save_file::saved("TREC", ".trackrecords")) take_old(*old);
        return;
    }
    const native::save_file::Bytes &b = *file;
    const auto word = [&](std::size_t at) { std::uint32_t v; std::memcpy(&v, b.data() + at, 4); return v; };
    if (b.size() < 16 || std::memcmp(b.data(), "NFSRECS1", 8) != 0 || word(8) != 1) return;
    std::uint32_t got = 0;
    for (std::size_t at = 16; at + 16 <= b.size() && got < word(12); at += 16, ++got) {
        const std::uint8_t cls = b[at + 4], reverse = b[at + 5], laps = b[at + 6], place = b[at + 7];
        if (cls >= kClasses || reverse > 1 || laps > 10 || place >= kPlaces) continue;
        const std::uint32_t to = block_of(static_cast<std::int32_t>(word(at)));
        if (!to) continue;
        const std::uint32_t entry = to + (inside(cls, reverse != 0, laps ? laps - 1u : 10u) + place) * 8;
        ps2::st32(entry, word(at + 8)), ps2::st32(entry + 4, word(at + 12));
    }
    std::fprintf(stderr, "[records] %u times read\n", got);
}

const bool g_saved = native::save_file::feature("RECS", []() -> std::optional<native::save_file::Bytes> {
    if (!g_loaded || ps2::ld32(kBlock) != kStamp) return std::nullopt;
    native::save_file::Bytes out(16);
    const auto put = [&](std::uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
    std::uint32_t n = 0;
    for (std::uint32_t k = 0; k < kLayouts; ++k) {
        const std::uint32_t at = kFirst + k * kLayoutSize;
        if (ps2::ld32(at + 4) != 1u) continue;
        for (std::uint32_t e = 0; e < kEntries; ++e) {
            const std::uint32_t time = ps2::ld32(at + 8 + e * 8);
            if (time == 0 || time >= kEmpty) continue;
            const std::uint32_t slot = e / kPlaces % kLapSlots;
            put(ps2::ld32(at));
            put(e / (2 * kLapSlots * kPlaces) | (e / (kLapSlots * kPlaces) % 2) << 8 | (slot == 10 ? 0 : slot + 1) << 16 | (e % kPlaces) << 24);
            put(time), put(ps2::ld32(at + 12 + e * 8));
            ++n;
        }
    }
    const std::uint32_t head[2] = {1u, n};
    std::memcpy(out.data(), "NFSRECS1", 8), std::memcpy(out.data() + 8, head, 8);
    return out;
}, [] { g_loaded = false; });

std::int32_t type_of_car(std::uint32_t car) {  // Car +0xC pCarTypeInfo
    const std::uint32_t info = car ? ps2::ld32(car + 0xCu) : 0, cars = ps2::ld32(game::CarTypeInfoArray);
    return info && cars && info >= cars ? static_cast<std::int32_t>((info - cars) / kInfoSize) : -1;
}
std::int32_t chosen(ps2::Cpu &c, std::uint32_t player) {  // a player's choice in the menus
    const ps2::Cpu saved = c;
    std::int32_t type = -1;
    if (const std::uint32_t game_type = ps2::ld32(game::Fred + kFredGameType); game_type < 11) {
        const ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(game::Fred + kFredPlayers + std::min(player, 1u) * kFredPlayerSize);
        c.r[5].sd[0] = static_cast<std::int32_t>(game_type);
        ps2::call(c, game::FrontendPlayerInfo_GetSelectedRideInfo, 32);
        if (const std::uint32_t ride = c.r[2].w[0]) type = static_cast<std::int32_t>(ps2::ld32(ride));
    }
    c = saved;
    return type;
}
std::int32_t best_placed_player() {
    const std::uint32_t race = ps2::ld32(game::pCurrentRace);
    const std::uint32_t n = race ? std::min(ps2::ld32(race + kNumRacingCars), 16u) : 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const std::uint32_t racing = ps2::ld32(race + kRacingCars + i * 4), car = racing ? ps2::ld32(racing) : 0;
        if (car && ps2::ld32(car + 0x18u)) return type_of_car(car);  // (pPlayer)
    }
    return -1;
}
// the car whose class is meant. Asked from FrontendDatabase::GetBest..TimesTable, whose frame holds its caller's s0 (+0) and return address (+0x10)
std::int32_t asked_for(ps2::Cpu &c) {
    if (g_recording) return g_recorded;
    const std::uint32_t frame = c.r[29].w[0], from = ps2::ld32(frame + 0x10u);
    const auto in = [&](std::uint32_t f, std::uint32_t size) { return from >= f && from < f + size; };
    if (in(game::FrontendDatabase_SetRecordTimesToBeat, 0xE8u))  // (its s4: TheRaceParameters.PlayerSettings[player])
        return chosen(c, (c.r[20].w[0] - game::TheRaceParameters - kPlayerSettings) / kPlayerSettingsSize);
    if (in(game::TrackRecordDisplayer_SetCurrentTrack, 0x298u)) return chosen(c, 0);
    if (in(game::LapRecordSpeech, 0xB0u)) return type_of_car(ps2::ld32(frame));
    return best_placed_player();
}

// the five places' address. letter: the class the game gives (0 A .. 4 E)
std::uint32_t places(ps2::Cpu &c, int track, std::int32_t letter, bool reverse, std::int32_t laps) {
    const int layout = native::new_tracks::layout_of(track);
    std::int32_t key = layout;
    if (layout < 67) {  // the game's own: by its HighScoreIndex (a time of day has its layout's), which its GetTotalTimesIndex answers x 450
        const ps2::Cpu saved = c;
        {
            const ps2::NoUnwind hold;
            g_reentry = true;
            c.r[5].sd[0] = layout, c.r[6].sd[0] = 0, c.r[7].sd[0] = 0, c.r[8].sd[0] = 1;
            ps2::call(c, game::HighScoreTable_GetTotalTimesIndex, 32);
            g_reentry = false;
        }
        key = -1 - c.r[2].sw[0] / 450;
        c = saved;
    }
    const std::int32_t type = asked_for(c);
    int cls = class_of(type);
    if (cls < 0 && type < 0) {
        static const int kOfLetter[5] = {6, 5, 4, 2, 0};
        cls = kOfLetter[std::clamp<std::int32_t>(letter, 0, 4)];
    }
    const std::uint32_t block = cls >= 0 && laps >= 0 && laps <= 10 ? block_of(key) : 0;
    if (!block) {  // (a police car, a race of no laps or over ten: recorded nowhere)
        for (std::uint32_t p = 0; p < kPlaces; ++p) ps2::st32(kNowhere + p * 8, kEmpty), ps2::st32(kNowhere + p * 8 + 4, 0);
        return kNowhere;
    }
    return block + inside(cls, reverse, laps ? static_cast<std::uint32_t>(laps) - 1u : 10u) * 8;
}
// GetTotalTimesIndex(HighScoreTable *this, int track, int car_class, int direction, int laps)
bool total_times_index(ps2::Cpu &c) {
    if (g_reentry || !on() || c.r[4].w[0] % 8u) return false;
    load();
    const std::uint32_t table = c.r[4].w[0];
    const std::int32_t laps = c.r[8].sw[0];
    const std::uint32_t at = places(c, c.r[5].sw[0], c.r[6].sw[0], c.r[7].w[0] != 0, laps ? laps : -1);
    c.r[2].sd[0] = static_cast<std::int32_t>(at - table) / 8;
    return true;
}
// GetLapTimesIndex(HighScoreTable *this, int track, int car_class, int direction)
bool lap_times_index(ps2::Cpu &c) {
    if (g_reentry || !on() || c.r[4].w[0] % 8u) return false;
    load();
    const std::uint32_t table = c.r[4].w[0] + kLapTimes;
    const std::uint32_t at = places(c, c.r[5].sw[0], c.r[6].sw[0], c.r[7].w[0] != 0, 0);
    c.r[2].sd[0] = static_cast<std::int32_t>(at - table) / 8;
    return true;
}

}  // namespace

bool on() { return native::modern_mode::on() && native::modern_memory::limits_on(); }

void lap(ps2::Cpu &c, int track, bool reverse, std::int32_t car_type, std::int32_t time, std::int32_t instead_of, bool only_first) {
    if (!on() || g_recording || time <= 0 || class_of(car_type) < 0) return;
    load();
    g_recording = true, g_recorded = car_type;
    const std::uint32_t at = places(c, track, 0, reverse, 0);
    g_recording = false;
    const std::uint32_t t = static_cast<std::uint32_t>(time);
    if (at == kNowhere || (only_first && ps2::ld32(at) <= t)) return;
    if (instead_of > 0)
        for (std::uint32_t p = 0; p < kPlaces; ++p) {
            if (ps2::ld32(at + p * 8) != static_cast<std::uint32_t>(instead_of) || static_cast<std::int32_t>(ps2::ld32(at + p * 8 + 4) >> 16) != car_type) continue;
            for (std::uint32_t q = p; q + 1 < kPlaces; ++q) ps2::st32(at + q * 8, ps2::ld32(at + q * 8 + 8)), ps2::st32(at + q * 8 + 4, ps2::ld32(at + q * 8 + 12));
            ps2::st32(at + (kPlaces - 1) * 8, kEmpty), ps2::st32(at + (kPlaces - 1) * 8 + 4, 0);
            break;
        }
    put_in(at, t, static_cast<std::uint32_t>(car_type) << 16);  // (the name: the first, as the profile's own)
    std::fprintf(stderr, "[records] a Free Run's lap: track %d%s, car %d, %.3f s; the class's best is %.3f s\n", track, reverse ? " reversed" : "", car_type, time / 4000.0, ps2::ld32(at) / 4000.0);
}

bool record(ps2::Cpu &c) {
    if (g_recording) return false;  // (our own call)
    const ps2::Cpu saved = c;
    const std::uint32_t racing = c.r[6].w[0];
    g_recording = true, g_recorded = type_of_car(racing ? ps2::ld32(racing) : 0);
    {
        const ps2::NoUnwind hold;
        ps2::call(c, game::HighScoreTable_MaybeRecordHighScore, 32);
    }
    const ps2::Reg128 result = c.r[2];
    std::fprintf(stderr, "[records] car %d, track %u, %u laps: %s of its class's best races\n", g_recorded, ps2::ld32(game::TheRaceParameters), ps2::ld32(game::TheRaceParameters + 0x2Cu),
                 (result.w[0] & 0xFFu) < kPlaces ? "one" : "none");
    g_recording = false;
    c = saved;
    c.r[2] = result;
    return true;
}

}  // namespace native::records

NFS_NATIVE(game::HighScoreTable_GetTotalTimesIndex_hook, "HighScoreTable::GetTotalTimesIndex", native::records::total_times_index);
NFS_NATIVE(game::HighScoreTable_GetLapTimesIndex_hook, "HighScoreTable::GetLapTimesIndex", native::records::lap_times_index);
