// The speaker layouts in the game's own Audio Mode row (the lead, 2026-12-18: "just wire it in into the audio settings
// already there in settings"; NATIVE_AUDIO/core.md section 9). Original and Modern alike: output only.
//
// The game's: the Audio Options screen (AudioOptionsScreen, the front end's Options -> Audio) and the pause menu's
// (PauseAudioOpts) each have the Audio Mode row (item 0x52E039FA, its text object 0x2932DFCA). Left / right run their
// ChangeAudioMode(msg): msg 6 left, 7 right; the mode sound::GetAudioMode() (SoundAudioMode, rel 0x00330F24) steps by one
// round 0 Mono, 1 Stereo, 2 the game's matrix surround, sound::SetAudioMode sets it (bSnd_SetMono / SetStereo / SetPrologic),
// RedrawAudioMode(mode) writes the row's text (language ids 0x1ADB9 / 0x1ADB8 / 0x1ADBB); the front end's also keeps the
// mode in its data (Data.mAudioMode, saved in Fred). The screens' constructors draw it with RedrawAudioMode(GetAudioMode()).
//
// Ours (the lead's list, 2026-12-19): the row goes on after the game's own three, which keep EA's words, with 3.1, 3.1.2, 3.1.4,
// 5.1 .. 5.1.4, 7.1 .. 7.1.4, 9.1 .. 9.1.4. (The menus' font has a full stop, 1 pixel wide at 512 x 444: look at it enlarged.)
// The game's mode stays its own 0..2 - the nearest of its modes:
// Stereo for the layouts - and is set by the game's own ChangeAudioMode (asked to step the way that reaches it), so
// sound::SetAudioMode, Fred and the save see only the game's values; between two layouts the game's mode does not change
// and only the text is drawn. The layout is ours (g_layout): the surround output switches at once (audio/surround.cpp
// set_layout: the mixer's render, the device reopened with 6 / 8 / 14 channels by the host the next frame). The text: our
// language ids, answered by GetTranslatedString (handling_menu.cpp), in the case of the game's own "Stereo".
// Remembered in <memory card>.audio beside the card (NFS_AUDIO_LAYOUT=<layout>), read at the first frame; NFS_AUDIO_LAYOUT
// in the environment wins over it. When the game's own mode leaves Stereo by itself (a save loaded with Mono / its matrix
// mode) the output goes back to stereo; the file keeps the layout.
// Music Surround (the Audio Mode row's advanced options, advanced_options.cpp; the lead 2026-12-19): with a layout, the songs (the
// jukebox's stream voices) go through the "surround from stereo" decoder into the surrounds (on, the default) or stay plain front
// left / right (off); in stereo it does nothing. Kept in the same file (NFS_MUSIC_SURROUND=1 / 0; the environment wins), live.

#include "surround.hpp"

#include "advanced_options.hpp"

#include "game/game.hpp"
#include "modern_memory.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include "ps2/os.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <string>

