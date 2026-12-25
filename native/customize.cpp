// H83 step A (the lead, 2026-11-10): a Customize screen in the car select. Modern mode, the one-player car select.
//   L1 (the menu system's SCREEN_L1 to CarSelector::ScreenCallback, unused by the game) -> a popup like the game's
//   transmission / handling ones (FlailerScreenList::SummonPopup: message "Customize", one button "Select Rims") ->
//   the car carousel becomes a carousel of rim makers (the strip at the bottom: each maker's small picture; the car's
//   logo at the top: its big one; the car name text: its name) -> X: that maker's rims (the same, each rim's pictures)
//   -> X: the rim is chosen for the car shown (kept per car type in <memory card>.custom), back to the car select.
//   Back (triangle): rims -> makers -> the car select (the popup is not shown again; the screen is not left: data->Param
//   0, as the game's orbit mode does). Left / right move along the strip; up / down (the colours) do nothing meanwhile.
// How it is shown: after the game's CarSelector::UpdateThumbnails (new_cars.cpp's hook calls draw()) the cars'
// thumbnails are hidden and the spare objects THUMBNAIL_CLOAK_0.. (the game's own locked-car silhouettes: their textures
// put back when leaving) carry the items' small pictures, centred where the car under the cursor sits, sliding; the logo
// object (0xB270D4A5, CarSelector::SetLogo's) takes the item's big picture, the name text (0x39E91754) its name; the
// colour swatches are closed (new_cars.cpp's UpdateSwatches hook skips the game's while a list is up); leaving calls
// the game's SetLogo and SetupSwatches again.
// The list (step A: built in, the car select's own pictures): makers "Stock" (the car's own rim), "Porsche" (the 911
// Turbo's and Carrera GT's rims and their NFS Editions') and "BBS" (Gran Turismo 4's bbs_002w); a car's pictures are its
// car-select ones (the strip's maker badge, the top car logo). Step B draws the chosen rim on the car; step C: own
// PNG pictures. Original mode: nothing here runs (every entry checks modern_mode::on()).

#include "customize.hpp"
#include "paths.hpp"
#include "save_file.hpp"
#include "gt3_body.hpp"
#include "hud_label.hpp"
#include "hud_layout.hpp"

#include "game/game.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "new_cars.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace native::customize {

