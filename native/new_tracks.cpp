// New tracks, Modern mode (the lead, 2026-11-10): an existing route with some of its barriers opened and the modelled road
// behind them given collision (barriers.cpp, road_collision.inc); the base route itself stays the original. (Research:
// NATIVE_PORT.md "Adding tracks".) The list (kNew):
//   67 "Palm City Street": route 62 (Palm City Island), the ramp between its two barriers (Tropics);
//   68 "Parkland Curve" (working name): route 11 (Coastal Parklands), the short curve at the junction south of the oval,
//      closed at both ends (Parkland; the location index for traffic / cop cars is the base's: GetLocationIndex).
//   69 "Palm City Night": route 65 (Palm City Sunset) as it is, for the night mode (the lead 2026-11-22: night is its own add-on track,
//      not the game's dusk / evening): its TrackInfo's TimeOfDay 3 (the game's head lamps on: CarE's TimeOfDay - 2 < 2);
//      the renderer asks racing_night_track() for the night look.
//   70 "Canyon Circuit" (H111, the lead 2026-11-22): a lap stitched from two routes - Rocky Canyons (23) forward, closed over
//      Wild Water's (21) bottom road. Its own route file (scripts/stitch_track.py -> track_editor/stitched/TRACKB70.LZC:
//      23's file with 21's sections, collision, path and markers merged), served by open_cd_file below past the disc
//      image's end (ps2::disc::add_file); its texture packs and TRACKA are 23's; a loop (Point2Point 0).
//   72 "The Lot": the alpha's developer test course (its track 54), its own route file and texture packs (scripts/the_lot.py).
//
// - The track list is the TrackInfo table (GLOBALB chunk 0x34201): LoaderTrackGeometry (0x00153258) points
//   TrackInfoTable at it and sets HighestTrackNumber = size / entry (66; an entry 0xA0 bytes in the beta, 0xA4 in the
//   release). After it, the table is copied into the Modern reserve (kReserve + 0x9000, below the road collision's
//   copies) with one more entry: 67 = 62's entry, TrackNumber / SameAsTrackNumber 67, Name "Palm City Street"; the
//   game's pointers then name the copy, so the track select, StartRace and the pickers all see it. 67 sits after every
//   layout, so no other track's record slot moves (the slots go by track number).
// - Files: a track's files are named from TheRaceParameters.TrackNumber (BeginGameFlowLoadingTrackSpecific: TRACKS\
//   TRACKA%d.BUN, TRACKB%d.LZC / .BUN; the texture packs TEX%dTRACK.BIN / TEX%dLOCATION.BIN): LoadResourceFile and
//   ChangeFilenameForHotChunking get 62's names for 67 (the caller's buffer, rewritten in place).
// - Records: none for 67 (race_choices.cpp's MaybeRecordHighScore guard): its record slot is not settled yet.
// Original: nothing (the hooks return at once). NFS_NEW_TRACKS=0: off.

#include "game/game.hpp"
#include "release_build.hpp"
#include "paths.hpp"
#include "hud_layout.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "new_tracks.hpp"
#include "save_file.hpp"
#include "solid_geometry.hpp"

#include "ps2/disc.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace native {
bool rt_traced_live();  // (gpu_renderer.hpp) ray tracing on and live now
}
namespace native::track_editor_menu {
void add_track_lock(ps2::Cpu &c, std::uint32_t screen);
}

