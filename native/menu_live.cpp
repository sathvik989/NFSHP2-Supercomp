// NFS_MENU_LIVE=<dir> (Modern only; the workbench's Menus page runs the game, the lead 2026-11-24: "run part of the game
// there instead? an editable version"): the running game as the page's menu editor.
//   - the picture: every 3rd frame the displayed frame to <dir>/screen.ppm (written beside, then renamed in: the page
//     never reads half a file);
//   - the pad: <dir>/pad.txt holds the buttons the page holds down (hex, set_pad_buttons' bits), read when it changes and
//     held every frame until it changes again (a headless run: no window pad to fight);
//   - no attract demo: BeginDemoModeTimeout (the idle seconds before it) set to 1e9 while the page runs the game;
//   - the lead's edits: NFS_MENU_EDITS=<file> (the workbench writes menu_edits/<build>.txt: "<screen hash> <object offset>
//     <field> <value>" lines; the offset is the object's from its FlailerScreenChunk, the same in the file and in memory
//     since LoaderFlailerChunk links the chunks in place), applied every 20 frames to the loaded screens
//     (FlailerProjectList -> each project's screens -> the screen by hash). A text edit clears the LanguageID (the game
//     then draws the String: FlailerTextChunk::GetScaledWidth / the text renderer: LanguageID != 0 ? translated : String)
//     and writes the String within its MaxChars; positions / scales / Visible are written as they are. DirtyFlag tells
//     the renderer to rebuild the object (FLAILER_DIRTY_FLAG_SCALE 3 / TOP_LEFT 4 / STRING 5, UNKNOWN 1 for several).
// An edit removed (a reset in the page) puts the game's own value back (kept at the first edit).
// The edits also apply with NFS_MENU_EDITS alone (no page): the menus as the lead left them. Original: nothing.

#include "lan_menu.hpp"
#include "exact_parse.hpp"
#include "menu_live.hpp"

#include "game/game.hpp"
#include "modern_mode.hpp"

#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace native::menu_live {

namespace { std::uint16_t g_held = 0; }  // the buttons pad.txt holds down
std::uint16_t held() { return g_held; }