namespace {

// ScreenMessage values (the game's enum)
enum : std::uint32_t { kSelect = 1, kPadLeft = 6, kPadRight = 7, kPadUp = 8, kPadDown = 9, kL1 = 15, kBack = 17, kPopupDismiss = 21 };
constexpr std::uint32_t kRimsParam = 40, kCancelParam = 41;  // our popup's params (the car selector's own are 0..8)
constexpr std::uint32_t kSoundRight = 12, kSoundLeft = 13;   // FE_SOUND_SELECT_CAR_RIGHT / _LEFT
// flailer objects of the car select screen (CarSelector::SetLogo, UpdateThumbnails, UpdateSwatches)
constexpr std::uint32_t kLogoObject = 0xB270D4A5u, kNameObject = 0x39E91754u, kNfsLogoObject = 0x729A0C4Bu, kDivider = 0x2561A343u;
constexpr std::uint32_t kSwatchArrows[] = {0xEDF2E4EEu, 0x20D73D01u, 0x7FE46DB3u};  // the swatch column's arrows and frame
constexpr int kStrip = 39;          // px between two thumbnails (the game's 0x27)
// (H90) 8: the longest list (a maker's NFS cars + its own GT4 rims: Ferrari 6, the Zonda 3 + Pagani 0) fits; 8..15 went to the
// GT3 roster's cars (scripts/gt3_import.py batch)
constexpr int kMaxItems = 8;        // THUMBNAIL_CLOAK_0..7 (8..24 are the new cars' thumbnails: cars 69, 70, 71, 72 took 19, 18, 17, 16)
// guest memory for the popup and the strings (kNewCars + 0x70200: after new_cars.cpp's tables and stamp; H93: was 0x42A00
// before its room for 128 new cars)
constexpr std::uint32_t kScratch = native::modern_memory::kNewCars + 0x70200u;
static_assert(kScratch + 0x108u <= native::modern_memory::kNewCars + 0x71000u);  // (new_cars.cpp's stat strings from +0x71000)
constexpr std::uint32_t kPopup = kScratch, kMessage = kScratch + 0x50u, kRimsString = kScratch + 0x70u, kNameString = kScratch + 0x90u;
constexpr std::uint32_t kHelpItems = kScratch + 0x200u, kRimsHelpString = kScratch + 0x240u;  // (the Help panel's list and its Rims line)
static_assert(kRimsHelpString + 0x20u <= native::modern_memory::kNewCars + 0x71000u);
static_assert(kNameString + 0x60u <= native::modern_memory::kNewCars + native::modern_memory::kNewCarsSize);
static_assert(kScratch + 0x108u <= native::modern_memory::kNewCars + native::modern_memory::kNewCarsSize);  // (H92: the logo's place, draw())

// Pictures: "car:<CarTypeName>" = that car's car-select pictures, its maker badge in the strip (the texture its
// THUMBNAIL_<name> object carries) and its car logo at the top (CARLOGO_<name>); "car:" = the car shown; "tex:<name>" =
// a texture by name.
// The lead (after step A): one maker "Stock" with the car shown's own badge and logo; in it one rim per car of the same
// maker in the car select (its badge in the strip, its car logo at the top: "where the rims came from"; the car shown's
// own first: the stock rim), NFS Editions included; never another maker's ("manufacturer exclusive"); the new cars (64
// up, clones) are not sources. "BBS": Gran Turismo 4's rim (LOGO_NFS pictures until own ones).
struct Item {
    std::string name, id, small, big;  // id: what step B draws ("" the car's own rim, "nfs:<CarTypeName>", "gt4:<rim>")
    std::string file;                  // (H92) its picture on the strip's tile (a raw RGBA file, hud_layout::set_object_pictures); "" none
    std::string big_file;              // (H92) its picture in the car logo at the top (the object #B270D4A5); "" the big texture
    std::string name_logo;             // (H92) the car's own name logo at the top instead (a new car's Stock items: as new_cars.cpp draws it)
    std::uint32_t border = 0;          // (H92) its tile's class frame (0xFFRRGGBB; the carousel's), 0 none
};
// (H92, the lead: "the add-on cars show their DONOR car's logo") a new car's own maker badge on its Stock tiles: NFS's maker
// car's pictures for a maker NFS has, else the GT4 badge file (the carousel's, new_cars.cpp maker_badge)
// (the lead, H92 changes 10:10: "the car select's own logos must carry on into Select Rims") Stock's tile exactly as the car's
// carousel tile (new_cars::carousel_picture: the badge file and its class frame; an NFS maker's car's picture; NFS cars their
// own thumbnail, "car:"), its top logo the car's own (a new car's name logo, else its CARLOGO, "car:"), never the maker badge
void own_badge(std::int32_t type, Item &it, bool tile) {
    it.big = "car:", it.big_file.clear();
    it.name_logo = native::new_cars::name_logo(type);
    std::string file, object;
    std::uint32_t border = 0;
    if (!tile || !native::new_cars::carousel_picture(type, &file, &border, &object)) return;
    if (!object.empty()) it.small = "car:" + object.substr(std::strlen("THUMBNAIL_")), it.file.clear();
    else it.file = file, it.border = border;
}
// (H92) a wheel maker's own logo (GT4's wheel shop, projects/gtmode/US/WheelMakerRoot.gpb: exports/gt4/wheel_logos)
std::string maker_logo(const std::string &maker) {
    std::string key;
    for (char ch : maker)
        if (std::isalnum(static_cast<unsigned char>(ch))) key += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    const std::string f = native::paths::exports() + "gt4/wheel_logos/" + key + ".rgba";
    std::FILE *fp = std::fopen(f.c_str(), "rb");
    if (!fp) return std::string();
    std::fclose(fp);
    return f;
}
// (H92, the lead 2026-11-16: "add all known wheels", the aftermarket ones) GT4's aftermarket wheels by maker
// (scripts/gt4_wheels.py: native/roster/wheels.inc; the models and pictures in exports/gt4), the makers in GT4's wheel shop
// order after Stock; each rim and maker tile shows its GT4 picture (piece/wheel_mini), the stock rim the car's own
struct Wheel {
    const char *maker, *id, *name;
};
#if __has_include("roster/wheels.inc") && !defined(PS2_NO_DISC_TABLES)
const Wheel kWheels[] = {
#include "roster/wheels.inc"
};
#else  // (a tree without the game-derived tables, or PS2_NO_DISC_TABLES: no aftermarket wheels; make_makers' "no table" case)
constexpr std::span<const Wheel> kWheels{};
#endif
std::string picture_file(const std::string &name) {  // exports/gt4/wheel_mini/<name>.rgba ("" when it is not there)
    const std::string f = native::paths::exports() + "gt4/wheel_mini/" + name + ".rgba";
    std::FILE *fp = std::fopen(f.c_str(), "rb");
    if (!fp) return std::string();
    std::fclose(fp);
    return f;
}
std::vector<Item> make_makers() {
    std::vector<Item> m = {{"Stock", "", "car:", "car:", ""}};
    for (const Wheel &w : kWheels)
        if (m.back().name != w.maker) {
            const std::string logo = maker_logo(w.maker);  // (its logo top and bottom; else its first wheel's picture)
            m.push_back({w.maker, "", "tex:LOGO_NFS", "tex:LOGO_NFS", logo.empty() ? picture_file(w.id) : logo, logo.empty() ? picture_file(w.id) : ""});
            m.back().name_logo = logo;  // (the lead: as big as the cars' name logos: drawn the same way)
        }
    if (m.size() == 1) m.push_back({"BBS", "", "tex:LOGO_NFS", "tex:LOGO_NFS", ""});  // (no table: the BBS LM below)
    return m;
}
std::vector<Item> g_makers = make_makers();
// (the lead, 2026-11-10: the aftermarket rims in three sizes, the smallest first; the first fit, "gt4:bbs_002w", the
// largest; the lead after trying 0.82 / 0.91: small 0.91, medium 0.955 (0.82, about the NFS rims, dropped); the tyre keeps
// its size, its wall grows; the brakes scale with the rim)
// The size is not a list item (the lead, after trying them as items): a column of three dark swatches where the paint
// swatches stand, S / M / L in the game's font on them (hud_label.cpp), up / down to pick, the car showing it at once.
const Item kBbsRims[] = {  // (without the generated table)
    {"BBS LM", "gt4:bbs_002w", "tex:LOGO_NFS", "tex:LOGO_NFS", ""},
};
// (H92) a maker's rims from the table
std::vector<Item> maker_rims(const std::string &maker) {
    std::vector<Item> r;
    for (const Wheel &w : kWheels)
        if (maker == w.maker) {  // (its own picture on the tile; the top keeps the maker's logo)
            const std::string logo = maker_logo(maker);
            r.push_back({w.name, std::string("gt4:") + w.id, "tex:LOGO_NFS", "tex:LOGO_NFS", picture_file(w.id), logo.empty() ? picture_file(w.id) : ""});
            r.back().name_logo = logo;
        }
    if (r.empty()) r.assign(std::begin(kBbsRims), std::end(kBbsRims));
    return r;
}
constexpr int kSizes = 3;
const char *const kSizeSuffix[kSizes] = {"@0.91", "@0.955", ""};  // gt3_body.cpp's car_rim: "@<scale>", none the largest
const char *const kSizeLetter[kSizes] = {"S", "M", "L"};
std::vector<Item> g_rims;  // the rim list shown (made when it opens)

enum Mode { kCars, kMakerList, kRimList };
Mode g_mode = kCars;
std::uint32_t g_selector = 0;  // the CarSelector the list is up on
int g_maker = 0, g_index = 0;  // the maker chosen / the cursor in the list shown
float g_slide = 0;             // the strip's position, following g_index
std::int32_t g_list_type = -1; // the car type the list is for (its rim under the cursor is drawn on it)
int g_size = kSizes - 1;       // the size under the cursor (an aftermarket rim's)
std::string g_hover;           // the rim under the cursor with its size (what chosen_rim answers while the list is up)
std::map<std::uint32_t, std::array<std::uint32_t, 4>> g_swatch_colours;  // the swatches' own vertex colours (put back when leaving)
std::map<std::uint32_t, std::uint32_t> g_cloak_textures;  // spare objects' own textures (put back when leaving)

std::uint32_t hash(const char *s) {
    std::uint32_t h = 0xFFFFFFFFu;
    for (; *s; ++s) h = h * 33u + static_cast<std::uint8_t>(*s);
    return h;
}

void put_string(std::uint32_t at, const std::string &s, std::size_t room) {
    for (std::size_t i = 0; i < room; ++i) ps2::st8(at + static_cast<std::uint32_t>(i), i < s.size() && i + 1 < room && s[i] != '%' ? static_cast<std::uint8_t>(s[i]) : 0);
}

// a call of game code, the caller's registers kept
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

float ldf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }

// the rims chosen, per car type (<memory card>.custom: "rim <type> <id>" lines; "-" the stock rim)
std::map<int, std::string> g_chosen;
bool g_loaded = false;

void load_choices() {
    if (g_loaded) return;
    g_loaded = true;
    const auto b = native::save_file::saved("RIMS", ".custom");
    if (!b) return;
    std::istringstream f(std::string(b->begin(), b->end()));  // (an old .custom can be the Custom events' bytes instead: both wrote that file; no line of it reads)
    std::string word, id;
    int type = 0;
    while (f >> word >> type >> id)
        if (word == "rim") g_chosen[type] = id == "-" ? "" : id;
}

// (H161) kept when the game saves (save_file.hpp)
const bool g_rims_saved = native::save_file::feature("RIMS", []() -> std::optional<native::save_file::Bytes> {
    load_choices();
    std::string t;
    for (const auto &[type, id] : g_chosen) t += "rim " + std::to_string(type) + " " + (id.empty() ? "-" : id) + "\n";
    return native::save_file::Bytes(t.begin(), t.end());
}, [] { g_chosen.clear(), g_loaded = false; });

// aftermarket rims come in sizes (H92: every wheel of the table)
bool sized(const std::string &id) {
    if (id.rfind("gt4:bbs", 0) == 0) return true;
    for (const Wheel &w : kWheels)
        if (id.size() > 4 && id.compare(4, std::string::npos, w.id) == 0) return true;
    return false;
}
std::string with_size(const std::string &id) { return sized(id) ? id + kSizeSuffix[g_size] : id; }

int list_size() { return static_cast<int>(g_mode == kMakerList ? g_makers.size() : g_rims.size()); }
const Item &item(int i) { return g_mode == kMakerList ? g_makers[static_cast<std::size_t>(i)] : g_rims[static_cast<std::size_t>(i)]; }

std::string guest_string(std::uint32_t at, std::uint32_t room) {
    std::string n;
    for (std::uint32_t i = 0; at && i < room; ++i) {
        const char ch = static_cast<char>(ps2::ld8(at + i));
        if (!ch) break;
        n += ch;
    }
    return n;
}

// a car type's CarTypeName (CarTypeInfoArray entry +0, 32 chars)
std::string type_name(std::int32_t type) {
    const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
    return array && type >= 0 ? guest_string(array + static_cast<std::uint32_t>(type) * 0x560u, 32) : std::string();
}

// the car type name of the car shown
std::string shown_car_name(std::uint32_t self) {
    const std::uint32_t car = ps2::ld32(self);
    return car ? type_name(static_cast<std::int32_t>(ps2::ld32(car + 0xCu))) : std::string();
}

// a car type's full name (its CarLanguageInfo +0x558 -> FullName id -> the game's GetTranslatedString)
std::string full_name(ps2::Cpu &c, std::int32_t type) {
    const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
    const std::uint32_t lang = array ? ps2::ld32(array + static_cast<std::uint32_t>(type) * 0x560u + 0x558u) : 0;
    const std::uint32_t text = lang ? call(c, game::GetTranslatedString, {ps2::ld32(lang + game::CarLanguageInfo_FullName)}) : 0;
    const std::string n = guest_string(text, 64);
    return n.empty() ? type_name(type) : n;
}

// the texture a car-select thumbnail object carries (0: none)
std::uint32_t object_texture(ps2::Cpu &c, std::uint32_t self, std::uint32_t object) {
    const std::uint32_t chunk = call(c, game::FindFlailerObject_ByType, {ps2::ld32(self + 0x20u), object, 2u});
    return chunk ? ps2::ld32(chunk + 0x50u) : 0;  // FlailerBitmapChunk::TextureHash
}