namespace native::new_tracks {

namespace {

struct Point {
    float x, y;
};

constexpr std::uint32_t kLoaderGeometry = game::LoaderTrackGeometry_hook, kLoadResource = game::LoadResourceFile_hook;
constexpr std::uint32_t kHotChunking = game::ChangeFilenameForHotChunking_hook;
constexpr std::uint32_t kTable = game::TrackInfoTable, kHighest = game::HighestTrackNumber, kEntry = game::TrackInfo_Size;
constexpr std::uint32_t kCopy = native::modern_memory::kReserve + 0x9000u, kCopyRoom = 0x6000u;
struct NewTrack {
    int number, base;
    const char *name;
    Point barriers[4];
    int num_barriers;
    bool night = false;  // (TimeOfDay 3: the game's night; the renderer's night look)
    const char *file = nullptr;  // (a stitched track) its own TRACKB file in track_editor/stitched/: a loop of its own
    // (a stitched track) its in-race map: TEX<n>TRACK.BIN in track_editor/stitched/ (scripts/track_minimap.py: the base's
    // track textures with TRACK<n>_MAP drawn from the routes' own maps) and where the map lies on the world (TrackInfo +0x5C
    // TrackMapCalibrationUpperLeft, +0x64 ...MapWidthMetres; the script's TRACK<n>_MAP.json)
    float map_left = 0, map_top = 0, map_width = 0;
    bool own_logo = false;  // (a stitched track) its name logo LOGOTRACK<n> / <n>R in the front end's textures (scripts/track_logo.py)
    // (a stitched track) its length on the track select (TrackInfo +0x50, miles: scripts/stitch_track.py's), and its name text
    // (+0x48 / +0x4C TrackLanguageID / ReverseTrackLanguageID: kNameText + 2 x number (+1), answered by text())
    float length = 0;
    // (H116, the lead 2026-11-24: the track select's time-of-day choice) another time of day of a new layout: its
    // SameAsTrackNumber (the track select lists it under that layout: SelectableTrack's TimesOfDay); 0: a layout of its own
    int same_as = 0;
    // (the lead 2026-12-12: "add snow ... to the snow track we did as a weather selectable") a snow copy of a layout: listed
    // under it as a time of day of its own (the row's TimeOfDay 2, the sunset slot: the track select's third choice, shown
    // with the snow icon and "Snow"), raced with weather.cpp's snow on (racing_snow_track)
    bool snow = false;
};
constexpr std::uint32_t kNameText = 0x7F0E0300u;  // (stitch_track.py's NAME_TEXT)
constexpr NewTrack kNew[] = {
    // (M-WC, the lead's drawing 2026-12-09) his loop over Palm City's roads on route 62's file (scripts/stitch_drawn.py
    // scripts/tracks/palm_city_street.json -> TRACKB67.LZC), replacing the opened-route 67. The road we opened for the old 67
    // is on the lap and still has no collision in the file: its barriers stay listed, so barriers.cpp opens them and
    // road_collision.inc builds that road's ground at the race's start, as before
    {67, 62, "Palm City Street", {}, 0, false, "TRACKB67.LZC", -2071.28f, 293.07f, 2500.00f, true, 2.44f},
    // (M-WC, the lead 2026-12-10: "Overwrite the parkland curve with the one i made") his drawn loop over Coastal Parklands'
    // roads on route 11's file (scripts/stitch_drawn.py scripts/tracks/parkland_curve.json -> TRACKB68.LZC, TEX68TRACK.BIN),
    // replacing the opened-route 68 (route 11 with barriers (-203, -660), (-230, -678) opened and its road's collision made)
    // (the lead's F9s 2026-12-10: roads on his lap with no collision) the old 68's two opened barriers (its road's collision
    // made at the race's start, road_collision.inc) and road points at the other unrouted roads (515, 115), (-75, -201)
    {68, 11, "Parkland Curve", {{-203.0f, -660.0f}, {-230.0f, -678.0f}, {515.0f, 115.0f}, {-75.0f, -201.0f}}, 4, false, "TRACKB68.LZC", -1179.87f, 384.74f, 1950.00f, true, 3.02f},
    {69, 65, "Palm City Night", {}, 0, true},
    {70, 23, "Canyon Circuit", {}, 0, false, "TRACKB70.LZC", -1014.91f, 1748.21f, 3529.06f, true, 8.04f},
    // (H116) 70 overcast: the same lap stitched on Rocky Canyons' overcast copy (26) and Wild Water's (24): the recipe's
    // times_of_day (scripts/stitch_track.py -> TRACKB71.LZC, TEX71TRACK.BIN); its TrackInfo row is 26's (its TimeOfDay)
    {71, 26, "Canyon Circuit", {}, 0, false, "TRACKB71.LZC", -1014.91f, 1748.21f, 3529.06f, false, 8.04f, 70},
    // (the lead 2026-11-25: "the alpha version of the game has a map called 'the lot' ... a test course developers use")
    // The alpha's track 54 "The Lot" (A0.98: GLOBALB's TrackInfo "The Lot T54"; files TRACKS\TRACKB54.LZC, TEX54TRACK.BIN,
    // TEX54LOCATION.BIN in its archive, TRACKA54.BUN empty; the beta / release wipe entry 54 in LoaderTrackGeometry):
    // its files copied as TRACKB72.LZC / TEX72TRACK.BIN / TEX72LOCATION.BIN into track_editor/stitched/ (scripts/the_lot.py);
    // TRACKA is the base's. The alpha's route file as it is: the release loads it (measured 2026-11-25: a flat surface,
    // z -167.0 +- 0.05 over 700 m, banked walls round it; 3104 collision polygons; its own textures MAPPING (the checker),
    // GRASS, ST_ROADPLAIN, SKYDOME01-04); no AI routes, no start markers (the car is put at (-53, -452)), so: free run only
    {72, 42, "The Lot", {}, 0, false, "TRACKB72.LZC", 0, 0, 0, false, 1.0f},
    // (M-WC, the lead 2026-12-10: his drawn lap, raced as drawn, the start at his pin) Wine Country: Greece's roads - Calypso
    // Coast (32) and Ancient Ruins (31) backwards, joined over Mediterranean Paradise (33) - on 33's route file
    // (scripts/stitch_drawn.py scripts/tracks/wine_country.json -> TRACKB73.LZC, TEX73TRACK.BIN; the map and length its output)
    {73, 33, "Wine Country", {}, 0, false, "TRACKB73.LZC", -1522.73f, 1394.05f, 3005.00f, true, 9.17f},
    // National Forest in snow (H142's snow track: route 15, National Forest overcast, with weather.cpp's snow): route 15's
    // data as it is under number 77, a third choice of National Forest (12) on the track select
    {77, 15, "National Forest", {}, 0, false, nullptr, 0, 0, 0, false, 0, 12, true},
    // (the lead 2026-12-12: "add the corresponding weather that the locations have") the three drawn tracks' other time of
    // day, each the same lap built on EA's copy of the location (the recipes' times_of_day, scripts/stitch_drawn.py), listed
    // under its layout in the track select (same_as): Parkland Curve overcast (route 14 = 11 overcast), Wine Country at
    // sunset (36 = 33's), Palm City Street at sunset (65 = 62's). The row is the copy's base's (its TimeOfDay); the editor's
    // files, the records and the name logo are the layout's (layout_of)
    {74, 14, "Parkland Curve", {{-203.0f, -660.0f}, {-230.0f, -678.0f}, {515.0f, 115.0f}, {-75.0f, -201.0f}}, 4, false, "TRACKB74.LZC", -1179.87f, 384.74f, 1950.00f, false, 3.02f, 68},
    {75, 36, "Wine Country", {}, 0, false, "TRACKB75.LZC", -1522.73f, 1394.05f, 3005.00f, false, 9.17f, 73},
    {76, 65, "Palm City Street", {}, 0, false, "TRACKB76.LZC", -2071.28f, 293.07f, 2500.00f, false, 2.44f, 67},
    // (the lead, 2026-12-16: "snow versions of the 2 locations parklands area (4 tracks, 1 already done) and alpine (3 tracks), just like how we made
    // national forest snow mode ... the same fog level will be set for all tracks") Parklands: the overcast copies' data as they are, as 77 (80: the drawn
    // Parkland Curve's overcast, 74, with its files). Alpine has no overcast copy: its sunny files with route 14's fog, sky and no sun (scripts/snow_tracks.py)
    {78, 14, "Coastal Parklands", {}, 0, false, nullptr, 0, 0, 0, false, 0, 11, true},
    {79, 16, "Scenic Drive", {}, 0, false, nullptr, 0, 0, 0, false, 0, 13, true},
    {80, 14, "Parkland Curve", {{-203.0f, -660.0f}, {-230.0f, -678.0f}, {515.0f, 115.0f}, {-75.0f, -201.0f}}, 4, false, "TRACKB74.LZC", -1179.87f, 384.74f, 1950.00f, false, 3.02f, 68, true},
    {81, 41, "Fall Winds", {}, 0, false, "TRACKB81.LZC", 0, 0, 0, false, 0, 41, true},
    {82, 42, "Alpine Trail", {}, 0, false, "TRACKB82.LZC", 0, 0, 0, false, 0, 42, true},
    {83, 43, "Autumn Crossing", {}, 0, false, "TRACKB83.LZC", 0, 0, 0, false, 0, 43, true},
    // (the lead, 2026-12-25: "add alpine trail's night version") route 45 (Alpine Trail's evening copy) as it is, at night, as Palm City Night on
    // its sunset: Alpine Trail's fourth time of day (day, evening, snow, night; MENUITEM_4), locked without ray tracing (TRACK_BUILDER.md 15)
    {84, 45, "Alpine Trail Night", {}, 0, true},
};
constexpr int kLastNew = 84;
// the number its files carry in track_editor/stitched/ (80: 74's)
std::string file_number(const NewTrack &t) { return t.file ? std::string(t.file).substr(6, 2) : std::to_string(t.number); }
constexpr bool has_evening(const NewTrack &t) { return t.base / 10 == 4; }  // (Alpine's layouts: 44 - 46, time of day 4)
constexpr std::uint32_t layouts_of_their_own() {
    std::uint32_t n = 0;
    for (const NewTrack &t : kNew) n += t.same_as ? 0u : 1u;
    return n;
}
const NewTrack *find(std::uint32_t number) {
    for (const NewTrack &t : kNew)
        if (static_cast<std::uint32_t>(t.number) == number) return &t;
    return nullptr;
}
bool g_reentry_loader = false, g_reentry_load = false, g_reentry_hot = false;

bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_NEW_TRACKS"); return !(e && *e == '0'); }();
    return v && native::modern_mode::on() && native::modern_memory::limits_on();
}

// LoaderTrackGeometry(bChunk*): the game's, then the table copied with track 67 added
bool loader_geometry(ps2::Cpu &c) {
    if (g_reentry_loader || !on()) return false;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_loader = true;
        ps2::call(c, kLoaderGeometry, 32);
        g_reentry_loader = false;
    }
    c.r[31] = ra;
    const ps2::Reg128 result = c.r[2];
    const std::uint32_t table = ps2::ld32(kTable), highest = ps2::ld32(kHighest);
    if (table && table != kCopy && highest >= 62u && highest < static_cast<std::uint32_t>(kLastNew) &&
        static_cast<std::uint32_t>(kLastNew) * kEntry <= kCopyRoom) {
        for (std::uint32_t k = 0; k < highest * kEntry; ++k) ps2::st8(kCopy + k, ps2::ld8(table + k));
        for (std::uint32_t k = highest * kEntry; k < static_cast<std::uint32_t>(kLastNew) * kEntry; ++k) ps2::st8(kCopy + k, 0);
        for (const NewTrack &t : kNew) {
            // (cut 2, RELEASE_CUTS.md) the release has no The Lot (72: an alpha file): its row stays empty, as the game's own wiped entry 54, so
            // no list shows it. Palm City Night (69): Palm City's third time of day, locked without ray tracing (night_locked; 2026-12-25, was Extras' Test Map 4)
            if (native::release_build() && t.number == 72) continue;
            const std::uint32_t from = kCopy + static_cast<std::uint32_t>(t.base - 1) * kEntry, to = kCopy + static_cast<std::uint32_t>(t.number - 1) * kEntry;
            for (std::uint32_t k = 0; k < kEntry; ++k) ps2::st8(to + k, ps2::ld8(from + k));
            std::string name = t.name ? t.name : "";
            for (std::uint32_t k = 0; k < 32; ++k) ps2::st8(to + k, k < name.size() ? static_cast<std::uint8_t>(name[k]) : 0);
            ps2::st8(to + 0x41, static_cast<std::uint8_t>(t.number));  // TrackNumber
            ps2::st8(to + 0x42, static_cast<std::uint8_t>(t.same_as ? t.same_as : t.number));  // SameAsTrackNumber (a layout of its own, or its layout's)
            if (t.night) ps2::st16(to + 0x44, 3);  // TimeOfDay: night (the game's head lamps on)
            // (the lead, 2026-12-25: "keep the night version under the sunny and sunset variant") listed as a time of day of its base's layout
            // (65's SameAs: Palm City, 62); without ray tracing it is locked (night_locked: the track select's Locked panel, no race)
            if (t.night) ps2::st8(to + 0x42, ps2::ld8(from + 0x42));
            // TimeOfDay: the sunset slot (the track select's third choice; the lamps on). Alpine's evening (4) shows the sunset's icon object: its snow in the
            // overcast slot, which Alpine has not (weather.cpp raises it to 2 in the race)
            if (t.snow) ps2::st16(to + 0x44, has_evening(t) ? 1 : 2);
            if (t.file && !(t.snow && t.length <= 0)) ps2::st8(to + 0x43, 0);  // Point2Point: a stitched track is a loop (Alpine's snow copies: the base's)
            if (t.snow && t.length <= 0)           // its name texts: its layout's (EA's 16 names 11 for its reverse)
                for (std::uint32_t k = 0x48; k < 0x50; k += 4) ps2::st32(to + k, ps2::ld32(kCopy + static_cast<std::uint32_t>(t.same_as - 1) * kEntry + k));
            if (t.length > 0) {  // its own name texts and length
                ps2::st32(to + 0x48, kNameText + 2u * static_cast<std::uint32_t>(t.number));
                ps2::st32(to + 0x4C, kNameText + 2u * static_cast<std::uint32_t>(t.number) + 1u);
                ps2::st32(to + 0x50, std::bit_cast<std::uint32_t>(t.length));
            }
            if (t.map_width > 0) {                 // its own map's place (rotation +0x68 and the start line's angle: the base's)
                ps2::st32(to + 0x5C, std::bit_cast<std::uint32_t>(t.map_left));
                ps2::st32(to + 0x60, std::bit_cast<std::uint32_t>(t.map_top));
                ps2::st32(to + 0x64, std::bit_cast<std::uint32_t>(t.map_width));
            }
            std::fprintf(stderr, "[tracks] track %d \"%s\" added (route %d's data%s)%s\n", t.number, name.c_str(), t.base,
                         t.night ? ", night" : t.file ? ", its own stitched route file" : ", its barriers opened",
                         t.same_as ? (", a time of day of " + std::to_string(t.same_as)).c_str() : "");
        }
        ps2::st32(kTable, kCopy);
        ps2::st32(kHighest, static_cast<std::uint32_t>(kLastNew));
    }
    c.r[2] = result;
    return true;
}