namespace native::audio {

namespace {

constexpr std::uint32_t kModeText = 0x2932DFCAu;           // the Audio Mode row's text object
constexpr std::uint32_t kOurText = 0x7F0A0000u;            // + row (3 ..): our language ids (0x7F0D.. new cars, 0x7F0E.. events, 0x7F0F.. players)
constexpr std::uint32_t kTexts = native::modern_memory::kAudioTexts;  // 0x10 a row: the words (in no memory the game sees in Original)
// g_layout's: NFS_AUDIO_LAYOUT's values (audio_layout.rs ALL) and the row's words
const char *const kLayouts[] = {"stereo", "3.1", "3.1.2", "3.1.4", "5.1", "5.1.2", "5.1.4", "7.1", "7.1.2", "7.1.4", "9.1", "9.1.2", "9.1.4"};
constexpr int kLayoutCount = static_cast<int>(std::size(kLayouts));
constexpr int kRows = 2 + kLayoutCount;  // Mono, Stereo, the game's matrix mode, then our layouts (row 2 + g_layout)
static_assert(kRows * 0x10 <= native::modern_memory::kAudioTextsSize);

int g_layout = 0;  // 0 stereo (the game's own modes), 1.. kLayouts
int g_remembered = 0;  // the layout the file keeps (g_layout goes to 0 when the game's own mode leaves stereo; this does not)
bool g_music = true;   // Music Surround
bool g_reentry = false;

int game_mode() { return static_cast<std::int32_t>(ps2::ld32(game::SoundAudioMode)); }
int row() {
    const int m = game_mode();
    return m == 1 && g_layout ? 2 + g_layout : m;
}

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

std::string side_file() { return ps2::g_options.memcard_path.empty() ? "" : ps2::g_options.memcard_path + ".audio"; }

bool env_layout() {
    const char *v = std::getenv("NFS_AUDIO_LAYOUT");
    return v && *v;
}

int layout_index(const std::string &name) {
    for (int i = 0; i < kLayoutCount; ++i)
        if (name == kLayouts[i]) return i;
    if (name == "9.1w") return layout_index("9.1");  // (its name until 2026-12-19)
    return -1;
}

void keep() {
    const std::string path = side_file();
    if (path.empty()) return;
    const std::string part = path + ".part";
    std::FILE *f = std::fopen(part.c_str(), "w");
    if (!f) return;
    std::fprintf(f, "# the speaker layout chosen in the game's Audio Mode row and its Music Surround (the environment wins)\nNFS_AUDIO_LAYOUT=%s\nNFS_MUSIC_SURROUND=%d\n",
                 kLayouts[g_remembered], g_music ? 1 : 0);
    const bool ok = std::fclose(f) == 0 && ps2::os::replace_file(part, path);
    std::fprintf(stderr, "[audio menu] %s: %s, music surround %s %s\n", path.c_str(), kLayouts[g_remembered], g_music ? "on" : "off", ok ? "kept" : "NOT written");
}

void choose(int layout, bool remember) {
    g_layout = g_remembered = layout;
    set_layout(kLayouts[layout]);
    if (remember) keep();
}

// bool AudioOptionsScreen::ChangeAudioMode(int msg) / PauseAudioOpts::ChangeAudioMode(int msg)
bool change_audio_mode(ps2::Cpu &c, std::uint32_t original, std::uint32_t redraw) {
    if (g_reentry) return false;
    const std::uint32_t self = c.r[4].w[0], msg = c.r[5].w[0];
    const int next = (row() + (msg == 6 ? kRows - 1 : 1)) % kRows;
    const int now = game_mode(), mode = next <= 2 ? next : 1;
    g_layout = next >= 3 ? next - 2 : 0;  // (before the text is drawn)
    if (mode != now) {  // the game's own step, the way that reaches its mode: its SetAudioMode, its text, its data
        g_reentry = true;
        call(c, original, {self, (now + 1) % 3 == mode ? 7u : 6u});
        g_reentry = false;
    } else {
        call(c, redraw, {self, static_cast<std::uint32_t>(mode)});
    }
    choose(g_layout, true);
    std::fprintf(stderr, "[audio menu] Audio Mode: %s (the game's mode %d)\n", next == 0 ? "Mono" : next == 1 ? "Stereo" : next == 2 ? "the game's matrix surround" : kLayouts[next - 2], game_mode());
    c.r[2].sd[0] = 1;
    return true;
}

// void AudioOptionsScreen::RedrawAudioMode(int mode) / PauseAudioOpts::RedrawAudioMode(int mode); hash: its ScreenHash's place
bool redraw_audio_mode(ps2::Cpu &c, std::uint32_t hash) {
    const std::uint32_t self = c.r[4].w[0];
    const int mode = static_cast<std::int32_t>(c.r[5].w[0]);
    const int shown = mode == 1 && g_layout ? 2 + g_layout : mode;
    if (shown < 3 || shown >= kRows) return false;  // the game's own three: its own words
    call(c, game::FlailerSetLanguageID, {ps2::ld32(self + hash), kModeText, kOurText + static_cast<std::uint32_t>(shown)});
    return true;
}

bool fe_change(ps2::Cpu &c) { return change_audio_mode(c, game::AudioOptionsScreen_ChangeAudioMode_hook, game::AudioOptionsScreen_RedrawAudioMode_hook); }
bool pause_change(ps2::Cpu &c) { return change_audio_mode(c, game::PauseAudioOpts_ChangeAudioMode_hook, game::PauseAudioOpts_RedrawAudioMode_hook); }
bool fe_redraw(ps2::Cpu &c) { return redraw_audio_mode(c, 0x00u); }     // OptionsScreenBase::ScreenHash +0x00
bool pause_redraw(ps2::Cpu &c) { return redraw_audio_mode(c, 0x60u); }  // PauseScreenBase::ScreenHash +0x60
// AudioOptionsScreen::HandleEvent(this, msg, data): Square on the Audio Mode row opens its advanced options; the rest the game's
bool fe_event(ps2::Cpu &c) { return native::advanced::parent_event(c, 0xE116761Cu); }  // (the Audio screen's hash)

}  // namespace

void menu_frame() {
    static bool started = false;
    static int last_mode = -1;
    if (!started) {
        started = true;
        const char *music = std::getenv("NFS_MUSIC_SURROUND");
        if (music && *music) g_music = *music != '0';
        if (env_layout()) {  // NFS_AUDIO_LAYOUT wins (surround.cpp has set it up already)
            g_layout = g_remembered = std::max(0, layout_index(std::getenv("NFS_AUDIO_LAYOUT")));
        } else if (const std::string path = side_file(); !path.empty()) {
            if (std::FILE *f = std::fopen(path.c_str(), "r")) {
                char line[256];
                while (std::fgets(line, sizeof line, f)) {
                    line[std::strcspn(line, "\r\n")] = 0;
                    if (std::strncmp(line, "NFS_MUSIC_SURROUND=", 19) == 0 && !(music && *music)) g_music = line[19] != '0';
                    if (std::strncmp(line, "NFS_AUDIO_LAYOUT=", 17) == 0)
                        if (const int i = layout_index(line + 17); i > 0) {
                            std::fprintf(stderr, "[audio menu] %s: the speaker layout %s\n", path.c_str(), kLayouts[i]);
                            choose(i, false);
                        }
                }
                std::fclose(f);
            }
        }
        set_music_spread(g_music);
        if (!g_music) std::fprintf(stderr, "[audio menu] music surround off: the songs stay front left / right\n");
    }
    const int mode = game_mode();
    if (mode != last_mode && last_mode >= 0 && mode != 1 && g_layout) {  // the game's mode left Stereo by itself
        std::fprintf(stderr, "[audio menu] the game's own audio mode is now %d: stereo out (the remembered layout stays)\n", mode);
        g_layout = 0;
        set_layout("stereo");
    }
    last_mode = mode;
}

bool music_surround() { return g_music; }
void set_music_surround(bool on) {
    g_music = on;
    set_music_spread(on);
    keep();
}
int surround_layout() { return g_layout; }

// GetTranslatedString's answer for our language ids (handling_menu.cpp), else 0
std::uint32_t menu_text(ps2::Cpu &, std::uint32_t id) {
    if (id < kOurText + 3 || id >= kOurText + kRows) return 0;
    const int r = static_cast<int>(id - kOurText);
    const std::uint32_t at = kTexts + static_cast<std::uint32_t>(r) * 0x10u;
    if (ps2::ld8(at) == 0) {  // made once
        const char *s = kLayouts[r - 2];
        for (std::uint32_t i = 0; i == 0 || s[i - 1]; ++i) ps2::st8(at + i, static_cast<std::uint8_t>(s[i]));
    }
    return at;
}

}  // namespace native::audio

NFS_NATIVE(game::AudioOptionsScreen_ChangeAudioMode_hook, "AudioOptionsScreen::ChangeAudioMode", native::audio::fe_change);
NFS_NATIVE(game::AudioOptionsScreen_RedrawAudioMode_hook, "AudioOptionsScreen::RedrawAudioMode", native::audio::fe_redraw);
NFS_NATIVE(game::AudioOptionsScreen_HandleEvent_hook, "AudioOptionsScreen::HandleEvent", native::audio::fe_event);
NFS_NATIVE(game::PauseAudioOpts_ChangeAudioMode_hook, "PauseAudioOpts::ChangeAudioMode", native::audio::pause_change);
NFS_NATIVE(game::PauseAudioOpts_RedrawAudioMode_hook, "PauseAudioOpts::RedrawAudioMode", native::audio::pause_redraw);