// (the lead, 2026-11-10) a Gran Turismo car's own maker's other GT4 rims, in its Stock list after its own (gt3_body.cpp's
// default for it): the Pagani Zonda C12S (68) wears pgni0004w (Gran Turismo 3's C12S rim); GT4's other Zonda rims here,
// named by the GT4 car each comes from (H85: GT4's SpecDB, scripts/gt4_specdb.py: CAR_VARIATION -> VARIATION.ModelCode and
// CAR_NAME: pgni0001 = zonda_c12s_gmv_02 "Zonda C12S 7.3 '02", pgni0002 = zonda_race_00 "Zonda LM Race Car '01",
// pgni0003 = zonda_c12_00 "Zonda C12 '00", pgni0004 = zonda_c12s_00 "Zonda C12S '00")
struct OwnRims {
    std::int32_t type;
    const char *names[4], *ids[4];
};
const OwnRims kOwnRims[] = {
    {68, {"Pagani Zonda C12S 7.3", "Pagani Zonda LM Race Car", "Pagani Zonda C12", nullptr},
     {"gt4:pgni0001w", "gt4:pgni0002w", "gt4:pgni0003w", nullptr}},
};

// Stock's rims: the car-select cars of the car shown's maker (the same strip badge as it; an NFS Edition by its base
// car's badge: "<name>HP" -> "<name>"), the car shown's own first (its stock rim)
void make_stock_rims(ps2::Cpu &c, std::uint32_t self) {
    g_rims.clear();
    const std::uint32_t shown = ps2::ld32(self);
    if (!shown) return;
    const std::int32_t own = static_cast<std::int32_t>(ps2::ld32(shown + 0xCu));
    const std::uint32_t badge = object_texture(c, self, ps2::ld32(shown + 0x18u));  // its VisibleCar ThumbnailHash
    // (H92) the stock rim's picture: a GT car's own GT4 rim's, an NFS car's own rim face (its <name>_TIRE texture)
    const char *gt_rim = native::gt3_body::default_rim(own);
    const std::string own_file = gt_rim ? picture_file(*gt_rim ? gt_rim : "bbs_002w") : picture_file("nfs_" + type_name(own));
    g_rims.push_back({full_name(c, own), "", "car:", "car:", own_file});
    // (its own rim's picture on the tile, the car's own logo at the top; the lead, 2026-12-26: a stock rim GT4 has no picture for - bmw_0008,
    // bmw_0012, hond0086, lotu0007, pgni0001..4, tvr_0002 - shows the car's own badge on its tile, as its car-select tile)
    own_badge(own, g_rims.back(), own_file.empty());
    for (const OwnRims &o : kOwnRims)
        if (o.type == own)
            for (int k = 0; k < 4 && o.ids[k]; ++k) {
                const std::string f = picture_file(o.ids[k] + 4);
                g_rims.push_back({o.names[k], o.ids[k], "car:", "car:", f});
                own_badge(own, g_rims.back(), f.empty());
            }
    const auto key = [&](const std::string &n) {
        const std::string base = n.size() > 2 && n.compare(n.size() - 2, 2, "HP") == 0 ? n.substr(0, n.size() - 2) : n;
        std::uint32_t t = object_texture(c, self, hash(("THUMBNAIL_" + base).c_str()));
        return t ? t : object_texture(c, self, hash(("THUMBNAIL_" + n).c_str()));
    };
    const std::uint32_t head = self + 0xCu;
    std::uint32_t node = ps2::ld32(head);
    for (int k = 0; node && node != head && k < 256; node = ps2::ld32(node), ++k) {
        const std::int32_t type = static_cast<std::int32_t>(ps2::ld32(node + 0xCu));
        if (type == own || type >= 64) continue;
        const std::string n = type_name(type);
        if (n.empty() || !badge || key(n) != badge) continue;
        g_rims.push_back({full_name(c, type), "nfs:" + n, "car:", "car:", picture_file("nfs_" + n)});  // (the top keeps the car's)
        own_badge(own, g_rims.back(), false);
    }
}

// a picture's texture: big (the top logo) or small (the strip)
std::uint32_t picture_texture(ps2::Cpu &c, std::uint32_t self, const char *picture, bool big) {
    const std::string p = picture;
    if (p.rfind("tex:", 0) == 0) return hash(p.c_str() + 4);
    std::string car = p.substr(4);
    if (car.empty()) car = shown_car_name(self);
    if (big) return hash(("CARLOGO_" + car).c_str());
    const std::uint32_t chunk = call(c, game::FindFlailerObject_ByType, {ps2::ld32(self + 0x20u), hash(("THUMBNAIL_" + car).c_str()), 2u});
    return chunk ? ps2::ld32(chunk + 0x50u) : hash("LOGO_NFS");  // FlailerBitmapChunk::TextureHash
}

std::int32_t car_type_shown(std::uint32_t self) {
    const std::uint32_t car = ps2::ld32(self);  // VisibleCars.pCurrentVisibleCar: +0xC eCarType
    return car ? static_cast<std::int32_t>(ps2::ld32(car + 0xCu)) : -1;
}

// the top of the screen for the item under the cursor: its big picture in the logo object, its name
void show_item(ps2::Cpu &c, std::uint32_t self) {
    const std::uint32_t screen = ps2::ld32(self + 0x20u);
    call(c, game::FlailerChangeTexture, {screen, kLogoObject, picture_texture(c, self, item(g_index).big.c_str(), true)});
    call(c, game::FlailerSetVisibility, {screen, kLogoObject, 1u});
    call(c, game::FlailerSetVisibility, {screen, kNfsLogoObject, 0u});
    put_string(kNameString, item(g_index).name, 0x60);
    call(c, game::FlailerPrintf, {screen, kNameObject, kNameString});
    call(c, game::FlailerSetVisibility, {screen, kNameObject, 1u});
}