bool g_own_front_end = false;  // FRONTB served from track_editor/stitched/ (open_cd_file)

std::string stitched_path(const char *name) {
    const char *dir = std::getenv("NFS_TRACK_DIR");
    return std::string(dir && *dir ? dir : native::paths::data("track_editor")) + "/stitched/" + name;
}

bool stitched_exists(const NewTrack &, const std::string &name) {
    return std::filesystem::exists(stitched_path(name.c_str()));
}

// "...67..." in a track file name -> "...62..." (TRACKA67, TRACKB67, TEX67TRACK, TEX67LOCATION)
void remap(std::uint32_t name) {
    const NewTrack *t = name ? find(ps2::ld32(game::TheRaceParameters)) : nullptr;
    if (!t) return;
    const std::string number = std::to_string(t->number);
    std::string s;
    for (std::uint32_t k = 0; k < 64; ++k) {
        const char ch = static_cast<char>(ps2::ld8(name + k));
        if (!ch) break;
        s += ch;
    }
    for (const std::string key : {"TRACKA" + number, "TRACKB" + number, "TEX" + number}) {
        const std::size_t at = s.find(key);
        if (at == std::string::npos) continue;
        if (t->file && key[5] == 'B') return;  // (a stitched track's route file is its own: open_cd_file)
        if (t->file && key[0] == 'T' && key[1] == 'E' && s.compare(at + key.size(), 5, "TRACK") == 0 && stitched_exists(*t, "TEX" + file_number(*t) + "TRACK.BIN"))
            return;  // (and its track textures, with its map)
        if (t->file && key[0] == 'T' && key[1] == 'E' && s.compare(at + key.size(), 8, "LOCATION") == 0 && stitched_exists(*t, "TEX" + file_number(*t) + "LOCATION.BIN"))
            return;  // (its location textures when it has its own: the Lot)
        const std::size_t digits = at + key.size() - 2;  // (the base routes have two digits, as the new ones)
        ps2::st8(name + static_cast<std::uint32_t>(digits), static_cast<std::uint8_t>('0' + t->base / 10));
        ps2::st8(name + static_cast<std::uint32_t>(digits) + 1, static_cast<std::uint8_t>('0' + t->base % 10));
        static int told = 0;
        if (told++ < 16) std::fprintf(stderr, "[tracks] %s -> route %d's file\n", s.c_str(), t->base);
        return;
    }
}

// LoadResourceFile(char const*, ResourceFileType, int, void (*)(int), int)
bool load_resource(ps2::Cpu &c) {
    if (g_reentry_load || !on()) return false;
    remap(c.r[4].w[0]);
    return false;  // the game's, with the name as it is now
}

// ChangeFilenameForHotChunking(ResourceFile*, char const*)
bool hot_chunking(ps2::Cpu &c) {
    if (g_reentry_hot || !on()) return false;
    remap(c.r[5].w[0]);
    return false;
}

// OpenCDFile(int* fad, int* size, char const* name): a stitched track's own route file (kNew's `file`, in
// track_editor/stitched/; NFS_TRACK_DIR as the track files) is served past the disc image's end (ps2::disc::add_file); the
// game then reads it as any file on the disc (its frame address = sector + 150, ReadCDSectorASync). Any other name: the game's.
bool open_cd_file(ps2::Cpu &c) {
    if (!on()) return false;
    std::string s;
    for (std::uint32_t k = 0, at = c.r[6].w[0]; k < 64; ++k) {
        const char ch = static_cast<char>(ps2::ld8(at + k));
        if (!ch) break;
        s += static_cast<char>(ch == '/' ? '\\' : std::toupper(static_cast<unsigned char>(ch)));
    }
    // the front end's file with the new tracks' name logos (scripts/track_logo.py: FRONTB with LOGOTRACK70 / 70R added)
    // (off unless NFS_TRACK_LOGOS=1: the lead's Single Race crashed with it, 2026-11-23 - bad memory from the car select on,
    // eFixUpTables then read freed memory; the cause not found yet)
    static const bool logos = [] { const char *e = std::getenv("NFS_TRACK_LOGOS"); return e && *e == '1'; }();
    for (const char *f : {"FRONTB.LZC", "FRONTB.BUN"}) {
        if (!logos) break;
        const std::string name = std::string("FRONTEND\\") + f;
        if (s.size() < name.size() || s.compare(s.size() - name.size(), std::string::npos, name) != 0) continue;
        std::uint32_t bytes = 0;
        const std::uint32_t sector = ps2::disc::add_file(stitched_path(f), &bytes);
        if (!sector) return false;  // (not built: the disc's)
        ps2::st32(c.r[4].w[0], sector + 150u);
        ps2::st32(c.r[5].w[0], bytes);
        c.r[2].sd[0] = 1;
        g_own_front_end = true;
        std::fprintf(stderr, "[tracks] %s -> %s (%u bytes: the new tracks' name logos)\n", s.c_str(), stitched_path(f).c_str(), bytes);
        return true;
    }
    for (const NewTrack &t : kNew) {
        if (!t.file) continue;
        const std::string asked = std::to_string(t.number), tex = "TEX" + file_number(t) + "TRACK.BIN", loc = "TEX" + file_number(t) + "LOCATION.BIN";
        const auto named = [&](const std::string &f) { return s.size() > f.size() && s.compare(s.size() - f.size(), std::string::npos, f) == 0 && s[s.size() - f.size() - 1] == '\\'; };
        const char *file = named("TRACKB" + asked + ".LZC") ? t.file : named("TEX" + asked + "TRACK.BIN") ? tex.c_str() : named("TEX" + asked + "LOCATION.BIN") && stitched_exists(t, loc) ? loc.c_str() : nullptr;
        if (!file) continue;
        const std::string path = stitched_path(file);
        std::uint32_t bytes = 0;
        const std::uint32_t sector = ps2::disc::add_file(path, &bytes);
        if (!sector) {
            static int told = 0;
            if (told++ < 4) std::fprintf(stderr, "[tracks] %s: no stitched file %s (scripts/stitch_track.py makes it)\n", s.c_str(), path.c_str());
            return false;  // (the game's: not on the disc, the load fails as for any missing file)
        }
        ps2::st32(c.r[4].w[0], sector + 150u);
        ps2::st32(c.r[5].w[0], bytes);
        c.r[2].sd[0] = 1;
        static int told = 0;
        if (told++ < 8) std::fprintf(stderr, "[tracks] %s -> %s (%u bytes)\n", s.c_str(), path.c_str(), bytes);
        return true;
    }
    return false;
}

