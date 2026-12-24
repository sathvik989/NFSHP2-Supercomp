// NFS_MENU_DUMP=<dir> (the workbench's Menus page, FRONTEND.md section 3; the lead 2026-11-24: "make it just like the game"):
// the menu screens as the game shows them. The disc's screen holds every object it may ever use, all visible; each screen's
// callback then hides, moves and fills them. This reads the loaded objects back: every 15 frames, the screens the flailer
// renderer draws (TheFlailerRenderManager.pVisibleFlailerScreens[8], +0xE8: FlailerScreenChunk pointers) and each one's
// object list (+0x20, in the file's order: LoaderFlailerChunk appends), and writes a screen to <dir>/<build>/<hash>.json
// when its objects change, and <dir>/<build>/shown.json (the drawn screens, in the renderer's order) when that changes.
// Reads only: no game state is written, nothing is called.

#include "menu_dump.hpp"

#include "game/game.hpp"

#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>

namespace native::menu_dump {

namespace {

constexpr std::uint32_t kVisibleScreens = 0xE8u;  // FlailerRenderManager::pVisibleFlailerScreens[8]
constexpr int kMaxScreens = 8;
// FlailerScreenChunk: NameHash +0x08, Visible +0x1E (0 shown), ObjectList +0x20 (bList: Next +0, Prev +4)
constexpr std::uint32_t kScreenHash = 0x08u, kScreenVisible = 0x1Eu, kObjectList = 0x20u;
// FlailerObjectChunk: NameHash +0x08, Name[24] +0x10, ObjectType +0x28 (1 text, 2 bitmap), Visible +0x29, Z +0x2A,
// TopLeftX / Y +0x30 / +0x34, ScaleX / Y +0x38 / +0x3C, RotationAngle +0x40; text: GouradColor +0x5C, LanguageID +0x60,
// String +0x64 (MaxChars +0x54); bitmap: TextureHash +0x50, GouradColors[4] +0x58, UV[4] +0x70
constexpr int kMaxObjects = 400;

const std::string &dir() {
    static const std::string d = [] {
        const char *e = std::getenv("NFS_MENU_DUMP");
        if (!e || !*e) return std::string();
        std::string p = std::string(e) + (game::kRelease ? "/release" : "/beta");
        std::error_code ec;
        std::filesystem::create_directories(p, ec);
        std::fprintf(stderr, "[menu_dump] writing the shown menu screens to %s\n", p.c_str());
        return p;
    }();
    return d;
}

float ldf(std::uint32_t a) { return std::bit_cast<float>(ps2::ld32(a)); }

std::string esc(const std::string &s) {
    std::string o;
    for (unsigned char ch : s) {
        if (ch == '"' || ch == '\\') {
            o += '\\';
            o += static_cast<char>(ch);
        } else if (ch < 0x20 || ch >= 0x7F) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", ch);
            o += b;
        } else
            o += static_cast<char>(ch);
    }
    return o;
}

std::string guest_string(std::uint32_t a, std::uint32_t max) {
    std::string s;
    for (std::uint32_t i = 0; i < max; ++i) {
        const char ch = static_cast<char>(ps2::ld8(a + i));
        if (!ch) break;
        s += ch;
    }
    return s;
}

// one screen's objects as JSON (positions and the rest: what the page draws)
std::string screen_json(std::uint32_t screen) {
    std::string out;
    char b[512];
    std::snprintf(b, sizeof b, "{\"hash\": \"%08X\", \"screen_visible\": %u, \"objects\": [", ps2::ld32(screen + kScreenHash),
                  static_cast<unsigned>(ps2::ld16(screen + kScreenVisible)) == 0u ? 1u : 0u);
    out += b;
    const std::uint32_t head = screen + kObjectList;
    std::uint32_t node = ps2::ld32(head);
    for (int i = 0; node && node != head && i < kMaxObjects; ++i, node = ps2::ld32(node)) {
        const unsigned type = ps2::ld8(node + 0x28u);
        std::snprintf(b, sizeof b,
                      "%s\n {\"index\": %d, \"off\": %u, \"name\": \"%s\", \"name_hash\": \"%08X\", \"kind\": \"%s\", \"visible\": %u, \"z\": %d, "
                      "\"x\": %.3f, \"y\": %.3f, \"sx\": %.4f, \"sy\": %.4f, \"rot\": %d",
                      i ? "," : "", i, node - screen, esc(guest_string(node + 0x10u, 24)).c_str(), ps2::ld32(node + 0x08u), type == 1 ? "text" : "bitmap",
                      ps2::ld8(node + 0x29u), static_cast<int>(static_cast<std::int8_t>(ps2::ld8(node + 0x2Au))), ldf(node + 0x30u), ldf(node + 0x34u),
                      ldf(node + 0x38u), ldf(node + 0x3Cu), static_cast<int>(ps2::ld32(node + 0x40u)));
        out += b;
        if (type == 1) {
            const std::uint32_t maxc = ps2::ld32(node + 0x54u);
            std::snprintf(b, sizeof b, ", \"colour\": \"%08X\", \"lang\": %u, \"text\": \"", ps2::ld32(node + 0x5Cu), ps2::ld32(node + 0x60u));
            out += b;
            out += esc(guest_string(node + 0x64u, maxc > 0 && maxc < 256 ? maxc + 1u : 64u));
            out += "\"}";
        } else {
            std::snprintf(b, sizeof b,
                          ", \"texture\": \"%08X\", \"colours\": [\"%08X\", \"%08X\", \"%08X\", \"%08X\"], "
                          "\"uv\": [%.4f, %.4f, %.4f, %.4f, %.4f, %.4f, %.4f, %.4f]}",
                          ps2::ld32(node + 0x50u), ps2::ld32(node + 0x58u), ps2::ld32(node + 0x5Cu), ps2::ld32(node + 0x60u), ps2::ld32(node + 0x64u),
                          ldf(node + 0x70u), ldf(node + 0x74u), ldf(node + 0x78u), ldf(node + 0x7Cu), ldf(node + 0x80u), ldf(node + 0x84u),
                          ldf(node + 0x88u), ldf(node + 0x8Cu));
            out += b;
        }
    }
    out += "\n]}\n";
    return out;
}

void write(const std::string &path, const std::string &text) {
    if (FILE *f = std::fopen((path + ".tmp").c_str(), "wb")) {
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
        std::error_code ec;
        std::filesystem::rename(path + ".tmp", path, ec);
    }
}

}  // namespace