void enter(ps2::Cpu &c, std::uint32_t self, Mode mode) {
    load_choices();
    const std::int32_t type = car_type_shown(self);
    const std::string chosen = g_chosen.count(type) ? g_chosen[type] : std::string();
    if (mode == kMakerList) {
        g_makers = make_makers();
        own_badge(type, g_makers[0], true);  // (H92) Stock: the shown car's own maker
        // (H92) the maker of the rim chosen (an aftermarket one), else Stock
        g_maker = 0;
        for (const Wheel &w : kWheels)
            if (chosen.rfind(std::string("gt4:") + w.id, 0) == 0)
                for (std::size_t k = 1; k < g_makers.size(); ++k)
                    if (g_makers[k].name == w.maker) g_maker = static_cast<int>(k);
        if (!g_maker && chosen.rfind("gt4:bbs", 0) == 0 && g_makers.size() > 1) g_maker = 1;
        g_index = g_maker;
        if (g_mode == kCars) {  // from the car select: the swatches away
            call(c, game::CarSelector_CloseSwatches, {self});
            for (std::uint32_t o : kSwatchArrows) call(c, game::FlailerSetVisibility, {ps2::ld32(self + 0x20u), o, 0u});
        }
    } else {
        if (g_maker == 0) make_stock_rims(c, self);
        else g_rims = maker_rims(g_makers[static_cast<std::size_t>(g_maker)].name);
        g_index = 0, g_size = kSizes - 1;
        const std::string base = chosen.substr(0, chosen.find('@'));
        for (std::size_t k = 0; k < g_rims.size(); ++k)
            if (base == g_rims[k].id) g_index = static_cast<int>(k);
        for (int z = 0; z < kSizes; ++z)
            if (*kSizeSuffix[z] && chosen.size() > base.size() && chosen.substr(base.size()) == kSizeSuffix[z]) g_size = z;
    }
    g_mode = mode, g_selector = self, g_slide = static_cast<float>(g_index), g_list_type = type;
    show_item(c, self);
    std::fprintf(stderr, "[customize] %s (car type %d)\n", mode == kMakerList ? "rim makers" : g_makers[static_cast<std::size_t>(g_maker)].name.c_str(), type);
}

void put_swatches_back() {
    for (const auto &[object, colours] : g_swatch_colours) {
        for (std::uint32_t v = 0; v < 4; ++v) ps2::st32(object + 0x58u + 4u * v, colours[v]);
        ps2::st8(object + 0x2Bu, 7);  // DirtyFlag
    }
    g_swatch_colours.clear();
}

void leave(ps2::Cpu &c, std::uint32_t self) {
    const std::uint32_t screen = ps2::ld32(self + 0x20u);
    put_swatches_back();
    for (const auto &[object, texture] : g_cloak_textures) call(c, game::FlailerChangeTexture, {screen, object, texture});
    g_cloak_textures.clear();
    g_mode = kCars, g_selector = 0;
    call(c, game::CarSelector_SetLogo, {self});
    call(c, game::CarSelector_SetupSwatches, {self});
}

bool summon(ps2::Cpu &c, std::uint32_t self) {
    const std::uint32_t menu = ps2::ld32(game::CurrentMenuSystem);
    if (!menu) return false;
    put_string(kMessage, "Customize", 0x20);
    for (std::uint32_t i = 0; i < 0x48; i += 4) ps2::st32(kPopup + i, 0);
    const std::uint32_t screen = ps2::ld32(self + 0x20u);
    ps2::st32(kPopup + 0x00u, 1);                                 // nButtons
    ps2::st32(kPopup + 0x04u, 3);                                 // Flags (as the game's)
    ps2::st32(kPopup + 0x08u, ps2::ld32(menu + 0x19Cu));          // ParentScreen = CurrentMenuSystem->CurrentScreen
    ps2::st32(kPopup + 0x0Cu, screen == 0xB5074AB4u ? 0x41C2FDC3u : screen == 0x18DC8E52u ? 0x6344DA01u : 0x6344DA02u);  // the car selector's popup screen
    ps2::st32(kPopup + 0x10u, kMessage);                          // MessageString
    ps2::st32(kPopup + 0x14u, kRimsText);                         // Button1
    ps2::st32(kPopup + 0x20u, kRimsParam);                        // Button1Param
    ps2::st32(kPopup + 0x2Cu, kCancelParam);                      // CancelParam
    ps2::st32(kPopup + 0x30u, kCancelParam);                      // DismissParam
    ps2::st32(kPopup + 0x38u, ps2::ld32(self + 0x14u));           // JoyPort
    ps2::st32(self + 0x74u, call(c, game::FlailerScreenList_SummonPopup, {menu, kPopup}));  // CarSelector::PopupID
    std::fprintf(stderr, "[customize] L1: the Customize menu\n");
    return true;
}

}  // namespace

std::uint32_t text(std::uint32_t id) {
    if (!native::modern_mode::on()) return 0;
    if (id == kRimsHelpText) {
        put_string(kRimsHelpString, "\x8A Select Rims", 0x20);  // (0x8A: the game's L1 glyph in its button font, as "\x88 View car")
        return kRimsHelpString;
    }
    if (id != kRimsText) return 0;
    put_string(kRimsString, "Select Rims", 0x20);
    return kRimsString;
}