// SprintfAndHash(char const* format, int): the track select's art for 67 is route 62's: its preview picture "TRACK%d"
// and its 3D mini model "TRACK%d_MINI" (the carousel's thumbnail objects TN_TRACK%d stay their own: 62's object would
// leave 62's place)
bool sprintf_and_hash(ps2::Cpu &c) {
    const NewTrack *t = on() ? find(c.r[5].w[0]) : nullptr;
    if (!t) return false;
    std::string f;
    for (std::uint32_t k = 0, at = c.r[4].w[0]; k < 24; ++k) {
        const char ch = static_cast<char>(ps2::ld8(at + k));
        if (!ch) break;
        f += ch;
    }
    if (f == "TRACK%d" || f == "TRACK%d_MINI") c.r[5].sd[0] = t->base;
    return false;  // the game's, with that number
}

// SelectableTrack::PickTrackTextureForSlideshow(this, TexturePack*): the track select's background changes every few
// seconds to "TRACK%d%s%s%s" - BaseTrackInfo->TrackNumber (this +0x24, +0x41), "R" reversed, a letter A / B / C by chance,
// the time of day - printed with bSPrintf, not SprintfAndHash: a new track's number names no picture, and after the first
// ("TRACK%d", its base's by sprintf_and_hash) the background fell to the default texture (the lead's F9 2026-12-12:
// "only one background photo ... the other background slots just show the default texture"). The game's own function,
// run with the base's number in the track's row for the call.
bool g_reentry_slideshow = false;
bool slideshow_texture(ps2::Cpu &c) {
    if (g_reentry_slideshow || !on()) return false;
    const std::uint32_t info = ps2::ld32(c.r[4].w[0] + 0x24u);
    const NewTrack *t = info ? find(static_cast<std::uint32_t>(static_cast<std::int8_t>(ps2::ld8(info + 0x41u)))) : nullptr;
    // (a snow copy chosen: its time of day - the sunset slot - names no picture of that location: its base's time for the call)
    const std::uint32_t tod = ps2::ld32(c.r[4].w[0] + 0x18u), tod_info = tod ? ps2::ld32(tod + 8u) : 0;
    const NewTrack *sn = tod_info ? find(static_cast<std::uint32_t>(static_cast<std::int8_t>(ps2::ld8(tod_info + 0x41u)))) : nullptr;
    if (sn && !sn->snow && !sn->night) sn = nullptr;  // (the night copy too: the game has no night pictures of Palm City, its base's - sunset - shown)
    // (2026-12-16) Alpine's evening, time of day 4: the game has no name for it here (a placeholder behind "Dawn"); its pictures are TRACK41A_SUNSET .., forward
    // only: the day's for the reversed
    const bool dawn = tod_info && static_cast<std::int16_t>(ps2::ld16(tod_info + 0x44u)) == 4;
    if (!t && !sn && !dawn) return false;
    const ps2::Cpu saved = c;
    const std::uint16_t own_tod = sn || dawn ? ps2::ld16(tod_info + 0x44u) : 0;
    if (dawn) ps2::st16(tod_info + 0x44u, ps2::ld32(c.r[4].w[0] + 0x0Cu) ? 0u : 2u);
    if (sn) {
        const std::uint16_t base_tod = ps2::ld16(ps2::ld32(kTable) + static_cast<std::uint32_t>(sn->base - 1) * kEntry + 0x44u);
        // (a night copy on Alpine's evening, 4: no name for it here either - the dawn's pictures, as above)
        ps2::st16(tod_info + 0x44u, base_tod == 4 ? (ps2::ld32(c.r[4].w[0] + 0x0Cu) ? 0u : 2u) : base_tod);
    }
    const std::uint8_t own = ps2::ld8(info + 0x41u);
    if (t) ps2::st8(info + 0x41u, static_cast<std::uint8_t>(t->base));
    {
        const ps2::NoUnwind hold;
        g_reentry_slideshow = true;
        ps2::call(c, game::SelectableTrack_PickTrackTextureForSlideshow, 32);
        g_reentry_slideshow = false;
    }
    ps2::st8(info + 0x41u, own);
    if (sn || dawn) ps2::st16(tod_info + 0x44u, own_tod);
    const ps2::Reg128 result = c.r[2];
    c = saved;
    c.r[2] = result;
    return true;
}

// TODMenuManager::SetCurrentTrack(this, SelectableTrack *current): the track select's time-of-day choices - one menu item
// (MENUITEM_<k>, k from 1 in time-of-day order) per time of day the layout has, each with its icon object
// (TrackInfoTimeOfDayIcons[tod]: TOD_3PM, TOD_OVERCAST, TOD_SUNSET, TOD_NIGHT) and name (TimeOfDayNames[tod]). A layout
// with a snow copy (its row's TimeOfDay 2): after the game's own, the sunset icon object shows the snow icon (the
// master's drawing, track_editor/stitched/TOD_SNOW.rgba, on a texture name of its own; hud_layout::set_texture_picture)
// and its item reads "Snow"; any other layout: the object's own texture back.
constexpr std::uint32_t kSnowText = kNameText + 199u;  // (text(): "Snow")
std::uint32_t hash_of(const std::string &text);
// The screen has two name texts for the choices, MENUITEM_1 / MENUITEM_2 (EA's layouts have at most two times of day): a
// third, MENUITEM_3, is a copy of MENUITEM_2 one row (50) lower in our memory, linked into the screen's object list before
// the screen's menu is built (the FlailerMenu constructor's hook, track_editor_menu.cpp, calls add_tod_item for every
// screen: only the track select has MENUITEM_2 and TOD_SUNSET), as the main menu's fourth item is made.
constexpr std::uint32_t kTodItem = native::modern_memory::kReserve + 0xFE00u;  // 0x100: a FlailerTextChunk and its string
constexpr std::uint32_t kTodItem4 = native::modern_memory::kTrackLockObjects + 0xC00u;  // (the fourth's: past the track select's Locked panel)
}  // namespace
void add_tod_item(ps2::Cpu &c, std::uint32_t screen_hash) {
    if (!on() || !screen_hash) return;
    std::uint32_t screen = 0;
    {
        const ps2::Cpu saved = c;
        const ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(screen_hash);
        ps2::call(c, game::FindFlailerScreen, 32);
        screen = c.r[2].w[0];
        c = saved;
    }
    if (!screen) return;
    const std::uint32_t head = screen + 0x20;
    std::uint32_t item2 = 0;
    bool icon = false, has3 = false, has4 = false;
    for (std::uint32_t o = ps2::ld32(head), n = 0; o && o != head && n < 1024; o = ps2::ld32(o), ++n) {
        const std::uint32_t h = ps2::ld32(o + 0x08);
        if (h == hash_of("MENUITEM_2")) item2 = o;
        icon = icon || h == hash_of("TOD_SUNSET");
        has3 = has3 || h == hash_of("MENUITEM_3");
        has4 = has4 || h == hash_of("MENUITEM_4");
    }
    if (item2 && icon) native::track_editor_menu::add_track_lock(c, screen);  // (the Locked panel: Night without ray tracing)
    if (!item2 || !icon) return;
    // (2026-12-25, Alpine Trail Night: a layout of four times of day - day, evening, snow, night) a fourth, MENUITEM_4, one more row lower
    const auto add = [&](std::uint32_t at, const char *name, float below) {
        for (std::uint32_t k = 0; k < 0x100; ++k) ps2::st8(at + k, k < 0x64 ? ps2::ld8(item2 + k) : 0);
        ps2::st32(at + 0x08, hash_of(name));
        for (std::uint32_t k = 0; k < 24; ++k) ps2::st8(at + 0x10 + k, k < std::strlen(name) ? static_cast<std::uint8_t>(name[k]) : 0);
        ps2::st32(at + 0x2C, 0);  // pFlailerStrip: its own, made when it is first drawn
        ps2::st8(at + 0x2B, 1);   // DirtyFlag
        ps2::st32(at + 0x34, std::bit_cast<std::uint32_t>(std::bit_cast<float>(ps2::ld32(item2 + 0x34)) + below));  // TopLeftY
        ps2::st32(at + 0x60, kSnowText);  // LanguageID
        const std::uint32_t last = ps2::ld32(head + 4);
        ps2::st32(at, head), ps2::st32(at + 4, last);
        ps2::st32(last, at), ps2::st32(head + 4, at);
        ps2::st16(screen + 0x1C, static_cast<std::uint16_t>(ps2::ld16(screen + 0x1C) + 1));  // NumObjects
        std::fprintf(stderr, "[tracks] track select: a time-of-day name (%s) added to the screen\n", name);
    };
    if (!has3) add(kTodItem, "MENUITEM_3", 50.0f);
    if (!has4) add(kTodItem4, "MENUITEM_4", 100.0f);
}
namespace {
bool g_reentry_tod = false;
std::uint32_t g_sunset_texture = 0;
std::atomic<int> g_selected{0};  // the track select's current track (its layout's number), as TODMenuManager::SetCurrentTrack last got it
std::uint32_t g_current = 0;      // its SelectableTrack (CurrentTimeOfDay +0x18: the chosen time of day's TimeOfDayTrack, its row +8)
}  // namespace