namespace {

namespace fs = std::filesystem;

struct Edit {
    std::uint32_t screen, offset;
    std::string field, value;
};

const std::string &env(const char *name) {
    // (each switch read once: a static per name)
    static std::string live, edits;
    static bool read = false;
    if (!read) {
        read = true;
        if (const char *e = std::getenv("NFS_MENU_LIVE")) live = e;
        if (const char *e = std::getenv("NFS_MENU_EDITS")) edits = e;
        if (!live.empty()) {
            std::error_code ec;
            fs::create_directories(live, ec);
            std::fprintf(stderr, "[menu_live] the page's game: picture and pad in %s\n", live.c_str());
        }
    }
    return std::strcmp(name, "live") == 0 ? live : edits;
}

fs::file_time_type mtime(const std::string &path) {
    std::error_code ec;
    const auto t = fs::last_write_time(path, ec);
    return ec ? fs::file_time_type{} : t;
}

void write_picture(const std::string &dir) {
    std::vector<std::uint32_t> rgba;
    std::uint32_t w = 0, h = 0;
    if (!ps2::display_frame(rgba, w, h) || !w || !h) return;
    const std::string path = dir + "/screen.ppm";
    std::FILE *f = std::fopen((path + ".tmp").c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    std::vector<std::uint8_t> row(static_cast<std::size_t>(w) * 3u);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint32_t p = rgba[static_cast<std::size_t>(y) * w + x];
            row[x * 3u] = static_cast<std::uint8_t>(p);
            row[x * 3u + 1u] = static_cast<std::uint8_t>(p >> 8);
            row[x * 3u + 2u] = static_cast<std::uint8_t>(p >> 16);
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
    std::error_code ec;
    fs::rename(path + ".tmp", path, ec);
}

void pad(const std::string &dir) {
    static fs::file_time_type seen{};
    std::uint16_t &held = g_held;
    const std::string path = dir + "/pad.txt";
    const auto t = mtime(path);
    if (t != seen) {
        seen = t;
        if (std::FILE *f = std::fopen(path.c_str(), "r")) {
            unsigned v = 0;
            if (std::fscanf(f, "%x", &v) == 1) held = static_cast<std::uint16_t>(v);
            std::fclose(f);
        }
    }
    ps2::set_pad_buttons(static_cast<std::uint16_t>(held & native::lan_menu::game_sees()), 0);  // (LAN play's panel keeps them from the game, as in a window)
    // pads 2 .. 4: <dir>/pad2.txt .. pad4.txt, the same way (tests of two to four players on one device; a file that never was: the pad left alone)
    static fs::file_time_type seen_more[3]{};
    static std::uint16_t held_more[3] = {};
    static bool used[3] = {};
    for (int k = 0; k < 3; ++k) {
        const std::string more = dir + "/pad" + std::to_string(k + 2) + ".txt";
        const auto tm = mtime(more);
        if (tm != seen_more[k]) {
            seen_more[k] = tm;
            if (std::FILE *f = std::fopen(more.c_str(), "r")) {
                unsigned v = 0;
                if (std::fscanf(f, "%x", &v) == 1) held_more[k] = static_cast<std::uint16_t>(v), used[k] = true;
                std::fclose(f);
            }
        }
        if (used[k]) ps2::set_pad_buttons(held_more[k], k + 1);
    }
}

std::vector<Edit> &edits() {
    static std::vector<Edit> list;
    static fs::file_time_type seen{};
    const std::string &path = env("edits");
    const auto t = mtime(path);
    if (t == seen) return list;
    seen = t;
    list.clear();
    if (std::FILE *f = std::fopen(path.c_str(), "r")) {
        char line[1024];
        while (std::fgets(line, sizeof line, f)) {
            unsigned screen = 0, offset = 0;
            char field[16] = {};
            int used = 0;
            if (line[0] == '#' || std::sscanf(line, "%x %x %15s %n", &screen, &offset, field, &used) < 3) continue;
            std::string value = line + used;
            while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) value.pop_back();
            list.push_back({screen, offset, field, value});
        }
        std::fclose(f);
    }
    std::fprintf(stderr, "[menu_live] %zu menu edits from %s\n", list.size(), path.c_str());
    return list;
}

// a loaded FlailerScreenChunk by hash (FlailerProjectList: bList of FlailerProjectChunk, each +0x0C its screen list)
std::uint32_t find_screen(std::uint32_t hash) {
    const std::uint32_t head = game::FlailerProjectList;
    std::uint32_t p = ps2::ld32(head);
    for (int k = 0; p && p != head && k < 16; ++k, p = ps2::ld32(p)) {
        const std::uint32_t list = p + 0x0Cu;
        std::uint32_t s = ps2::ld32(list);
        for (int j = 0; s && s != list && j < 256; ++j, s = ps2::ld32(s))
            if (ps2::ld32(s + 0x08u) == hash) return s;
    }
    return 0;
}

// each edited field's value as the game had it, kept at its first edit and put back when the edit goes (a reset in the
// page): key = screen hash, object offset, field; the bytes saved: a float / Visible, or a text's LanguageID + String
struct Saved {
    std::uint32_t screen, offset;
    std::string field;
    std::vector<std::uint8_t> bytes;
};
std::vector<Saved> &saved() {
    static std::vector<Saved> v;
    return v;
}

std::uint32_t field_at(const std::string &field) {
    return field == "x" ? 0x30u : field == "y" ? 0x34u : field == "sx" ? 0x38u : field == "sy" ? 0x3Cu : field == "visible" ? 0x29u : 0x60u;
}
std::uint32_t field_size(std::uint32_t o, const std::string &field) {
    if (field == "visible") return 1u;
    if (field != "text") return 4u;
    const std::uint32_t maxc = ps2::ld32(o + 0x54u);
    return 4u + (maxc > 0 && maxc <= 255 ? maxc + 1u : 1u);  // LanguageID + the String's room
}

void keep_original(std::uint32_t hash, std::uint32_t offset, std::uint32_t o, const std::string &field) {
    for (const Saved &k : saved())
        if (k.screen == hash && k.offset == offset && k.field == field) return;
    Saved k{hash, offset, field, {}};
    const std::uint32_t at = o + field_at(field), n = field_size(o, field);
    for (std::uint32_t i = 0; i < n; ++i) k.bytes.push_back(ps2::ld8(at + i));
    saved().push_back(std::move(k));
}

void restore_dropped(const std::vector<Edit> &list) {
    auto &v = saved();
    for (std::size_t i = 0; i < v.size();) {
        bool still = false;
        for (const Edit &e : list) still = still || (e.screen == v[i].screen && e.offset == v[i].offset && e.field == v[i].field);
        if (still) { ++i; continue; }
        if (const std::uint32_t screen = find_screen(v[i].screen)) {
            const std::uint32_t o = screen + v[i].offset, at = o + field_at(v[i].field);
            for (std::size_t b = 0; b < v[i].bytes.size(); ++b) ps2::st8(at + static_cast<std::uint32_t>(b), v[i].bytes[b]);
            ps2::st8(o + 0x2Bu, 1u);  // (rebuilt whole: FLAILER_DIRTY_FLAG_UNKNOWN)
        }
        v.erase(v.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

void apply_edits() {
    const std::vector<Edit> &list = edits();
    restore_dropped(list);
    std::uint32_t last_screen = 0, screen = 0;
    for (const Edit &e : list) {
        if (e.screen != last_screen) last_screen = e.screen, screen = find_screen(e.screen);
        if (!screen || e.offset < 0x28u || e.offset > 0x40000u) continue;
        const std::uint32_t o = screen + e.offset;
        const unsigned type = ps2::ld8(o + 0x28u);
        if (e.field == "text" && type != 1u) continue;
        keep_original(e.screen, e.offset, o, e.field);
        std::uint8_t dirty = 0;
        auto store_f = [&](std::uint32_t at, std::uint8_t flag) {
            const float v = native::exact::parse_float(e.value.c_str());
            if (std::bit_cast<float>(ps2::ld32(at)) == v) return;
            ps2::st32(at, std::bit_cast<std::uint32_t>(v));
            dirty = dirty ? 1u : flag;
        };
        if (e.field == "x") store_f(o + 0x30u, 4);
        else if (e.field == "y") store_f(o + 0x34u, 4);
        else if (e.field == "sx") store_f(o + 0x38u, 3);
        else if (e.field == "sy") store_f(o + 0x3Cu, 3);
        else if (e.field == "visible") ps2::st8(o + 0x29u, static_cast<std::uint8_t>(std::atoi(e.value.c_str()) ? 1 : 0));
        else if (e.field == "text") {
            const std::uint32_t maxc = ps2::ld32(o + 0x54u);
            if (maxc == 0 || maxc > 255) continue;
            const std::string v = e.value.substr(0, maxc);
            bool same = ps2::ld32(o + 0x60u) == 0u;
            for (std::size_t i = 0; same && i <= v.size(); ++i) same = ps2::ld8(o + 0x64u + static_cast<std::uint32_t>(i)) == static_cast<std::uint8_t>(i < v.size() ? v[i] : 0);
            if (same) continue;
            ps2::st32(o + 0x60u, 0u);  // LanguageID 0: the String is drawn
            for (std::size_t i = 0; i < v.size(); ++i) ps2::st8(o + 0x64u + static_cast<std::uint32_t>(i), static_cast<std::uint8_t>(v[i]));
            ps2::st8(o + 0x64u + static_cast<std::uint32_t>(v.size()), 0);
            dirty = dirty ? 1u : 5u;
        }
        if (dirty) ps2::st8(o + 0x2Bu, dirty);
    }
}

}  // namespace

void frame() {
    if (!native::modern_mode::on()) return;
    const std::string &live = env("live");
    const std::string &ed = env("edits");
    if (!live.empty()) {
        // no attract demo while the lead edits (it starts after the menus sit idle; headless the game runs ~85 frames a second)
        if (std::bit_cast<float>(ps2::ld32(game::BeginDemoModeTimeout)) < 1.0e6f) ps2::st32(game::BeginDemoModeTimeout, std::bit_cast<std::uint32_t>(1.0e9f));
        pad(live);
        if (ps2::frame_count() % 3u == 0u) write_picture(live);
    }
    if (!ed.empty() && ps2::frame_count() % 20u == 0u) apply_edits();
}

}  // namespace native::menu_live