// (the lead 2026-12-24: "in the help menu of the car select, lets add an entry that tells us about the RIms") the Select Car screen's
// Help panel (its config's HelpMenuItems +0x34: language ids, 0-ended, up to 8): its own lines with ours before its last ("Back to ...")
void help() {
    if (!native::modern_mode::on()) return;
    const std::uint32_t menu = ps2::ld32(game::CurrentMenuSystem), node = menu ? ps2::ld32(menu + 0x19Cu) : 0u;
    const std::uint32_t config = node ? ps2::ld32(node + 0x10u) : 0u;  // (CurrentScreen +0x19C -> FlailerScreenNode::Config +0x10)
    if (!config || ps2::ld32(config + 0x14u) != 0xB5074AB4u) return;  // Select Car (one player)
    const std::uint32_t theirs = ps2::ld32(config + 0x34u);
    if (theirs == kHelpItems || !theirs) return;
    std::uint32_t items[8] = {}, n = 0;
    while (n < 7 && ps2::ld32(theirs + 4u * n)) items[n] = ps2::ld32(theirs + 4u * n), ++n;
    const std::uint32_t at = n ? n - 1 : 0;
    for (std::uint32_t k = n; k > at; --k) items[k] = items[k - 1];
    items[at] = kRimsHelpText;
    for (std::uint32_t k = 0; k < 8; ++k) ps2::st32(kHelpItems + 4u * k, k <= n ? items[k] : 0u);
    ps2::st32(config + 0x34u, kHelpItems);
    std::fprintf(stderr, "[customize] the car select's Help panel: %u lines + Select Rims\n", n);
}

bool active(std::uint32_t selector) { return g_mode != kCars && selector == g_selector && native::modern_mode::on(); }

const std::string *chosen_rim(std::int32_t car_type) {
    if (!native::modern_mode::on()) return nullptr;
    // the rim under the cursor in the rim list is the one drawn on the car shown (the lead, after step B1: shown on hover,
    // swapped at once as the paints are); Back to the makers or leaving puts the chosen one back
    if (g_mode == kRimList && car_type == g_list_type && g_index >= 0 && g_index < static_cast<int>(g_rims.size())) {
        g_hover = with_size(g_rims[static_cast<std::size_t>(g_index)].id);
        return &g_hover;
    }
    load_choices();
    const auto it = g_chosen.find(car_type);
    return it == g_chosen.end() ? nullptr : &it->second;
}

bool car_selector(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return false;
    const std::uint32_t self = c.r[4].w[0], msg = c.r[5].w[0], data = c.r[6].w[0];
    if (!self) return false;
    if (g_mode == kCars) {
        if (msg == kL1) {
            // the one-player car select, choosing (not orbiting), no popup up, the car unlocked
            const std::uint32_t car = ps2::ld32(self);
            if (ps2::ld32(self + 0x18u) || ps2::ld32(self + 0x70u) != 0 || static_cast<std::int32_t>(ps2::ld32(self + 0x74u)) != -1 ||
                ldf(self + 0x60u) != ldf(self + 0x58u) || !car || (!ps2::ld32(car + 0x10u) && !ps2::ld32(self + 0x4Cu)))
                return false;
            return summon(c, self);
        }
        if (msg == kPopupDismiss && data) {
            const std::uint32_t param = ps2::ld32(data + 8u);
            if (param != kRimsParam && param != kCancelParam) return false;
            ps2::st32(self + 0x74u, 0xFFFFFFFFu);  // PopupID: none
            if (param == kRimsParam) enter(c, self, kMakerList);
            return true;
        }
        return false;
    }
    if (self != g_selector) return false;
    switch (msg) {
    case kPadLeft:
    case kPadRight: {
        const int n = list_size();
        if (n > 1) {
            g_index = (g_index + (msg == kPadRight ? 1 : n - 1)) % n;
            call(c, game::MakeFrontendSound, {msg == kPadRight ? kSoundRight : kSoundLeft});
            show_item(c, self);
        }
        if (data) ps2::st32(data + 0xCu, 0);  // Noise: none (ours played)
        return true;
    }
    case kPadUp:
    case kPadDown:
        // an aftermarket rim's size: up the smaller (S at the top), down the larger
        if (g_mode == kRimList && sized(item(g_index).id)) {
            const int to = std::clamp(g_size + (msg == kPadDown ? 1 : -1), 0, kSizes - 1);
            if (to != g_size) {
                g_size = to;
                call(c, game::MakeFrontendSound, {msg == kPadDown ? kSoundRight : kSoundLeft});
                std::fprintf(stderr, "[customize] size %s\n", kSizeLetter[g_size]);
            }
            if (data) ps2::st32(data + 0xCu, 0);  // Noise: none (ours played)
        }
        if (data) ps2::st32(data + 8u, 1);
        return true;
    case kL1:
        return true;
    case kSelect:
        if (g_mode == kMakerList) {
            g_maker = g_index;
            enter(c, self, kRimList);
        } else {
            const Item rim = item(g_index);
            const std::int32_t type = car_type_shown(self);
            load_choices();
            g_chosen[type] = with_size(rim.id);
            std::fprintf(stderr, "[customize] car type %d: rim \"%s\" (%s)\n", type, rim.name.c_str(), rim.id.empty() ? "stock" : g_chosen[type].c_str());
            leave(c, self);
        }
        return true;
    case kBack:
        if (g_mode == kRimList) {
            put_swatches_back();
            g_index = g_maker;
            g_mode = kMakerList, g_slide = static_cast<float>(g_index);
            show_item(c, self);
        } else {
            leave(c, self);
        }
        if (data) ps2::st32(data + 8u, 0);  // Param 0: the screen stays (as the game's orbit mode)
        return true;
    default:
        return false;  // ticks, rendering: the game's
    }
}