// The track select's spinning 3D map of a new track (the lead 2026-12-12: "adjust the 3d spinning maps of the track
// select to reflect the shape of our track"). The game draws the model TRACK<n>_MINI of the selected track
// (SelectableTrack.TrackModel +0x28, FRONTB.BUN; a new track's is its base's, sprintf_and_hash below); for a track with a
// map of its own (track_editor/stitched/TRACK<n>_MINI.bin, scripts/track_mini_model.py: its lap as EA's ribbon with
// walls, in the base model's scale, colours and texture mapping) the native draw gets that mesh instead: all of it in the
// model's first drawn strip (`fill`), the other strips empty, so the game's own strips' textures and shading draw it.
// File: "NFSMINI1", u32 vertices, u32 indices, vertices of 28 bytes (x y z s t floats, rgba, normal 3 x s8, pad), u16 indices.
std::shared_ptr<const native::SolidMesh> mini_mesh(std::uint32_t solid, std::uint32_t name_hash, std::size_t strips, std::size_t fill) {
    const int track = g_selected.load(std::memory_order_relaxed);
    if (!track || !on() || fill >= strips) return nullptr;
    const NewTrack *t = find(track);
    if (!t || !t->file) return nullptr;
    struct Entry {
        int track;
        std::uint32_t solid;
        std::size_t strips, fill;
        std::shared_ptr<const native::SolidMesh> mesh;
    };
    static std::vector<Entry> cache;
    for (const Entry &e : cache)
        if (e.track == track && e.solid == solid && e.strips == strips && e.fill == fill) return e.mesh;
    std::shared_ptr<native::SolidMesh> mesh;
    const std::string path = stitched_path(("TRACK" + std::to_string(track) + "_MINI.bin").c_str());
    if (std::FILE *f = std::fopen(path.c_str(), "rb")) {
        char magic[8] = {};
        std::uint32_t counts[2] = {};
        if (std::fread(magic, 1, 8, f) == 8 && std::memcmp(magic, "NFSMINI1", 8) == 0 && std::fread(counts, 4, 2, f) == 2 && counts[0] && counts[0] <= 65535 &&
            counts[1] && counts[1] % 3 == 0 && counts[1] < (1u << 20)) {
            mesh = std::make_shared<native::SolidMesh>();
            mesh->solid = solid, mesh->name_hash = name_hash;
            mesh->strips.resize(strips);
            for (std::size_t k = 0; k < strips; ++k) mesh->strips[k].entry = static_cast<int>(k);
            native::StripMesh &st = mesh->strips[fill];
            st.vertices.resize(counts[0]), st.indices.resize(counts[1]);
            bool ok = true;
            for (native::Vertex &v : st.vertices) {
                float xyzst[5];
                std::uint8_t rgba[4];
                std::int8_t n[4];
                ok = ok && std::fread(xyzst, 4, 5, f) == 5 && std::fread(rgba, 1, 4, f) == 4 && std::fread(n, 1, 4, f) == 4;
                v.x = xyzst[0], v.y = xyzst[1], v.z = xyzst[2], v.s = xyzst[3], v.t = xyzst[4];
                v.r = rgba[0], v.g = rgba[1], v.b = rgba[2], v.a = rgba[3];
                v.nx = n[0], v.ny = n[1], v.nz = n[2], v.pad = 0;
            }
            ok = ok && std::fread(st.indices.data(), 2, counts[1], f) == counts[1];
            for (const std::uint16_t i : st.indices) ok = ok && i < counts[0];
            if (ok) {
                mesh->triangles = counts[1] / 3;
                native::set_bounds(*mesh);
                std::fprintf(stderr, "[tracks] track %d's 3D map: %s (%u vertices, %u triangles) in place of the model's %zu strips\n", track, path.c_str(),
                             counts[0], counts[1] / 3, strips);
            } else {
                mesh.reset();
            }
        }
        std::fclose(f);
    }
    if (cache.size() > 64) cache.clear();
    cache.push_back(Entry{track, solid, strips, fill, mesh});
    return mesh;
}