void frame() {
    if (dir().empty() || ps2::frame_count() % 15u != 0u) return;
    static std::map<std::uint32_t, std::string> last;
    static std::string last_shown;
    std::string shown = "{\"frame\": " + std::to_string(ps2::frame_count()) + ", \"screens\": [";
    std::string shown_key;
    int n = 0;
    for (int i = 0; i < kMaxScreens; ++i) {
        const std::uint32_t screen = ps2::ld32(game::TheFlailerRenderManager + kVisibleScreens + 4u * static_cast<std::uint32_t>(i));
        if (!screen) continue;
        const std::uint32_t hash = ps2::ld32(screen + kScreenHash);
        char h[16];
        std::snprintf(h, sizeof h, "%08X", hash);
        shown += (n++ ? ", \"" : "\"") + std::string(h) + "\"";
        shown_key += h;
        std::string js = screen_json(screen);
        if (last[hash] != js) {
            last[hash] = js;
            write(dir() + "/" + h + ".json", js);
        }
    }
    shown += "]}\n";
    if (shown_key != last_shown) {
        last_shown = shown_key;
        write(dir() + "/shown.json", shown);
        std::fprintf(stderr, "[menu_dump] frame %llu: shown %s", static_cast<unsigned long long>(ps2::frame_count()), shown.c_str());
    }
}

}  // namespace native::menu_dump