// (the lead, 2026-11-10) an aftermarket rim's sizes: the paint swatches' column (CarSelector::UpdateSwatches' place: x
// 0x24B, top 0x7D on the one-player screen; its arrows above / below, its frame round the one picked) with three swatches
// (SWATCH_0..2: the white swatch, its vertex colours made dark) a little further apart than the paints' (so the letters
// do not stack: kSizeGap), S / M / L on them in the game's font
// (H96, the lead: the letters ON the swatches, no gaps) the paint swatches' own step; each size swatch shows its picture
// (scripts/size_swatches.py: exports/ui/size_<S|M|L>.rgba, the dark square with its letter) on its own quad through
// hud_layout::set_object_pictures (merged into the list's map: one map a frame), so it sits on the swatch at 16:9
constexpr int kSizeGap = 18;  // px from one swatch's top to the next (the paints': 18; 26 had room for letters beside them)
void draw_sizes(ps2::Cpu &c, std::uint32_t self, std::uint32_t screen, std::map<std::string, native::hud_layout::ObjectPicture> &pictures) {
    const bool show = g_mode == kRimList && g_index < list_size() && sized(item(g_index).id);
    const std::uint32_t frame = kSwatchArrows[2], up = kSwatchArrows[0], down = kSwatchArrows[1];
    std::uint32_t objects[kSizes];
    char name[16];
    for (int i = 0; i < kSizes; ++i) std::snprintf(name, sizeof name, "SWATCH_%d", i), objects[i] = hash(name);
    if (!show) {
        for (std::uint32_t o : objects) call(c, game::FlailerSetVisibility, {screen, o, 0u});
        for (std::uint32_t o : kSwatchArrows) call(c, game::FlailerSetVisibility, {screen, o, 0u});
        return;
    }
    const std::uint32_t sh = ps2::ld32(self + 0x20u);
    const int x = sh == 0x18DC8E53u || sh == 0x18DC8E52u ? 0x25E : 0x24B, y0 = sh == 0x18DC8E53u ? 0x141 : sh == 0x18DC8E52u ? 0x4D : 0x7D;
    std::vector<native::hud_label::Mark> marks;
    for (int i = 0; i < kSizes; ++i) {
        const std::uint32_t chunk = call(c, game::FindFlailerObject_ByType, {screen, objects[i], 2u});
        if (!chunk) continue;
        if (!g_swatch_colours.count(chunk)) {
            std::array<std::uint32_t, 4> own{};
            for (std::uint32_t v = 0; v < 4; ++v) own[v] = ps2::ld32(chunk + 0x58u + 4u * v);
            g_swatch_colours[chunk] = own;
        }
        call(c, game::FlailerChangeTexture, {screen, objects[i], hash("COLORSWATCH_WHITE")});
        bool changed = false;
        for (std::uint32_t v = 0; v < 4; ++v) {
            // (H96) its own colours: the picture carries the dark and the letter (darkened, the picture went dark too)
            const std::uint32_t dark = g_swatch_colours[chunk][v];
            changed = changed || ps2::ld32(chunk + 0x58u + 4u * v) != dark;
            ps2::st32(chunk + 0x58u + 4u * v, dark);
        }
        if (changed) ps2::st8(chunk + 0x2Bu, 7);  // DirtyFlag
        const int y = y0 + i * kSizeGap;
        call(c, game::FlailerSetVisibility, {screen, objects[i], 1u});
        call(c, game::FlailerSetTopLeftPosition, {screen, objects[i], static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)});
        const int w = static_cast<std::int32_t>(call(c, game::FlailerGetWidth, {screen, objects[i]}));
        const int h = static_cast<std::int32_t>(call(c, game::FlailerGetHeight, {screen, objects[i]}));
        if (i == g_size) {
            call(c, game::FlailerSetVisibility, {screen, frame, 1u});
            call(c, game::FlailerSetTopLeftPosition, {screen, frame, static_cast<std::uint32_t>(x - 4), static_cast<std::uint32_t>(y - 4)});
        }
        {
            char key[16];
            std::snprintf(key, sizeof key, "SWATCH_%d", i);
            pictures[key] = {native::paths::exports() + "ui/size_" + kSizeLetter[i] + ".rgba", 0u};
        }
        static int told = 0;
        if (told++ < 3) std::fprintf(stderr, "[customize] size swatch %d at %d, %d (%d x %d)\n", i, x, y, w, h);
    }
    for (int i = kSizes; i < 10; ++i) std::snprintf(name, sizeof name, "SWATCH_%d", i), call(c, game::FlailerSetVisibility, {screen, hash(name), 0u});
    call(c, game::FlailerSetVisibility, {screen, up, 1u});
    call(c, game::FlailerSetTopLeftPosition, {screen, up, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y0 - 0x16)});
    call(c, game::FlailerSetVisibility, {screen, down, 1u});
    call(c, game::FlailerSetTopLeftPosition, {screen, down, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y0 + (kSizes - 1) * kSizeGap + 18 + 2)});
    native::hud_label::set_marks(marks);  // (none now: the letters are the swatches' pictures)
}