namespace {
bool tod_menu(ps2::Cpu &c) {
    if (g_reentry_tod || !on()) return false;
    const ps2::Cpu saved = c;
    const ps2::Reg128 ra = c.r[31];
    {
        const ps2::NoUnwind hold;
        g_reentry_tod = true;
        ps2::call(c, game::TODMenuManager_SetCurrentTrack, 32);
        g_reentry_tod = false;
    }
    const ps2::Reg128 result = c.r[2];
    c = saved;
    c.r[2] = result, c.r[31] = ra;
    const std::uint32_t screen_hash = ps2::ld32(saved.r[4].w[0]), current = saved.r[5].w[0];
    const std::uint32_t info = current ? ps2::ld32(current + 0x24u) : 0;
    g_current = info ? current : 0;  // (night_locked: the chosen time of day, read each frame)
    if (!info) return true;
    const int layout = static_cast<std::int8_t>(ps2::ld8(info + 0x41u));
    g_selected.store(layout, std::memory_order_relaxed);  // (mini_mesh: the track whose 3D map is drawn)
    bool snow = false, evening = false;
    for (const NewTrack &t : kNew)
        if (t.snow && t.same_as == layout) snow = true, evening = has_evening(t);
    const std::uint32_t icon = hash_of("TOD_SUNSET"), snow_texture = hash_of("TOD_SNOW_OURS");
    const auto guest_call = [&](std::uint32_t fn, std::uint32_t a0, std::uint32_t a1, std::uint32_t a2) {
        const ps2::Cpu keep = c;
        {
            const ps2::NoUnwind hold;
            c.r[4].sd[0] = static_cast<std::int32_t>(a0), c.r[5].sd[0] = static_cast<std::int32_t>(a1), c.r[6].sd[0] = static_cast<std::int32_t>(a2);
            ps2::call(c, fn, 32);
        }
        const std::uint32_t r = c.r[2].w[0];
        c = keep;
        return r;
    };
    g_sunset_texture = icon;  // (the object's own texture has its name in the front end's file; not read from the object: a loaded state's can have the snow's)
    const std::uint32_t other = hash_of("TOD_OVERCAST");  // (its texture: the same name)
    if (!evening) guest_call(game::FlailerChangeTexture, screen_hash, other, other);
    const std::string file = stitched_path("TOD_SNOW.rgba");
    if (snow && std::filesystem::exists(file)) {
        native::hud_layout::set_texture_picture(snow_texture, {std::filesystem::absolute(file).string()}, g_sunset_texture);
        guest_call(game::FlailerChangeTexture, screen_hash, evening ? other : icon, snow_texture);
        if (evening) guest_call(game::FlailerChangeTexture, screen_hash, icon, g_sunset_texture);
        // the names: the game counts them by the time of day's number, the icons, the frame and the pad go by the list (the table's order: the snow last) -
        // named here in the list's order, the chosen one's item the active one (SelectableTrack: TimesOfDay +8.., CurrentTimeOfDay +0x18; a TimeOfDayTrack's row +8)
        const std::uint32_t table = ps2::ld32(kTable), highest = ps2::ld32(kHighest), chosen = ps2::ld32(current + 0x18u) ? ps2::ld32(ps2::ld32(current + 0x18u) + 8u) : 0;
        int item = 0, snow_item = 0;
        for (std::uint32_t k = 0; k < highest; ++k) {
            const std::uint32_t row = table + k * kEntry;
            if (!ps2::ld8(row + 0x40) || static_cast<std::int8_t>(ps2::ld8(row + 0x42)) != layout) continue;
            const NewTrack *own = find(static_cast<std::uint32_t>(static_cast<std::int8_t>(ps2::ld8(row + 0x41))));
            const int tod = static_cast<std::int16_t>(ps2::ld16(row + 0x44));
            const std::uint32_t name = hash_of(("MENUITEM_" + std::to_string(++item)).c_str());
            if (own && own->snow) snow_item = item;
            if (tod >= 0 && tod < 5) guest_call(game::FlailerSetLanguageID, screen_hash, name, own && own->snow ? kSnowText : ps2::ld32(game::TimeOfDayNames + 4u * static_cast<std::uint32_t>(tod)));
            if (evening && row == chosen && result.sd[0] != -1) {  // (-1: the same track, a press up / down: the menu steps its item itself)
                guest_call(game::SetActiveMenuItem, name, 0, 0);
                c.r[2].sd[0] = item;
            }
        }
        item = snow_item;
        static int told = 0;
        if (told++ < 2) std::fprintf(stderr, "[tracks] track select: layout %d's snow choice (item %d, the snow icon)\n", layout, item);
    } else {
        guest_call(game::FlailerChangeTexture, screen_hash, icon, g_sunset_texture);
        // (the third name is ours: the game hides it only on a layout of two times of day) hidden unless the layout has a
        // third time of day of the game's own kind
        bool third = false;
        for (std::uint32_t k = 0, n = 0, table = ps2::ld32(kTable); k < ps2::ld32(kHighest); ++k) {
            const std::uint32_t row = table + k * kEntry;
            if (ps2::ld8(row) && static_cast<std::int8_t>(ps2::ld8(row + 0x42)) == layout && ++n >= 3) third = true;
        }
        if (!third) guest_call(game::FlailerSetVisibility, screen_hash, hash_of("MENUITEM_3"), 0);  // FLAILER_OBJECT_INVISIBLE
        // (2026-12-25) a layout with the night copy (Palm City: Sunny / Sunset / Night): the names in the list's order, as the snow's above (the
        // game counts them by the time of day's number; the icons go by the list - its own TOD_NIGHT for the third)
        bool night = false;
        for (const NewTrack &t : kNew)
            if (t.night && ps2::ld32(kTable) == kCopy && static_cast<std::int8_t>(ps2::ld8(kCopy + static_cast<std::uint32_t>(t.number - 1) * kEntry + 0x42)) == layout) night = true;
        for (std::uint32_t k = 0, item = 0, table = ps2::ld32(kTable); night && k < ps2::ld32(kHighest); ++k) {
            const std::uint32_t row = table + k * kEntry;
            if (!ps2::ld8(row + 0x40) || static_cast<std::int8_t>(ps2::ld8(row + 0x42)) != layout) continue;
            const int tod = static_cast<std::int16_t>(ps2::ld16(row + 0x44));
            if (tod >= 0 && tod < 5)
                guest_call(game::FlailerSetLanguageID, screen_hash, hash_of(("MENUITEM_" + std::to_string(++item)).c_str()), ps2::ld32(game::TimeOfDayNames + 4u * static_cast<std::uint32_t>(tod)));
        }
    }
    // (2026-12-25) the fourth name (ours, add_tod_item): shown only on a layout of four times of day (Alpine Trail: day, evening, snow, night)
    {
        int rows = 0;
        for (std::uint32_t k = 0, table = ps2::ld32(kTable); k < ps2::ld32(kHighest); ++k) {
            const std::uint32_t row = table + k * kEntry;
            if (ps2::ld8(row) && static_cast<std::int8_t>(ps2::ld8(row + 0x42)) == layout) ++rows;
        }
        guest_call(game::FlailerSetVisibility, screen_hash, hash_of("MENUITEM_4"), rows >= 4 ? 1u : 0u);
    }
    return true;
}

// FigureOutTrackNameImageHash(int track, int): the name logo "LOGOTRACK%2d" of route 62 for 67
// (H116) a track with its own logo (scripts/track_logo.py) keeps the game's hash of its own name (LOGOTRACK70, + "R"
// reversed, + "_FR" in French: the game's function, called again), a texture the front end's pack does not have (the
// object takes its base's logo texture's TextureInfo meanwhile: its size); that hash gets the logo's raw picture (track_editor/stitched/
// LOGOTRACK<n>[R].rgba), drawn on whatever bitmap object shows it (hud_layout::set_texture_picture: the track select's
// and the event details' logo object 0xF60114E4, their place, slide, fades and 16:9 layout the game's). No picture file:
// the base's logo, as before
bool track_name_image(ps2::Cpu &c) {
    static bool reentry = false;
    if (reentry) return false;
    const NewTrack *t = on() ? find(c.r[4].w[0]) : nullptr;
    if (!t) return false;
    if (t->own_logo && g_own_front_end) return false;  // (NFS_TRACK_LOGOS=1: the textures are in the front end's file)
    const bool reverse = c.r[5].w[0] == 1;
    const std::string file = stitched_path(("LOGOTRACK" + std::to_string(t->number) + (reverse ? "R" : "") + ".rgba").c_str());
    if (!t->own_logo || !std::filesystem::exists(file)) {
        c.r[4].sd[0] = t->base;
        return false;
    }
    // the game's hash for this track and for its base (the stand-in: the base's logo texture, its size and S / T)
    const ps2::Cpu saved = c;
    std::uint32_t hash = 0, base = 0;
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::FigureOutTrackNameImageHash, 32);
        hash = c.r[2].w[0];
        c.r[4] = saved.r[4], c.r[5] = saved.r[5];
        c.r[4].sd[0] = t->base;
        ps2::call(c, game::FigureOutTrackNameImageHash, 32);
        base = c.r[2].w[0];
        reentry = false;
    }
    c = saved;
    c.r[2].sd[0] = static_cast<std::int32_t>(hash);
    native::hud_layout::set_texture_picture(hash, {std::filesystem::absolute(file).string()}, base);
    static int told = 0;
    if (told++ < 4) std::fprintf(stderr, "[tracks] track %d's own name logo%s: texture %08X -> %s\n", t->number, reverse ? " (reverse)" : "", hash, file.c_str());
    return true;
}

// RaceParameters::GetLocationIndex(RaceParameters*): a new track is in its base route's location (the game's (number / 10)
// - 1 made 68 the Tropics: its traffic / cop car picks)
bool location_index(ps2::Cpu &c) {
    const NewTrack *t = on() ? find(ps2::ld32(c.r[4].w[0])) : nullptr;
    if (!t) return false;
    const int location = t->base / 10;
    c.r[2].sd[0] = location == 6 ? 4 : location - 1;
    return true;
}

