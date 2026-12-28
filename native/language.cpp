// The game's languages on every disc, and every disc run the US way (H172, REGIONAL_PLAN.md "Built so far"; the lead, 2026-12-28: "there
// might be players who have that Euro version, and they would need to buy a US disc until now. This is to make the point of entry easier
// and also add support for more languages").
// - The video mode. InitDisplaySystem asks bFileExists("PAL.TAG") (a file only Europe's ZZDATA has) and calls SetVideoMode(0 = PAL) or
//   (1 = NTSC). PAL changes the game: PrepareRealTimestep's step is 0.02 s (another physics step than the US disc), the movies' rate, the
//   picture's factors, the save's name, and the Language screen is offered. Here SetVideoMode always gets 1: a European disc plays
//   exactly as the US one (one reference, LAN across regions, every rate of Modern). That it asked for 0 says "a European disc".
//   NFS_PAL=1 leaves the disc its own mode (to study it; nothing of ours is fitted to it).
// - The language. The US disc carries the six texts and five speech sets too, but the game offers its Language screen only in PAL mode.
//   LanguageManager::SetLanguage is the one switch (the start's LoadLanguageInfo: English; the Language screen). Its first call gets
//   the language kept in settings.ini (NFS_LANGUAGE), every later one is kept there. The choice: the Graphics page's Language row
//   (settings_menu.cpp; Options' own Languages line gave its place to Graphics; from the next start - SetLanguage waits for the disc,
//   which a call from a hook cannot), and on a European disc the game's own Language screen at the start until a language was chosen
//   once (as PAL showed it at every start).
// - Our own texts: tr(), language_texts.inc.
// Nothing here reaches the race: texts and speech only. With no NFS_LANGUAGE and the US disc nothing changes.

#include "language.hpp"

#include "game/game.hpp"
#include "settings_menu.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace native::language {

const char *const kKey = "NFS_LANGUAGE";

namespace {

const char *const kNames[kCount] = {"english", "french", "german", "italian", "spanish", "swedish"};
bool g_european = false;  // SetVideoMode(0) was asked
bool g_started = false;   // the start's SetLanguage has come
bool g_inside = false;    // the game's function called from its own hook

// the kept language: -1 none
int kept() {
    const std::string v = native::settings_menu::value(kKey);
    for (int i = 0; i < kCount; ++i)
        if (v == kNames[i]) return i;
    return -1;
}
bool keep_pal() {
    static const bool on = [] {
        const char *v = std::getenv("NFS_PAL");
        return v && *v == '1';
    }();
    return on;
}

// SetVideoMode(VIDEO_MODE mode)
bool set_video_mode(ps2::Cpu &c) {
    if (c.r[4].w[0] != 0u) return false;
    if (!g_european) std::fprintf(stderr, "[language] a European disc (it asks for PAL): %s\n", keep_pal() ? "left in PAL (NFS_PAL=1)" : "run the US way (NTSC)");
    g_european = true;
    if (!keep_pal()) c.r[4].sd[0] = 1;
    return false;
}

// LanguageManager::SetLanguage(this, e_Languages language)
bool set_language(ps2::Cpu &c) {
    if (g_inside) return false;
    const std::uint32_t asked = c.r[5].w[0];
    if (!g_started) {  // LoadLanguageInfo's English
        g_started = true;
        if (const int k = kept(); k > 0 && asked == 0u) {
            std::fprintf(stderr, "[language] %s (settings: %s)\n", kNames[k], kKey);
            c.r[5].sd[0] = k;
        }
        return false;
    }
    if (asked < static_cast<std::uint32_t>(kCount)) {
        std::fprintf(stderr, "[language] %s chosen\n", kNames[asked]);
        native::settings_menu::set_value(kKey, kNames[asked]);
    }
    return false;
}

// ShouldSeeLanguageSelectScreen(): the game's own answer as in PAL mode while a European disc's player has not chosen yet
bool should_see(ps2::Cpu &c) {
    if (g_inside || !g_european || keep_pal() || kept() >= 0) return false;
    const ps2::Cpu saved = c;
    const std::uint32_t mode = ps2::ld32(game::CurrentVideoMode);
    std::uint32_t v;
    {
        ps2::NoUnwind hold;
        g_inside = true;
        ps2::st32(game::CurrentVideoMode, 0u);
        ps2::call(c, game::ShouldSeeLanguageSelectScreen, 32);
        ps2::st32(game::CurrentVideoMode, mode);
        g_inside = false;
        v = c.r[2].w[0];
    }
    c = saved;
    c.r[2].sd[0] = static_cast<std::int32_t>(v);
    return true;
}

struct Line {
    const char *in[kCount];
};
const Line kLines[] = {
#include "language_texts.inc"
};

}  // namespace

const char *name(int language) { return language >= 0 && language < kCount ? kNames[language] : kNames[0]; }
bool european_disc() { return g_european; }

int current() {
    if (!game::TheLanguageManager) return 0;
    const std::uint32_t v = ps2::ld32(game::TheLanguageManager);
    return v < static_cast<std::uint32_t>(kCount) ? static_cast<int>(v) : 0;
}

const char *tr(const char *english) {
    const int language = current();
    if (language == 0 || !english) return english;
    for (const Line &l : kLines)
        if (std::strcmp(l.in[0], english) == 0) return l.in[language] ? l.in[language] : english;
    return english;
}

}  // namespace native::language

NFS_NATIVE(game::SetVideoMode_hook, "SetVideoMode", native::language::set_video_mode);
NFS_NATIVE(game::LanguageManager_SetLanguage_hook, "LanguageManager::SetLanguage", native::language::set_language);
NFS_NATIVE(game::ShouldSeeLanguageSelectScreen_hook, "ShouldSeeLanguageSelectScreen", native::language::should_see);