void draw(ps2::Cpu &c, std::uint32_t self) {
    if (!active(self)) return;
    const std::uint32_t screen = ps2::ld32(self + 0x20u), car = ps2::ld32(self);
    // where the car under the cursor sits in the strip, as the game's UpdateThumbnails places it: x = the strip's slide
    // (ThumbnailHorizCubic.Val, +0x14C) + its CarIndex (+0x1C) x 39, y 0x192 on the one-player screen (step A's first try
    // read the car's own object's position back: the strip stood still, the lead)
    if (!car) return;
    const float x0 = std::floor(ldf(self + 0x14Cu)) + static_cast<float>(static_cast<std::int32_t>(ps2::ld32(car + 0x1Cu)) * kStrip), y0 = 402.0f;
    static int told = 0;
    if (told++ < 3) std::fprintf(stderr, "[customize] the list's strip at x %.0f, y %.0f (%d items)\n", x0, y0, list_size());
    // the cars' thumbnails and the game's spare objects away
    const std::uint32_t head = self + 0xCu;
    std::uint32_t node = ps2::ld32(head);
    for (int k = 0; node && node != head && k < 256; node = ps2::ld32(node), ++k) call(c, game::FlailerSetVisibility, {screen, ps2::ld32(node + 0x18u), 0u});
    call(c, game::FlailerSetVisibility, {screen, kDivider, 0u});
    // the list on the spare objects, sliding to the cursor
    g_slide += (static_cast<float>(g_index) - g_slide) * 0.35f;
    if (std::fabs(g_slide - static_cast<float>(g_index)) < 0.01f) g_slide = static_cast<float>(g_index);
    // (H92) a list longer than the objects scrolls: the objects show the items round the cursor (first .. first + 7)
    const int total = list_size(), n = std::min(total, kMaxItems);
    const int first = std::clamp(static_cast<int>(std::lround(g_slide)) - kMaxItems / 2 + 1, 0, std::max(0, total - kMaxItems));
    std::map<std::string, native::hud_layout::ObjectPicture> pictures;
    char name[32];
    for (int slot = 0; slot < kMaxItems; ++slot) {
        std::snprintf(name, sizeof name, "THUMBNAIL_CLOAK_%d", slot);
        const std::uint32_t object = hash(name);
        const int i = first + slot;
        if (slot >= n) {
            call(c, game::FlailerSetVisibility, {screen, object, 0u});
            continue;
        }
        const std::uint32_t chunk = call(c, game::FindFlailerObject_ByType, {screen, object, 2u});
        if (!chunk) continue;
        if (!item(i).file.empty()) pictures[name] = {item(i).file, item(i).border};  // (its own picture drawn on the tile's quad)
        const std::uint32_t texture = picture_texture(c, self, item(i).small.c_str(), false);
        if (!g_cloak_textures.count(object)) g_cloak_textures[object] = ps2::ld32(chunk + 0x50u);  // FlailerBitmapChunk::TextureHash
        if (ps2::ld32(chunk + 0x50u) != texture) call(c, game::FlailerChangeTexture, {screen, object, texture});
        const int x = static_cast<int>(std::lround(x0 + (static_cast<float>(i) - g_slide) * kStrip));
        call(c, game::FlailerSetVisibility, {screen, object, 1u});
        call(c, game::FlailerSetTopLeftPosition, {screen, object, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(std::lround(y0))});
    }
    if (g_index < total && !item(g_index).name_logo.empty()) {
        // (H92) a new car's own name logo where the car logo is, as new_cars.cpp's update_thumbnails draws it outside the list:
        // the object hidden, the picture over its rectangle (x 0.8: the front end's 640 to the picture's 512), left 16 in
        constexpr std::uint32_t kXY = kScratch + 0x100u;
        call(c, game::FlailerGetTopLeftPosition_int, {screen, kLogoObject, kXY, kXY + 4u});
        const float x = static_cast<float>(static_cast<std::int32_t>(ps2::ld32(kXY))), y = static_cast<float>(static_cast<std::int32_t>(ps2::ld32(kXY + 4u)));
        const float w = static_cast<float>(static_cast<std::int32_t>(call(c, game::FlailerGetWidth, {screen, kLogoObject})));
        const float h = static_cast<float>(static_cast<std::int32_t>(call(c, game::FlailerGetHeight, {screen, kLogoObject})));
        call(c, game::FlailerSetVisibility, {screen, kLogoObject, 0u});
        native::hud_label::set_picture(item(g_index).name_logo, x * 0.8f + 16.0f, y, w * 0.8f, h);
    } else {
        call(c, game::FlailerSetVisibility, {screen, kLogoObject, 1u});
        if (g_index < total && !item(g_index).big_file.empty()) pictures["#B270D4A5"] = {item(g_index).big_file, 0u};  // (the car logo at the top)
    }
    draw_sizes(c, self, screen, pictures);  // (H96: its swatch pictures into the same map)
    native::hud_layout::set_object_pictures(std::move(pictures));
    // (H95 d, the lead: Select Rims hitched at each rim's first hover / each tile's first show) the rims round the cursor
    // (+-4) read ahead on gt3_body's loader thread, the pictures round it (+-8) read once on a thread of their own so the
    // files are in memory (the page cache) when the renderer loads them
    {
        std::vector<std::string> rims;
        for (int i = std::max(0, g_index - 4); i < std::min(total, g_index + 5); ++i) {
            const std::string &id = item(i).id;
            if (id.rfind("gt4:", 0) == 0) rims.push_back(id.substr(4, id.find('@') == std::string::npos ? std::string::npos : id.find('@') - 4));
        }
        native::gt3_body::prefetch_rims(rims);
        static std::set<std::string> warmed;
        std::vector<std::string> files;
        for (int i = std::max(0, g_index - 8); i < std::min(total, g_index + 9); ++i)
            for (const std::string *f : {&item(i).file, &item(i).big_file, &item(i).name_logo})
                if (!f->empty() && warmed.insert(*f).second) files.push_back(*f);
        if (!files.empty())
            std::thread([files] {
                std::vector<char> buf(1 << 16);
                for (const std::string &f : files)
                    if (std::FILE *fp = std::fopen(f.c_str(), "rb")) {
                        while (std::fread(buf.data(), 1, buf.size(), fp) == buf.size()) {}
                        std::fclose(fp);
                    }
            }).detach();
    }
}

}  // namespace native::customize