// (M-WC, the lead's race on Wine Country 2026-12-10: AI ahead of him, he shown 1st) TrackPathManager::UpdatePosition(
// TrackPathManager*, TrackPathCoordinate*, bVector2 const*): a car that moved over 128 units since its last update (a reset)
// is found again by the NEAREST lap point in 2-D - on a drawn lap that passes close to itself (Wine Country: 43 units apart
// at the start's hairpin, 28 at a crossing) that can be the other pass, ~500 / ~4,000 units off: the car's distance round
// the lap - its race position - jumps. On a stitched track that point is found by the game's own FindClosestPoint(position,
// d): near the position AND within ~100 of the distance the car had (its previous DistanceAroundTrack, forward); the game's
// update then runs from it as from any tracked point. Other tracks: the game's as is. TrackPathCoordinate: Position +0,
// pTrackPoint +8, DistanceAroundTrack +0x14; TrackPathManager: TrackLength +0, ReverseTrackDirection +4.
bool update_position(ps2::Cpu &c) {
    const NewTrack *t = on() ? find(ps2::ld32(game::TheRaceParameters)) : nullptr;
    if (!t || !t->file) return false;
    const std::uint32_t mgr = c.r[4].w[0], tpc = c.r[5].w[0], pos = c.r[6].w[0];
    static const bool enabled = [] { const char *v = std::getenv("NFS_LAP_REFIND"); return !(v && *v == '0'); }();
    if (!enabled || !mgr || !tpc || !pos || !ps2::ld32(tpc + 8)) return false;
    const auto ldf = [](std::uint32_t a) { return std::bit_cast<float>(ps2::ld32(a)); };
    const float dx = ldf(pos) - ldf(tpc), dy = ldf(pos + 4) - ldf(tpc + 4);
    if (dx * dx + dy * dy <= 128.0f * 128.0f) return false;  // (tracked: the game's own walk)
    float d = ldf(tpc + 0x14);
    if (ps2::ld32(mgr + 4)) d = ldf(mgr) - d;  // (a reversed race keeps the distance the other way; the points are forward)
    // (the lead's Parkland race 2026-12-10: the grid set-up moves every car 400+ units - there the old distance means
    // nothing) the distance-guided point is taken only when it is about as near in 2-D as the plain nearest one (both
    // passes close to the car: the case this is for); a car far from its old distance's point keeps the game's own search
    const ps2::Cpu saved = c;
    std::uint32_t point = 0, nearest = 0;
    {
        ps2::NoUnwind hold;
        c.r[4].w[0] = mgr, c.r[5].w[0] = pos;
        c.f[12] = std::bit_cast<std::uint32_t>(d);
        ps2::call(c, game::TrackPathManager_FindClosestPointNear, 32);
        point = c.r[2].w[0];
        c = saved;
        c.r[4].w[0] = mgr, c.r[5].w[0] = pos;
        ps2::call(c, game::TrackPathManager_FindClosestPoint, 32);
        nearest = c.r[2].w[0];
    }
    c = saved;
    const auto gap = [&](std::uint32_t q) { const float ex = ldf(q) - ldf(pos), ey = ldf(q + 4) - ldf(pos + 4); return std::sqrt(ex * ex + ey * ey); };
    if (point && nearest && point != nearest && gap(point) > gap(nearest) + 40.0f) point = 0;  // (not ambiguous: the game's)
    if (point) {
        // (the lead's Parkland race 2026-12-10 hung in AICarController::DoStickyDecisions: the hook moved pTrackPoint but left
        // SplineParam where the car had been, so the game's spline search started far off) the parameter set as the game
        // sets it on a new point: the point's index on its path (TrackPathPoint 0x14 each from pPoints, mgr +0x14; its
        // PathNumber s8 +8; TrackPath 0x28 each from pPaths, mgr +0xC, BeginPointNumber s16 +2)
        const std::uint32_t points = ps2::ld32(mgr + 0x14), paths = ps2::ld32(mgr + 0xC);
        const std::int32_t index = static_cast<std::int32_t>((point - points) / 0x14u);
        const std::int32_t path = static_cast<std::int8_t>(ps2::ld8(point + 8));
        const std::int32_t begin = static_cast<std::int16_t>(ps2::ld16(paths + static_cast<std::uint32_t>(path) * 0x28u + 2u));
        ps2::st32(tpc + 0xC, std::bit_cast<std::uint32_t>(static_cast<float>(index - begin)));
        ps2::st32(tpc + 8, point);
        ps2::st32(tpc, ps2::ld32(pos));
        ps2::st32(tpc + 4, ps2::ld32(pos + 4));
        static int told = 0;
        if (told++ < 8) std::fprintf(stderr, "[tracks] a car re-found on the lap near its own distance %.0f (moved %.0f units)\n", static_cast<double>(d), static_cast<double>(std::sqrt(dx * dx + dy * dy)));
    }
    return false;  // (the game's update, from the point found)
}

// SelectableTrackManager::BuildList(SelectableTrackManager*, int screen_hash, float width): before the game's, the track
// select screen gets thumbnail objects for 67, copies of 62's: TN_TRACK62 / TN_TRACK62R (FlailerBitmapChunk, 0x90 bytes)
// cloned into the reserve with their own names (bStringHash: x 33 + c from ~0), no render strip (pFlailerStrip 0, made
// when drawn; DirtyFlag set as CopyFlailerText does), linked into the screen's ObjectList after the original. The carousel
// then places 67's own picture (the same as 62's) in 67's slot. Done again whenever the screen came back without them.
// (2026-12-12: the table grew to 77 rows - 0x3154 bytes, past +0xC000 where the clones were: rows 75-77 were written over,
// a track "0" stood in the track select and the snow copy was not listed) the clones above the table's room
constexpr std::uint32_t kClones = native::modern_memory::kReserve + 0xF000u;  // 0x90 per thumbnail, below the names at +0xFF00
static_assert(kCopy + kCopyRoom <= kClones && static_cast<std::uint32_t>(kLastNew) * 0xA4u <= kCopyRoom && kClones + 2u * 0x90u * layouts_of_their_own() <= native::modern_memory::kTrackNames);
std::uint32_t hash_of(const std::string &text) {
    std::uint32_t h = 0xFFFFFFFFu;
    for (const char ch : text) h = h * 33u + static_cast<std::uint8_t>(ch);
    return h;
}
bool g_reentry_build = false;
bool build_list(ps2::Cpu &c) {
    if (g_reentry_build || !on()) return false;
    const ps2::Cpu saved = c;
    std::uint32_t screen = 0;
    {
        ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(saved.r[5].w[0]);
        ps2::call(c, game::FindFlailerScreen, 32);
        screen = c.r[2].w[0];
    }
    c = saved;
    if (screen) {
        const std::uint32_t list = screen + 0x20;
        const auto find_object = [&](std::uint32_t hash) {
            for (std::uint32_t o = ps2::ld32(list), guard = 0; o && o != list && guard < 4096; o = ps2::ld32(o), ++guard)
                if (ps2::ld32(o + 0x08) == hash) return o;
            return 0u;
        };
        int k = 0;
        for (const NewTrack &t : kNew)
            for (const char *suffix : {"", "R"}) {
            if (t.same_as) continue;  // (a time of day: no thumbnail of its own, its layout's shows)
            const std::string from = "TN_TRACK" + std::to_string(t.base) + suffix, to = "TN_TRACK" + std::to_string(t.number) + suffix;
            const char *names[1][2] = {{from.c_str(), to.c_str()}};
            const std::uint32_t clone = kClones + static_cast<std::uint32_t>(k++) * 0x90u;
            const std::uint32_t src = find_object(hash_of(names[0][0])), want = hash_of(names[0][1]);
            if (!src || find_object(want)) continue;
            for (std::uint32_t b = 0; b < 0x90; ++b) ps2::st8(clone + b, ps2::ld8(src + b));
            ps2::st32(clone + 0x08, want);
            for (std::uint32_t b = 0; b < 24; ++b) ps2::st8(clone + 0x10 + b, b < std::strlen(names[0][1]) ? static_cast<std::uint8_t>(names[0][1][b]) : 0);
            ps2::st32(clone + 0x2C, 0);  // pFlailerStrip: its own, made when drawn
            ps2::st8(clone + 0x2B, 8);   // DirtyFlag
            const std::uint32_t next = ps2::ld32(src);
            ps2::st32(clone + 0, next), ps2::st32(clone + 4, src);
            ps2::st32(next + 4, clone), ps2::st32(src + 0, clone);
            ps2::st16(screen + 0x1C, static_cast<std::uint16_t>(ps2::ld16(screen + 0x1C) + 1));  // NumObjects
            static int told = 0;
            if (told++ < 8) std::fprintf(stderr, "[tracks] thumbnail %s made from %s\n", names[0][1], names[0][0]);
        }
    }
    // (the lead 2026-12-12: "arranging them in track select?") the game's BuildList lists the tracks by number - all the
    // forward ones, then all the reversed - so the new tracks (67..) stood after every stock track of each block. Run here
    // (the game's own, inside), then its list put in order: each new track after the stock tracks of its base's location
    // (number / 10: 68 after Coastal Parklands' 11..13, 73 after the Mediterranean's, 67 after Palm City's), the blocks kept;
    // the carousel's places (SelectableTrack::ThumbnailX +0x14) dealt again in list order, ThumbnailWidth apart.
    // SelectableTrack (0x30): Next +0, Prev +4, Direction +0x0C, ThumbnailX +0x14, BaseTrackInfo +0x24 (TrackNumber +0x41);
    // the manager: the list's head node +0, ThumbnailWidth +0x0C. NFS_TRACK_ORDER=0: the game's order
    static const bool order = [] { const char *v = std::getenv("NFS_TRACK_ORDER"); return !(v && *v == '0'); }();
    if (!order) return false;
    const std::uint32_t manager = saved.r[4].w[0];
    const ps2::Reg128 ra = c.r[31];
    {
        const ps2::NoUnwind hold;
        g_reentry_build = true;
        ps2::call(c, game::SelectableTrackManager_BuildList, 32);
        g_reentry_build = false;
    }
    const ps2::Reg128 result = c.r[2];
    c = saved;
    c.r[2] = result, c.r[31] = ra;
    struct Entry {
        std::uint32_t node;
        int direction, location, fresh, number;
        std::size_t was;
    };
    std::vector<Entry> entries;
    for (std::uint32_t n = ps2::ld32(manager), guard = 0; n && n != manager && guard < 256; n = ps2::ld32(n), ++guard) {
        const std::uint32_t info = ps2::ld32(n + 0x24);
        const int number = info ? static_cast<std::int8_t>(ps2::ld8(info + 0x41)) : 0;
        const NewTrack *t = find(static_cast<std::uint32_t>(number));
        // (the lead, 2026-12-22: "We will remove the night track from the track select as well") Palm City Night (69) is Extras' Test Map 4
        // now: its entries left out of the list (NFS_TRACK_NIGHT_LISTED=1: listed as before)
        static const bool night_listed = std::getenv("NFS_TRACK_NIGHT_LISTED") != nullptr;
        if (number == 69 && !night_listed) continue;
        entries.push_back({n, static_cast<std::int32_t>(ps2::ld32(n + 0x0C)), (t ? t->base : number) / 10, t ? 1 : 0, number, entries.size()});
    }
    if (entries.size() < 2) return true;
    std::vector<Entry> sorted = entries;
    std::stable_sort(sorted.begin(), sorted.end(), [](const Entry &a, const Entry &b) {
        if (a.direction != b.direction) return a.was < b.was;  // (the blocks as the game laid them)
        if (a.location != b.location) return a.location < b.location;
        if (a.fresh != b.fresh) return a.fresh < b.fresh;
        return a.number < b.number;
    });
    const std::uint32_t width = ps2::ld32(manager + 0x0C);
    const float w = std::bit_cast<float>(width);
    std::uint32_t prev = manager;
    for (std::size_t k = 0; k < sorted.size(); ++k) {
        const std::uint32_t n = sorted[k].node;
        ps2::st32(prev + 0, n), ps2::st32(n + 4, prev);
        ps2::st32(n + 0x14, std::bit_cast<std::uint32_t>(w * static_cast<float>(k)));
        prev = n;
    }
    ps2::st32(prev + 0, manager), ps2::st32(manager + 4, prev);
    // (a track left out above that the game had chosen - CurrentSelectedTrack +8: a save's last track) the first listed in its place
    if (const std::uint32_t chosen = ps2::ld32(manager + 8); chosen && std::none_of(sorted.begin(), sorted.end(), [&](const Entry &e) { return e.node == chosen; }))
        ps2::st32(manager + 8, sorted[0].node);
    static int told = 0;
    if (told++ < 2) {
        std::string line;
        for (const Entry &e : sorted) line += " " + std::to_string(e.number) + (e.direction ? "R" : "");
        std::fprintf(stderr, "[tracks] track select order:%s\n", line.c_str());
    }
    return true;
}

}  // namespace

// ---- the new tracks' records ----
bool racing_new_track() { return on() && find(ps2::ld32(game::TheRaceParameters)) != nullptr; }

bool racing_snow_track() {
    const NewTrack *t = on() ? find(ps2::ld32(game::TheRaceParameters)) : nullptr;
    return t && t->snow;
}

// (the lead, 2026-12-25: "the same lock popup as the test maps to lock the track and tell the player to enable RT") the track select's
// chosen time of day is the night copy and ray tracing is not live: its Locked panel shown, the race not started (track_editor_menu.cpp)
bool night_locked() {
    if (!on() || !g_current || ps2::ld32(game::InGameFlag) || native::rt_traced_live()) return false;
    const std::uint32_t tod = ps2::ld32(g_current + 0x18u), row = tod ? ps2::ld32(tod + 8u) : 0;
    const std::uint32_t table = ps2::ld32(kTable);
    if (!row || row < table || row >= table + static_cast<std::uint32_t>(kLastNew) * kEntry) return false;
    const NewTrack *t = find(static_cast<std::uint32_t>(static_cast<std::int8_t>(ps2::ld8(row + 0x41u))));
    return t && t->night;
}

void front_end_gone() { g_current = 0; }

bool racing_night_track() {
    const NewTrack *t = on() && ps2::ld32(game::InGameFlag) ? find(ps2::ld32(game::TheRaceParameters)) : nullptr;
    return t && t->night;
}

// GetTranslatedString's answer for a new track's name text id (handling_menu.cpp asks), else 0: "<name>", reversed "<name> II"
// (as the game's logos for the reverse direction)
std::uint32_t text(std::uint32_t id) {
    if (!on() || id < kNameText || id >= kNameText + 2u * 100u) return 0;
    const NewTrack *t = find((id - kNameText) / 2u);
    if (id != kNameText + 199u && (!t || t->length <= 0)) return 0;
    std::string s = id == kNameText + 199u ? "Snow" : t->name;  // (kSnowText: the track select's snow choice)
    if (id != kNameText + 199u && ((id - kNameText) & 1u)) s += " II";
    const std::uint32_t at = native::modern_memory::kTrackNames;
    for (std::uint32_t i = 0; i < native::modern_memory::kTrackNamesSize; ++i) ps2::st8(at + i, i < s.size() ? static_cast<std::uint8_t>(s[i]) : 0);
    return at;
}

// (the lead 2026-12-11, Palm City Street: "reset to how the original game was") the tracks whose route walls the road
// builder (road_collision.inc) keeps whole: it only adds ground and railing walls where the file has none
bool keeps_route_walls(int track) { return layout_of(track) == 67; }

int layout_of(int track) {
    const NewTrack *t = find(static_cast<std::uint32_t>(track));
    return t && t->same_as ? t->same_as : track;
}

bool racing_stitched_track() {
    const NewTrack *t = on() ? find(ps2::ld32(game::TheRaceParameters)) : nullptr;
    return t && t->file;
}

int barrier_points(float (*out)[2], int room) {
    const NewTrack *t = on() ? find(ps2::ld32(game::TheRaceParameters)) : nullptr;
    int n = 0;
    for (int k = 0; t && k < t->num_barriers && n < room; ++k) out[n][0] = t->barriers[k].x, out[n][1] = t->barriers[k].y, ++n;
    return n;
}

}  // namespace native::new_tracks

NFS_NATIVE(game::LoaderTrackGeometry_hook, "LoaderTrackGeometry", native::new_tracks::loader_geometry);
NFS_NATIVE(game::OpenCDFile_hook, "OpenCDFile", native::new_tracks::open_cd_file);
NFS_NATIVE(game::LoadResourceFile_hook, "LoadResourceFile", native::new_tracks::load_resource);
NFS_NATIVE(game::ChangeFilenameForHotChunking_hook, "ChangeFilenameForHotChunking", native::new_tracks::hot_chunking);
NFS_NATIVE(game::SprintfAndHash_hook, "SprintfAndHash", native::new_tracks::sprintf_and_hash);
NFS_NATIVE(game::FigureOutTrackNameImageHash_hook, "FigureOutTrackNameImageHash", native::new_tracks::track_name_image);
NFS_NATIVE(game::SelectableTrackManager_BuildList_hook, "SelectableTrackManager::BuildList", native::new_tracks::build_list);
NFS_NATIVE(game::TODMenuManager_SetCurrentTrack_hook, "TODMenuManager::SetCurrentTrack", native::new_tracks::tod_menu);
NFS_NATIVE(game::SelectableTrack_PickTrackTextureForSlideshow_hook, "SelectableTrack::PickTrackTextureForSlideshow", native::new_tracks::slideshow_texture);
NFS_NATIVE(game::RaceParameters_GetLocationIndex_hook, "RaceParameters::GetLocationIndex", native::new_tracks::location_index);
NFS_NATIVE(game::TrackPathManager_UpdatePosition_hook, "TrackPathManager::UpdatePosition", native::new_tracks::update_position);
