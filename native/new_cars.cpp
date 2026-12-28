// H74 / H76 (H73's Phase 1): new cars, Modern mode. The game has 64 car types (0..63), all used; the new ones are 64 up:
//   64 the "360 Spider NFS Edition" (H74): the 360 Spider's model (SPIDER, 21) in its NFS Edition livery (SPIDER_SKIN6 /
//      6B, DASHSKIN6: on the disc, used by no car) with the power and handling of the 360 Modena Challenge (SPIDERHP, 22,
//      the CHALLENGE model);
//   65 the BMW M5 NFS Edition, 66 the BMW Z8 NFS Edition (H76): cut from the shipped game but left on both discs (H75):
//      their names ("BMW M5: NFS Edition"), logos CARLOGO_BMWM5HP / BMWZ8HP, HP tyres BMWM5HP_TIRE / _WHEEL_BLUR (and
//      Z8), liveries BMWM5_SKIN9 / 9B and BMWZ8_SKIN6 / 6B, colour swatches COLORSWATCH_NFSM5 / NFSZ8, LightList entries:
//      only their CarTypeInfo entries were missing. Each = its base car (BMWM5 19 / BMWZ8 20) with CarTypeName "BMWM5HP" /
//      "BMWZ8HP" (every name-built asset then matches) and the shipped base -> HP pattern: the median over the 21 shipped
//      pairs changes only the upper torque curve (TorqueCurveTable[5..8] x 1.071 / 1.149 / 1.229 / 1.083); class, mass,
//      gearing, tyres, suspension, aero stay the base's (most pairs leave them).
// (Research: H73 / H75 on the board, H73's sections in coord_in/h73/.)
//
// - Tables. The car list is CarTypeInfoArray, a pointer LoaderCarInfo (0x00186148) aims at GLOBALB's chunk 0x34600
//   (64 x 0x560), the skins SkinInfoTable / NumSkinInfo (chunk 0x34601, 0x40 a row). LoaderCarInfo / UnloaderCarInfo
//   are the game's chunk loaders, asked for every chunk of a resource: only those two chunks count. After the game has
//   set its tables, both are copied to kNewCars (above the reserve) with the new cars / skin rows added, from the game's
//   own each time (never from ours), and the pointers name the copies (~60 unbounded readers, H73 item 4); the unloader
//   puts back the table of the chunk unloaded. A new entry: its model car's entry (names, geometry, dash, headlights,
//   wheels, centre of gravity, camera, HUD, convertible, sound), CarTypeName, HighPerformance 1, its handling (above);
//   its skin {n}; unlocked; invisible in Be a Cop; LocationProb 0 (never a random AI / traffic pick, so every race's random
//   choices stay the game's). Its skin row: a shipped HP row's paint (911TURBOHP's skin 9, or BARCHETTAHP's pearl for 64)
//   with the car's own NFS swatch where one shipped. GetAccelerationTable(64+): our own tables made by the game's
//   MakeAccelerationTable from our entries (TheCarTypeAccelerationTable has 64 slots, H73 item 3). Text: our
//   CarLanguageInfo per car (its model car's, with our full / short name ids, answered by handling_menu.cpp's
//   GetTranslatedString hook through text()): the model car's name + the ": NFS Edition" ending the game's own HP
//   names use (CORVETTEHP's name minus CORVETTE's), in the language being played.
// - The memory card (H73 items 1, 2): Fred (the savegame) never holds a new type. Each is kept there as its model car with
//   its NFS skin, a skin that model never offers itself but whose textures exist (SPIDER 6, BMWM5 9, BMWZ8 6): Original,
//   the other build or a PS2 reading that card gets the base car in the NFS livery, nothing out of range.
//   BuildRideInfo(.., 64+, ..) writes that pair; GetSelectedRideInfo answers a native RideInfo of the new type when Fred
//   holds one; GetCarStatus / SetCarAvailability use our CarStatus (aCarStatus[64] has 64 slots inside Fred);
//   EventInfo::SetSelectedCar keeps the model car (event states are on the card); HighScoreTable::MaybeRecordHighScore
//   records nothing for them (race_choices.cpp, racing_new_car()).
// - Car select: after the game's VisibleCarSet constructor (not in event games, not in Be a Cop) one VisibleCar per new
//   car (bMalloc'd as the game's, its own constructor, our CarStatus), current when it is the selection, and the list
//   sorted again: CarListSort (unlocked, cop, HP, class, the full name) places them among the HP cars by themselves.
//   Thumbnails: the carousel's pictures are layout objects THUMBNAIL_<CarTypeName> placed in list order; the new cars
//   get the spare THUMBNAIL_CLOAK_n objects (25, for locked cloaked cars; Modern unlocks every car), handed out every
//   frame to the new cars within 25 slots of the screen (M-91: a fixed one per car ran out at car 80), each given its picture (THUMBNAIL_SPIDER / BMWM5 / BMWZ8's texture). Known: the debug handling's tuning
//   file (modern_mode.cpp) does not cover them.
// Original: nothing (the hooks return at once). NFS_NEW_CARS=0: off.

#include "new_cars.hpp"
#include "lan_menu.hpp"
#include "paths.hpp"
#include "save_file.hpp"
#include "exact_math.hpp"
#include "unlock_all.hpp"
#include "car_classes.hpp"
#include "customize.hpp"
#include "gt3_body.hpp"
#include "gt3_engine.hpp"
#include "hud_label.hpp"
#include "hud4.hpp"
#include "hud_layout.hpp"
#include "guest_types.hpp"
#include "texture_decode.hpp"
#include "frontend4.hpp"
#include "players.hpp"
#include "game/game.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <cmath>
#include <fstream>
#include <iterator>
#include <map>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace native::new_cars {

namespace {

// Car 67's engine and gearbox: the 996 GT3's own figures (Gran Turismo 3's catalogue, gt3tool car po0001): its torque
// curve in kgfm from 1000 to 8000 rpm by 500, a 6-speed box (final 3.440). NFS's EngineInfo TorqueCurveTable[9] is the
// torque at IdleRPM + 0, 1/8 .. 8/8 of (MaxRPM - IdleRPM) (Engine::Engine's Table), in the shipped cars' unit (about 1.07 per kNm: the 360 Spider's 373 Nm is 0.40):
// the GT3's curve put on the 360 Spider's scale (its performance base, the lead), the ends held flat / the last slope.
struct EngineFigures {
    float idle, redline, max;
    float curve_kgfm[19];  // 1000 .. 10000 rpm by 500 (H91: was to 8000; the first curve_points used)
    float final_drive, gears[6];
    float power_ps;  // the catalogue's power: the curve scaled so its peak (kgfm x rpm / 716.2) is this (GT3's own curve
                     // gives 365.5 PS for the GT3's listed 385: the lead, 2026-11-10, wants the 385)
    // (H90) DriveTrainInfo TorqueSplit: 1.0 rear-wheel drive; < 0 its performance car's (an AWD car on an AWD donor: the
    // figures forced 1.0 before, an AWD import would have driven as a rear-drive car)
    float torque_split = 1.0f;
    int num_gears = 6;  // (H90) forward gears: 5 (the Elise, the CL55: NumGears 5, GearRatios[7] 0) or 6
    // (H91) curve points used (15: to 8000 rpm, cars 67 / 68 / 71 as before; up to 19: to 10000 for the AE86, S2000, RX-8);
    // beyond the last, its last slope
    int curve_points = 15;
};
constexpr float kTorquePerNm = 0.40f / 373.0f;  // the 360 Spider's table peak / its torque

// (H79, H81) a car's own paints in the car select: each its own skin row (the car's own skin numbers), its swatch drawn in
// the paint's own colour (a white swatch tinted: CarSelector::UpdateSwatches' hook), the drawn body in that paint (car 67:
// gt3_body.cpp). Behind the scenes each also names a skin of the model car whose textures the game loads by name
// (<model>_SKIN<n>: only the model car's exist) and a shipped skin row whose light material / paint type (the finish) it
// takes; neither is ever shown. More than 10 (a car's limit: CarStatus aSkins[10], the car select's 10 swatches): the
// car select shows 10 at a time and scrolls (NextSkin / PrevSkin hooks).
struct Paint {
    std::uint8_t skin;        // the car's own skin number (1..)
    std::uint8_t paint;       // the car's own paint (car 67: the GT3 body's paint, gt3_body.cpp)
    const char *name;         // its name
    std::uint32_t rgb;        // its colour, 0xBBGGRR in GS units (0x80 = 1.0: Gran Turismo 3's carcolor.db UI colour)
    std::uint8_t model_skin;  // the model car's skin whose textures are loaded for it (never shown)
    std::int32_t from_type, from_skin;  // the shipped row its finish (light material, paint type) is copied from
};
constexpr std::uint8_t kGt3DefaultSkin = 3;  // Guards Red
// (H90) the rest of the lead's GT3 roster: generated by scripts/gt3_import.py batch (engines and paint tables). A tree without
// the game-derived tables (the public release), or PS2_NO_DISC_TABLES: none of these, and none of the cars they make
// (NFS_ROSTER_TABLES 0: kNew keeps only its hand-written rows; Modern simply has fewer added cars)
#if __has_include("roster/new_cars_defs.inc") && !defined(PS2_NO_DISC_TABLES)
#define NFS_ROSTER_TABLES 1
#include "roster/new_cars_defs.inc"
#include "roster/fsr_defs.inc"
#include "roster/gt4_paints.inc"  // (step 2, 2026-11-19: GT4's colours; scripts/gt4_paints.py --tables)
#else
#define NFS_ROSTER_TABLES 0
#endif
#if NFS_ROSTER_TABLES  // (the setup: cars 67, 68, 70, 71, 113 - their engines and paints, as the other added cars')
#include "roster/hand_engines.inc"
#include "roster/hand_paints.inc"
#endif
constexpr std::uint32_t kWindow = 10;        // swatches the car select shows at once (aSkins[10], SWATCH0..9)
// the swatch in each paint's skin row; what is drawn in its place: paint_swatches() below
constexpr const char *kPaintSwatch = "COLORSWATCH_WHITE";

struct NewCar {
    std::int32_t type;           // 64 up
    std::int32_t model;          // the car whose model / looks it is, and how Fred keeps it (with skin)
    std::int32_t handling;       // the car whose physics it takes; -1: the model's with the shipped base -> HP pattern
    std::int32_t skin;           // its livery (the model's unused NFS skin)
    const char *type_name;       // CarTypeName: the name-built assets (tyres, logo, lights, HUD gauges minus "HP")
    std::int32_t row_from_type, row_from_skin;  // the shipped HP skin row its paint is copied from
    const char *swatch;          // its own NFS colour swatch, or nullptr (the copied row's)
    const char *thumbnail;       // its carousel object (a spare)
    const char *picture;         // whose carousel picture it shows ("tex:<name>": that texture; also at the top: car_logo)
    const char *what;            // for the log
    // (car 67 on: the lead's own cars, not NFS Editions)
    std::int32_t performance = -1;  // the car whose drivetrain and engine (and class) it takes; -1: the handling car's
    bool hp = true;                 // an HP car ("NFS Edition" name and paint name, HighPerformance 1)
    const char *name = nullptr;     // its full and short name; nullptr: the model car's + the HP ending
    std::int32_t left_of = -1;      // placed right before this car type in the car select; -1: where the sort puts it
    // its own RigidBodyInfo (+0x1E0): mass (tonnes, +0), length, width, height (m, +4 / +8 / +0xC); the moments (+0x10 roll,
    // +0x24 pitch, +0x38 yaw) as every shipped car has them from those: m (w² + h²) / 12, m (l² + h²) / 12, 2 m (l² + w²) / 12
    // (checked on the 911 Turbo and the 360 Spider). 0: the handling car's body
    float mass = 0, length = 0, width = 0, height = 0;
    const EngineFigures *engine = nullptr;  // its own engine and gearbox (else the performance car's)
    // (H79) its paints in the car select (nullptr: one, its skin); the chosen one is kept natively (and in a file beside the
    // memory card): Fred keeps the car as its model car in `skin` whatever the paint
    const Paint *paints = nullptr;
    std::uint32_t num_paints = 0;
    std::uint8_t default_skin = 0;
    std::int32_t sound = -1;                // the car whose engine sound it has (SoundInfo +0x330..+0x3D0); -1: its model car's
    // (H84) its own physics track: the half-track (m, the WheelInfo Position y +0x120 + 0x20 i, +4; wheels 0 / 1 front, 2 / 3
    // rear, each side's sign kept) front / rear; 0: the model car's. track_env: a variable (m per side) widening it and its
    // drawn wheels the same (gt3_body.cpp reads it too)
    float half_track_front = 0, half_track_rear = 0;
    const char *track_env = nullptr;
    float track_out = 0;  // its default when the variable is not set
    // (the lead, 2026-11-10) its own name logo at the car select's top left, where the car logo is (exports/<file>: a raw
    // picture, scripts/png_to_rgba.py; drawn over the front end by hud_label.cpp, the game's logo object hidden); nullptr: none
    const char *name_logo = nullptr;
    // (2026-11-11) how Fred keeps it when not as {model, skin} (that pair taken: the Carrera GT's two spare skins hold cars 68
    // and 69): {store_type, store_skin}, a car that never offers that skin itself (an NFS Edition in its base car's skin);
    // -1: {model, skin}. Each new car's pair is its own.
    std::int32_t store_type = -1, store_skin = -1;
    // (H90, the lead 2026-11-15) its CarClass (0 A .. 4 E) from the lead's roster tier (C1 / C2 -> C, D1 / D2 -> D), over the
    // handling / performance car's; -1: theirs
    std::int32_t car_class = -1;
    // (H93, the lead 2026-11-16: the car select showed the donor's stats) its car-select figures, the strings NFS's own cars
    // have ("3.9", "171", "405"): 0-60 mph (s), top speed (mph; km/h made from it), power (BHP); nullptr / 0: the model car's
    const char *zero60 = nullptr;
    std::int32_t top_mph = 0, bhp = 0;
    // (H-COPS, the lead 2026-12-12: "a seperate cop car") a POLICE car: its UsageType / lock states are this shipped cop
    // car's (CarTypeInfo +0x538 .. +0x540: COP use, offered in Be A Cop, not in the racers' car select); -1: a racer
    std::int32_t cop_like = -1;
};
constexpr NewCar kNew[] = {
    {64, 21, 22, 6, "SPIDERHP", 26, 6, nullptr, "THUMBNAIL_CLOAK_24", "THUMBNAIL_SPIDER", "the 360 Spider NFS Edition"},
    {65, 19, -1, 9, "BMWM5HP", 40, 9, "COLORSWATCH_NFSM5", "THUMBNAIL_CLOAK_23", "THUMBNAIL_BMWM5", "the BMW M5 NFS Edition"},
    {66, 20, -1, 6, "BMWZ8HP", 40, 9, "COLORSWATCH_NFSZ8", "THUMBNAIL_CLOAK_22", "THUMBNAIL_BMWZ8", "the BMW Z8 NFS Edition"},
#if NFS_ROSTER_TABLES
#include "roster/hand_rows.inc"  // (the setup) cars 67 .. 71
#endif
#if NFS_ROSTER_TABLES
#include "roster/new_cars_rows.inc"
#include "roster/fsr_rows.inc"
#endif
#if NFS_ROSTER_TABLES
#include "roster/hand_rows_113.inc"
#endif
    // 131 the Lamborghini Diablo police car (H-COPS, the lead 2026-12-12: "a seperate cop car, placed to the left of the
    //    murcielago, with the performance of a diablohp"; EA's film shows one): the Diablo's model and textures, the Diablo
    //    NFS Edition's (46) handling and performance, its body drawn in the made police skin (scripts/cop_skin.py,
    //    cop_skins.cpp), a cop like the Lamborghini cop (32) and left of it; kept in Fred as {LAMBOCOP, 3} (a skin the
    //    Lamborghini cop never offers: its own are 1 and 2)
    //    Its skin is 1: for a police car the game asks for skin 1 whatever the list says (CarTypeInfo::GetAvailableSkin:
    //    UsageType COP -> 1 in English, 2 in the other languages - EA's POLICE / POLIZEI skins); with skin 6 the car select
    //    had no skin row and showed the default texture (the lead's F9 2026-12-12 20:22). Its paint row stays the Diablo's 6.
    {131, 45, 46, 1, "DIABLO", 32, 1, nullptr, "THUMBNAIL_NONE_131", "THUMBNAIL_DIABLO", "the Lamborghini Diablo police car", 46, false,
     "Lamborghini Diablo Police", -1,
     0.0f, 0.0f, 0.0f, 0.0f, nullptr,
     nullptr, 0, 0, -1, 0.0f, 0.0f, nullptr, 0.0f,
     nullptr, 32, 3, -1,
     nullptr, 0, 0, 32},
    // (the lead's R1s 2026-12-22: "The F50 has a red reflection?") every police car's paint row (SkinInfo: PaintType +0x28, its
    //    LightMaterialNameHash +0x2C) is its EA twin's police row {cop_like, 1}, not a racer's: the racers' rows (the 360's
    //    pearl, the F50's and Diablo's colours) tinted the black body red / purple in their light
    // 132 / 133 the Porsche 911 Turbo and Dodge Viper GTS police cars (the lead 2026-12-12: "the next cars we will be porting is
    //    the porsche 911 turbo, dodge viper", "Corvette style for both"): as 131 - the model's body in the made police skin,
    //    the NFS Edition's (40 / 3) handling and performance, cops like the Corvette cop (33) and left of it; kept in Fred as
    //    {CORVETTECOP, 3} / {CORVETTECOP, 4} (its own skins are 1 and 2); paint rows the NFS Editions' first
    {132, 39, 40, 1, "911TURBO", 33, 1, nullptr, "THUMBNAIL_NONE_132", "THUMBNAIL_911TURBO", "the Porsche 911 Turbo police car", 40, false,
     "Porsche 911 Turbo Police", -1,
     0.0f, 0.0f, 0.0f, 0.0f, nullptr,
     nullptr, 0, 0, -1, 0.0f, 0.0f, nullptr, 0.0f,
     nullptr, 33, 3, -1,
     nullptr, 0, 0, 33},
    {133, 2, 3, 1, "VIPERGTS", 33, 1, nullptr, "THUMBNAIL_NONE_133", "THUMBNAIL_VIPERGTS", "the Dodge Viper GTS police car", 3, false,
     "Dodge Viper GTS Police", -1,
     0.0f, 0.0f, 0.0f, 0.0f, nullptr,
     nullptr, 0, 0, -1, 0.0f, 0.0f, nullptr, 0.0f,
     nullptr, 33, 4, -1,
     nullptr, 0, 0, 33},
    // 134 / 135 the Ferrari F50 and 360 Spider police cars (the lead 2026-12-12: "now add the ferrari f50 and the 360 spider to
    //    do their livery" - painted by hand in the car viewer's livery editor): as 131 .. 133. The F50: its NFS Edition's (24)
    //    handling and performance, a cop like the Lamborghini cop (32, class B as the Diablo), kept in Fred as {LAMBOCOP, 4},
    //    paint row the F50 NFS Edition's (its skin 3). The 360 Spider: the 360 Modena Challenge's (SPIDERHP, 22) as car 64,
    //    like the Corvette cop (33), kept as {CORVETTECOP, 5}, paint row car 64's (BARCHETTAHP's pearl)
    {134, 23, 24, 1, "F50", 32, 1, nullptr, "THUMBNAIL_NONE_134", "THUMBNAIL_F50", "the Ferrari F50 police car", 24, false,
     "Ferrari F50 Police", -1,
     0.0f, 0.0f, 0.0f, 0.0f, nullptr,
     nullptr, 0, 0, -1, 0.0f, 0.0f, nullptr, 0.0f,
     nullptr, 32, 4, -1,
     nullptr, 0, 0, 32},
    {135, 21, 22, 1, "SPIDER", 33, 1, nullptr, "THUMBNAIL_NONE_135", "THUMBNAIL_SPIDER", "the Ferrari 360 Spider police car", 22, false,
     "Ferrari 360 Spider Police", -1,
     0.0f, 0.0f, 0.0f, 0.0f, nullptr,
     nullptr, 0, 0, -1, 0.0f, 0.0f, nullptr, 0.0f,
     nullptr, 33, 5, -1,
     nullptr, 0, 0, 33},
    // (136, the Jaguar XJ220 police car, was cut 2026-12-22, the lead: "XJ220 will be cut for this release"; cut_cars.inc)
};
// (2026-12-22, the lead: "All the cop cars need to be sorted to their according car classes") the police cars 131 .. 135 have no
// left_of any more: the game's own CarListSort puts them among its police cars by class (the Murcielago cop where it always was)
// (2026-11-26, the lead: "lets do the handling adjustments for the addon cars, pull data from the real world but do adjust
// how the developers adjusted the values to make it feel like a game") each add-on car's real front weight (%) and drive
// layout (R rear, F front, A all wheels): scripts/addon_chassis.py from GT3 / GT4's tables. How the developers turned real
// cars into theirs, measured on the shipped cars (HANDLING_FUNCTIONS.md 16.9): the real mass (within 6 %); the weight
// split moved 3 points to the front (Corvette 53 -> 60 %, Viper 48 -> 54, XKR 52 -> 56, Mustang 57 -> 58, Elise 39 -> 44,
// Speedster 45 -> 44, Vanquish 58 -> 57, Monaro 55 -> 57: +2.9 on average), always within 44 .. 62 % (their range);
// springs, dampers and anti-roll bars by the load on the axle (each car its own ride: the rate per tonne kept); brakes
// rising slowly with the mass (0.98 at 0.7 t, 1.32 at 1.87 t: ~ mass^0.31); AWD split 0.6 on every AWD car
struct RealChassis {
    std::int32_t type, front_pct;
    char drive;
    std::int32_t top_mph;  // its published top speed where the row's car-select figure is not one (0: the row's)
};
constexpr RealChassis kRealChassis[] = {
#if NFS_ROSTER_TABLES  // (without them: the two rows below only, read by type)
#include "roster/real_chassis.inc"
#endif
    {139, 42, 'R', 240},  // MR: the Ford GT90 (its split is not published; under 50 %: the McLaren F1's is kept). Top: the F1's 240, not Ford's claimed 253 (the lead: level with class A)
};
const RealChassis *real_chassis(std::int32_t type) {
    for (const RealChassis &rc : kRealChassis)
        if (rc.type == type) return &rc;
    return nullptr;
}
constexpr float kFrontShift = 3.0f, kFrontMin = 44.0f, kFrontMax = 62.0f, kBrakeMassExp = 0.31f, kAwdSplit = 0.6f;

constexpr std::uint32_t kCount = sizeof kNew / sizeof kNew[0];
constexpr std::uint32_t rows_of(const NewCar &n) { return n.paints ? n.num_paints : 1u; }
constexpr std::uint32_t kRows = [] { std::uint32_t r = 0; for (const NewCar &n : kNew) r += rows_of(n); return r; }();
// the shipped base -> HP pattern: the medians over the 21 base / HP pairs (TorqueCurveTable[5..8]; every other field 1)
constexpr float kHpTorque[4] = {1.071f, 1.149f, 1.229f, 1.083f};
constexpr std::int32_t kHpNameCar = 1, kBaseNameCar = 0;  // CORVETTEHP / CORVETTE: the HP ending of the names

constexpr std::uint32_t kInfoSize = 0x560, kSkinSize = 0x40, kNumGameCars = 64, kAccelSize = 0x94;
constexpr std::uint32_t kEventCars = 0x3Bu;  // EventInfo::nCars (int8)
constexpr std::uint32_t kArrayPtr = game::CarTypeInfoArray, kSkinPtr = game::SkinInfoTable, kNumSkinsPtr = game::NumSkinInfo;
constexpr std::uint32_t kFredGameType = 0x1072Cu;  // FrontendDatabase.GameType (the same in both builds)
// kNewCars: the car table copy, the skin table copy, per new car its CarStatus, CarLanguageInfo, acceleration table and
// names, the RideInfos, a string for bStringHash. Laid out for kMaxNew new car types (H93, the lead 2026-11-16: 64 -> 128,
// types 64 .. 191; was 64 .. 127), their skin rows up to 0x800 with the game's (235 + up to ~12 paints a car). The 512 KB
// (modern_memory kNewCarsSize) end: customize.cpp's scratch (kCustomizeScratch) and the stat strings after these
constexpr std::uint32_t kMaxNew = 128;
constexpr std::uint32_t kCars = native::modern_memory::kNewCars, kSkins = kCars + 0x41000u, kSkinsRoom = 0x20000u;
constexpr std::uint32_t kStatus = kCars + 0x61000u, kLanguage = kCars + 0x62000u, kRides = kCars + 0x63000u;
constexpr std::uint32_t kAccel = kCars + 0x63100u, kNames = kCars + 0x68000u, kNameRoom = 0x80u;
constexpr std::uint32_t kHashText = kCars + 0x70000u;
// (older layouts' skin tables: before 2026-11-10 at +0x17000, layouts 3 / 4 (to H93) at +0x2B000; a save state from one is
// rebuilt: tables_in, build_tables copies through host memory first)
constexpr std::uint32_t kOldSkins = kCars + 0x17000u, kOldSkins4 = kCars + 0x2B000u;
static_assert(kCount <= kMaxNew);
static_assert(kCars + (kNumGameCars + kMaxNew) * kInfoSize <= kSkins && kSkins + kSkinsRoom <= kStatus);
static_assert(kStatus + kMaxNew * 0x20u <= kLanguage && kLanguage + kMaxNew * 0x20u <= kRides && kRides + 0x100u <= kAccel);
static_assert(kAccel + kMaxNew * kAccelSize <= kNames && kNames + kMaxNew * 2 * kNameRoom <= kHashText);
static_assert(kHashText + 0x40u <= kCars + native::modern_memory::kNewCarsSize);
// (H81) a stamp of the tables' layout: a save state made by an older build holds its tables (our pointers already set):
// they are rebuilt when the stamp is not this build's (the master's check ran an R1 with the 9-paint rows: the 911's
// swatches got GT3's tints)
// (H93) the stat strings: per new car 4 x 16 bytes (0-60, mph, km/h, BHP), answered for ids kStatText + index x 4 + k
constexpr std::uint32_t kStats = kCars + 0x71000u, kStatRoom = 0x10u;
static_assert(kStats + kMaxNew * 4u * kStatRoom <= kCars + native::modern_memory::kNewCarsSize);
constexpr std::uint32_t kStamp = kCars + 0x70100u, kLayout = 0x4E430005u;  // "NC", layout 5 (H93: room for 128; 4: H86 the Zonda's second paint row; 3: car 68, room for 64)
static_assert(kStamp + 4u <= kCars + 0x70200u);  // (customize.cpp's scratch from +0x70200: its kScratch)
static_assert(kStamp + 4u <= kCars + native::modern_memory::kNewCarsSize);

bool g_reentry_loader = false;
// the game's own tables (its chunks), as its loader last set them: our copies are always rebuilt from these
std::uint32_t g_game_array = 0, g_game_skins = 0, g_game_num_skins = 0;
constexpr std::uint32_t kCarChunk = 0x34600u, kSkinChunk = 0x34601u;

bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_NEW_CARS"); return !(e && *e == '0'); }();
    return v && native::modern_mode::on() && native::modern_memory::limits_on();
}

void adopt_game_tables(ps2::Cpu &c);  // below
void build_tables(ps2::Cpu &c);       // below
// our tables in place; made from the game's own the first time they are needed (master, 2026-11-10: GLOBALB's car chunks
// load once at boot, possibly before Modern's limits are on, so LoaderCarInfo's hook never saw them and the car select
// ran on the game's tables: the new car missing)
bool tables_in(ps2::Cpu &c) {
    if (!on()) return false;
    const std::uint32_t skins_now = ps2::ld32(kSkinPtr);
    const bool old_layout = ps2::ld32(kArrayPtr) == kCars && (skins_now == kOldSkins || skins_now == kOldSkins4);
    if (ps2::ld32(kArrayPtr) != kCars || (skins_now != kSkins && !old_layout)) adopt_game_tables(c);
    else if (old_layout || ps2::ld32(kStamp) != kLayout) {  // ours, from an older build (a loaded state): made again from their game part
        std::uint32_t game_rows = 0;
        const std::uint32_t rows = ps2::ld32(kNumSkinsPtr);
        while (game_rows < rows && static_cast<std::int32_t>(ps2::ld32(skins_now + game_rows * kSkinSize)) < static_cast<std::int32_t>(kNumGameCars)) ++game_rows;
        g_game_array = kCars, g_game_skins = skins_now, g_game_num_skins = game_rows;
        std::fprintf(stderr, "[cars] the new cars' tables are an older build's (a loaded state): made again (%u game skin rows)\n", game_rows);
        build_tables(c);
    }
    return ps2::ld32(kArrayPtr) == kCars && ps2::ld32(kSkinPtr) == kSkins;
}

std::int32_t fred_type(const NewCar &n) { return n.store_type >= 0 ? n.store_type : n.model; }
std::int32_t fred_skin(const NewCar &n) { return n.store_skin >= 0 ? n.store_skin : n.skin; }

const NewCar *find(std::int32_t type) {
    for (const NewCar &n : kNew)
        if (n.type == type) return &n;
    return nullptr;
}
std::uint32_t index(const NewCar &n) { return static_cast<std::uint32_t>(&n - kNew); }

std::uint32_t arg(const ps2::Cpu &c, int r) { return c.r[r].w[0]; }
void returns(ps2::Cpu &c, std::uint32_t v) { c.r[2].sd[0] = static_cast<std::int32_t>(v); }
float ldf(std::uint32_t a) { const std::uint32_t w = ps2::ld32(a); float f; std::memcpy(&f, &w, 4); return f; }
void stf(std::uint32_t a, float f) { std::uint32_t w; std::memcpy(&w, &f, 4); ps2::st32(a, w); }

void copy(std::uint32_t to, std::uint32_t from, std::uint32_t bytes) {
    for (std::uint32_t i = 0; i < bytes; i += 4) ps2::st32(to + i, ps2::ld32(from + i));
}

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

// the game's bStringHash of a name (computed natively: h = h * 33 + byte from 0xFFFFFFFF, as bStringHash)
std::uint32_t hash(const char *s) {
    std::uint32_t h = 0xFFFFFFFFu;
    for (; *s; ++s) h = h * 33u + static_cast<std::uint8_t>(*s);
    return h;
}

std::uint32_t entry_of(std::int32_t type) { return kCars + static_cast<std::uint32_t>(type) * kInfoSize; }
std::string guest_string(std::uint32_t at);  // (below)
// (the HUD's tach, build_tables) each new car's dial: the shipped car type whose tach it shows and that car's MaxRPM
struct HudDial {
    std::int32_t type = -1, donor = -1;
    float max_rpm = 0;
};
HudDial g_dial[kMaxNew];
const HudDial *dial_of(std::int32_t type) {
    for (const HudDial &d : g_dial)
        if (d.type == type && d.donor >= 0) return &d;
    return nullptr;
}
std::uint32_t full_text(const NewCar &n) { return kFirstText + index(n) * 2u; }
std::uint32_t short_text(const NewCar &n) { return kFirstText + index(n) * 2u + 1u; }
constexpr std::uint32_t kStatText = kFirstText + 0x400u;  // (H93) its stat ids: + index x 4 + 0 0-60, 1 mph, 2 km/h, 3 BHP
static_assert(kFirstText + kMaxNew * 2u <= kStatText);

// a new car's text entry: its model car's, with our name ids (InitCarInfo has set the model car's pointer)
// (H93) a car's car-select stats: its row's (the roster: gt3_import.py), else the lead's PDF figures for the hand-made cars
// it has (the lead 2026-11-16: "use the PDF stats, leave the stats alone for missing names": the 911 GT3, the Zonda C12S;
// the Zonda Race, W12 and M3 GTR keep their donors')
struct Stats { const char *zero60; std::int32_t top_mph, bhp; };
Stats stats_of(const NewCar &n) {
    if (n.zero60 || n.top_mph > 0 || n.bhp > 0) {
        const RealChassis *rc = real_chassis(n.type);  // (2026-11-26) a published top speed over a row's gearing figure
        return {n.zero60, rc && rc->top_mph > 0 ? rc->top_mph : n.top_mph, n.bhp};
    }
    if (n.type == 67) return {"4.3", 188, 360};  // Porsche 911 GT3 (996.1)
    if (n.type == 68) return {"3.7", 208, 550};  // Pagani Zonda C12S
    return {nullptr, 0, 0};
}

void set_language() {
    for (const NewCar &n : kNew) {
        const std::uint32_t theirs = ps2::ld32(entry_of(n.model) + 0x558u), mine = kLanguage + index(n) * 0x20u;
        if (!theirs) continue;
        copy(mine, theirs, game::CarLanguageInfo_Size);
        ps2::st32(mine, static_cast<std::uint32_t>(n.type));  // TheCarType
        ps2::st32(mine + game::CarLanguageInfo_FullName, full_text(n));
        ps2::st32(mine + game::CarLanguageInfo_ShortName, short_text(n));
        // (H93) its own stats: 0-60 at +4 in both builds; the release (0x1C) has top speed mph +8, km/h +0xC, BHP +0x10; the
        // beta (0x18) BHP +0xC and no top speed string (its car select prints Control.SpeedLimiter, +0x320: physics, left)
        const std::uint32_t id = kStatText + index(n) * 4u;
        const bool release = game::CarLanguageInfo_Size == 0x1Cu;
        const Stats st = stats_of(n);
        if (st.zero60) ps2::st32(mine + 4u, id);
        if (st.top_mph > 0 && release) ps2::st32(mine + 8u, id + 1u), ps2::st32(mine + 0xCu, id + 2u);
        if (st.bhp > 0) ps2::st32(mine + (release ? 0x10u : 0xCu), id + 3u);
        ps2::st32(entry_of(n.type) + 0x558u, mine);
    }
}

// The tables with the new cars, from the game's own (both chunks loaded); the game's pointers then name our copies
void build_tables(ps2::Cpu &c) {
    if (!g_game_array || !g_game_skins || (g_game_num_skins + kRows) * kSkinSize > kSkinsRoom) return;
    // the game's tables first, through a copy here (an older layout's skin table, a loaded state's, lies where the new car
    // entries go), then everything is read from ours
    {
        std::vector<std::uint32_t> cars(kNumGameCars * kInfoSize / 4), rows(g_game_num_skins * kSkinSize / 4);
        for (std::size_t i = 0; i < cars.size(); ++i) cars[i] = ps2::ld32(g_game_array + 4u * static_cast<std::uint32_t>(i));
        for (std::size_t i = 0; i < rows.size(); ++i) rows[i] = ps2::ld32(g_game_skins + 4u * static_cast<std::uint32_t>(i));
        for (std::size_t i = 0; i < cars.size(); ++i) ps2::st32(kCars + 4u * static_cast<std::uint32_t>(i), cars[i]);
        for (std::size_t i = 0; i < rows.size(); ++i) ps2::st32(kSkins + 4u * static_cast<std::uint32_t>(i), rows[i]);
        // (the game's own rows now live only in ours when they came from our area: the unloader puts ours back then)
        if (g_game_skins >= kCars && g_game_skins < kCars + native::modern_memory::kNewCarsSize) g_game_skins = kSkins;
    }
    const std::uint32_t array = kCars, skins = kSkins, num_skins = g_game_num_skins;
    std::uint32_t next_row = num_skins;  // the new cars' skin rows after the game's
    // (the lead 2026-12-13, class C2's top speeds: "lets do z8 at 172") a game car's Control.SpeedLimiter (+0x320, mph) in our
    // copy of the table - Modern only (the copy is; Original keeps the developers' 155, the Z8's factory limiter), before the
    // new cars are made from it, so the Z8 NFS Edition (66, the Z8's entry) has it too
    static constexpr struct { std::int32_t type; float mph; } kGameLimits[] = {{20, 172.0f}};  // BMWZ8
    for (const auto &g : kGameLimits) {
        const std::uint32_t at = array + static_cast<std::uint32_t>(g.type) * kInfoSize + 0x320u;
        std::fprintf(stderr, "[cars] car %d: speed limiter %.0f -> %.0f mph\n", g.type, ldf(at), g.mph);
        stf(at, g.mph);
    }
    for (const NewCar &n : kNew) {
        const std::uint32_t entry = entry_of(n.type), model = array + static_cast<std::uint32_t>(n.model) * kInfoSize;
        copy(entry, model, kInfoSize);
        for (std::uint32_t i = 0; i < 32; ++i) {  // CarTypeName
            const char ch = i < std::strlen(n.type_name) ? n.type_name[i] : 0;
            ps2::st8(entry + i, static_cast<std::uint8_t>(ch));
        }
        ps2::st8(entry + 0xE4u, n.hp ? 1 : 0);  // HighPerformance
        if (n.handling >= 0) {
            const std::uint32_t handling = array + static_cast<std::uint32_t>(n.handling) * kInfoSize;
            ps2::st8(entry + 0xE6u, ps2::ld8(handling + 0xE6u));       // CarClass (0..4: the card's record tables go by it)
            copy(entry + 0x1A0u, handling + 0x1A0u, 0x330u - 0x1A0u);  // Tires, Body, Suspension, DriveTrain, Engine, Aero, Control
            if (n.performance >= 0) {
                const std::uint32_t perf = array + static_cast<std::uint32_t>(n.performance) * kInfoSize;
                ps2::st8(entry + 0xE6u, ps2::ld8(perf + 0xE6u));     // CarClass: the performance car's
                copy(entry + 0x270u, perf + 0x270u, 0x2F0u - 0x270u);  // DriveTrain (+0x270), Engine (+0x2B0)
            }
            // cars 67, 68: their engine is Gran Turismo 3's (gt3_engine.cpp) when its banks are found: the game's engine sample
            // volumes (SoundInfo +0x330, Volume[12] at +0x50) 0, so its engine plays silent; horn, skids, shifts stay
            // (car 68) another car's NFS engine sound: its SoundInfo (+0x330: BaseName "NewE...", detune, volumes, timbre,
            // the AI engine number; +0x3C0..+0x3CF the last of it; the two cars differ nowhere else there)
            if (n.sound >= 0) copy(entry + 0x330u, array + static_cast<std::uint32_t>(n.sound) * kInfoSize + 0x330u, 0x3D0u - 0x330u);
            if (native::gt3_engine::replaces_engine_sound(n.type))
                for (std::uint32_t i = 0; i < 12; ++i) stf(entry + 0x330u + 0x50u + 4u * i, 0.0f);
            if (n.engine) {  // EngineInfo (+0x2B0) and DriveTrainInfo (+0x270) from real figures
                const EngineFigures &f = *n.engine;
                const std::uint32_t en = entry + 0x2B0u, dt = entry + 0x270u;
                float peak_ps = 0;
                const int last = std::min(19, std::max(2, f.curve_points)) - 1;
                for (int i = 0; i <= last; ++i) peak_ps = std::max(peak_ps, f.curve_kgfm[i] * (1000.0f + 500.0f * static_cast<float>(i)) / 716.2f);
                const float scale = peak_ps > 0 && f.power_ps > 0 ? f.power_ps / peak_ps : 1.0f;
                stf(en, f.idle), stf(en + 4u, f.redline), stf(en + 8u, f.max);
                for (int k = 0; k < 9; ++k) {
                    // (2026-11-26) the game spreads the table over IdleRPM..MaxRPM (Engine::Engine: Table(TorqueCurveTable, 9,
                    // IdleRPM, MaxRPM)), not 0..MaxRPM: sampled there, or the curve sat ~400 rpm late in the middle
                    const float rpm = f.idle + (f.max - f.idle) * static_cast<float>(k) / 8.0f, at = (rpm - 1000.0f) / 500.0f;
                    float kgfm;
                    if (at <= 0.0f) kgfm = f.curve_kgfm[0];
                    else if (at >= static_cast<float>(last)) kgfm = f.curve_kgfm[last] + (f.curve_kgfm[last] - f.curve_kgfm[last - 1]) * (at - static_cast<float>(last));
                    else {
                        const int i = static_cast<int>(at);
                        kgfm = f.curve_kgfm[i] + (f.curve_kgfm[i + 1] - f.curve_kgfm[i]) * (at - static_cast<float>(i));
                    }
                    stf(en + 0x10u + 4u * static_cast<std::uint32_t>(k), std::max(0.0f, kgfm) * scale * 9.80665f * kTorquePerNm);
                }
                stf(dt + 8u, f.final_drive), stf(dt + 12u, f.final_drive);
                if (f.torque_split >= 0.0f) stf(dt + 0x10u, f.torque_split);  // TorqueSplit (1: rear-wheel drive; else the performance car's)
                ps2::st32(dt + 0x18u, static_cast<std::uint32_t>(f.num_gears));  // NumGears
                for (int g = 0; g < 6; ++g) stf(dt + 0x28u + 4u * static_cast<std::uint32_t>(g), g < f.num_gears ? f.gears[g] : 0.0f);  // GearRatios[2..7]
                stf(dt + 0x20u, -f.gears[0]);  // reverse
            }
            if (n.car_class >= 0) ps2::st8(entry + 0xE6u, static_cast<std::uint8_t>(n.car_class));  // (H90) the roster's class
            if (n.mass > 0) {
                const float m = n.mass, l = n.length, w = n.width, h = n.height;
                stf(entry + 0x1E0u, m), stf(entry + 0x1E4u, l), stf(entry + 0x1E8u, w), stf(entry + 0x1ECu, h);
                stf(entry + 0x1F0u, m * (w * w + h * h) / 12.0f);
                stf(entry + 0x204u, m * (l * l + h * h) / 12.0f);
                stf(entry + 0x218u, 2.0f * m * (l * l + w * w) / 12.0f);
            }
            // (2026-11-26) its real chassis, the developers' way (kRealChassis above). The wheels are never moved (the
            // physics positions are the lead's fitted ones): only the CoG along the car, the drive, the springs and brakes
            for (const RealChassis &rc : kRealChassis) {
                // (the cars in the roster only: a row without a class of the seven is cut, never offered - car_classes.hpp)
                if (rc.type != n.type || !native::car_classes::of(n.type, nullptr)) continue;
                // NFS_REAL_CHASSIS (tests): 0 none of it, 1 the springs by each axle's load, 2 / unset: by the mass alone (the
                // donor's front / rear balance of stiffness kept: the lead 2026-11-26 lost the rear of the 911 GT3 and the Saleen
                // S7 on the throttle; measured: per-axle springs doubled the slide after a throttle-on flick, 2 halves it)
                static const int mode = [] { const char *e = std::getenv("NFS_REAL_CHASSIS"); return e ? std::atoi(e) : 2; }();
                if (mode == 0) continue;
                const std::uint32_t donor = handling;
                // the front axle's share of the weight: PhysicsCar::Calibrate, rear = (front x - CoG.x) / (front x - rear x)
                const auto front_share = [](std::uint32_t info) {
                    const float fx = ldf(info + 0x120u), rx = ldf(info + 0x180u);
                    return fx > rx ? 1.0f - (fx - ldf(info + 0x110u)) / (fx - rx) : 0.5f;
                };
                const float was_front = front_share(entry);
                // (H160, the lead 2026-12-16: "adjust for wheelbase") the GT90's own wheelbase, 2.946 m on the McLaren F1's 2.73: its physics wheels moved apart
                // about the middle, the CoG kept at its share of it (below)
                if (n.type == 139) {
                    const float mid = (ldf(entry + 0x120u) + ldf(entry + 0x180u)) * 0.5f;
                    for (std::uint32_t w = 0; w < 4; ++w) stf(entry + 0x120u + 0x20u * w, mid + (w < 2 ? 0.5f : -0.5f) * 2.946f);
                }
                // a front-engined car: its real split + 3 (the developers' rule, measured on their front-engined cars); a mid- or
                // rear-engined one (R with the real split under 50 %): the donor's split kept - the developers put their own
                // far forward of real (911 Turbo ~38 % real -> 56, F50 / Murcielago ~42 -> 54, 360 ~43 -> 53) and moving
                // the 911 GT3 to 44 % / the Saleen to 44 % made them spin on the throttle (the lead's drive, 2026-11-26)
                const bool behind = rc.drive == 'R' && rc.front_pct < 50;
                const float want = behind ? was_front
                                          : std::clamp(static_cast<float>(rc.front_pct) + kFrontShift, kFrontMin, kFrontMax) / 100.0f;
                const float fx = ldf(entry + 0x120u), rx = ldf(entry + 0x180u);
                stf(entry + 0x110u, fx - (1.0f - want) * (fx - rx));  // CenterOfGravity.x
                // springs (Suspension[axle] +0x230 / +0x250: Stiffness +4, Damping[2] +8 / +0xC, SwayBar +0x10) by the axle's
                // load against the donor's on the same axle
                const float m = ldf(entry + 0x1E0u), dm = ldf(donor + 0x1E0u), dfront = front_share(donor);
                float ratio[2] = {1.0f, 1.0f};
                if (m > 0 && dm > 0 && dfront > 0 && dfront < 1)
                    ratio[0] = m * want / (dm * dfront), ratio[1] = m * (1.0f - want) / (dm * (1.0f - dfront));
                if (mode == 2) ratio[0] = ratio[1] = m > 0 && dm > 0 ? m / dm : 1.0f;
                for (std::uint32_t a = 0; a < 2; ++a)
                    for (const std::uint32_t off : {4u, 8u, 0xCu, 0x10u}) {
                        const std::uint32_t at = entry + 0x230u + 0x20u * a + off;
                        stf(at, ldf(at) * ratio[a]);
                    }
                const float brake = ldf(entry + 0x304u) * (m > 0 && dm > 0 ? native::exact::pow(m / dm, kBrakeMassExp) : 1.0f);
                stf(entry + 0x304u, brake);  // Control.Brake
                // (2026-11-26, the lead: "lets work on top speed, steering ratio, aero/downforce and CoG height. Careful with the
                // aero") the developers' rules, measured on their own cars (HANDLING_FUNCTIONS.md 16.10):
                // - top speed: Control.SpeedLimiter (+0x320) = the real top speed in mph (Corvette 173, Viper 185, M5 / Z8 / XKR /
                //   CL55 155, F50 202, Murcielago 205, McLaren 240, Elise 125, Speedster 136)
                const std::int32_t top = rc.top_mph > 0 ? rc.top_mph : n.top_mph;
                const float was_limit = ldf(entry + 0x320u);
                if (top > 0) stf(entry + 0x320u, static_cast<float>(top));
                // - steering: Control.Steering (+0x300) ~ the wheelbase (the same wheel angle turns a longer car less; theirs
                //   0.34 .. 0.48 per m): the handling car's per metre x this car's physics wheelbase, within 0.8 .. 1.2 (theirs over 1.2: the Murcielago / M5's 1.25, the
                //   steering-lock bug's value)
                const float wb = fx - rx, dwb = ldf(donor + 0x120u) - ldf(donor + 0x180u);
                const float was_steer = ldf(entry + 0x300u);
                if (wb > 1.0f && dwb > 1.0f) stf(entry + 0x300u, std::clamp(ldf(donor + 0x300u) / dwb * wb, 0.8f, 1.2f));
                // - CoG height: theirs sits at 0.28 .. 0.39 of the body's height above the ground (0.36 .. 0.50 m): the handling
                //   car's fraction x this car's height (RigidBodyInfo Zdim +0x1EC), within 0.36 .. 0.47 m (0.50 for a car 1.35 m
                //   tall or more). The ground under the
                //   frame: the wheels' centres (WheelInfo z +8) less their radius (+0xC), front and rear averaged
                const auto ground = [](std::uint32_t info) {
                    return 0.5f * (ldf(info + 0x128u) - ldf(info + 0x12Cu) + ldf(info + 0x188u) - ldf(info + 0x18Cu));
                };
                const float was_cog = ldf(entry + 0x118u) - ground(entry);
                const float dh = ldf(donor + 0x1ECu), h = ldf(entry + 0x1ECu);
                const float donor_cog = ldf(donor + 0x118u) - ground(donor);
                // (theirs over 0.47 m: only the tall saloons, M5 0.50 at 1.40 m; a low car is held to 0.47, the sports cars' top)
                const float cog_top = h >= 1.35f ? 0.50f : 0.47f;
                const float cog = dh > 0.5f && h > 0.5f ? std::clamp(donor_cog / dh * h, 0.36f, cog_top) : was_cog;
                // NOT applied (measured 2026-11-26): their CoG does not follow the height (Crown Vic 1.50 m tall: 0.42 m; M5 1.40:
                // 0.50; CLK GTR 1.16: 0.36), so there is no rule of theirs to copy; and raising it (SLK 0.39 -> 0.47, 190 E 0.43 ->
                // 0.50) loosened the cars (a throttle-on flick's slide 8.2 -> 11.6, 8.4 -> 10.5 deg). The handling car's kept (the
                // lead tunes it in the panel, Chassis: CoG height); the computed one only logged
                (void)cog;
                // - downforce (AeroInfo Front / RearDownforce +0x2F4 / +0x2F8: force = speed x it, kN per m/s, linear): theirs
                //   0.14 .. 0.30 per tonne by the car's character; a copied value on another mass changed the grip it gives
                //   (a lighter car gripped more): the handling car's per tonne kept, so x mass / its mass (front / rear balance
                //   kept)
                static const bool aero_off = [] { const char *e = std::getenv("NFS_REAL_AERO"); return e && *e == '0'; }();  // (tests)
                const float aero_k = m > 0 && dm > 0 && !aero_off ? m / dm : 1.0f;
                stf(entry + 0x2F4u, ldf(entry + 0x2F4u) * aero_k), stf(entry + 0x2F8u, ldf(entry + 0x2F8u) * aero_k);
                static int told2 = 0;
                if (told2++ < 80)
                    std::fprintf(stderr, "[cars] %s: limiter %.0f -> %.0f mph, steering %.2f -> %.2f (wheelbase %.2f, its handling car's %.2f), CoG %.2f (the rule's %.2f, not applied) m above the ground, downforce x %.2f (%.3f per t)\n",
                                 n.what, was_limit, ldf(entry + 0x320u), was_steer, ldf(entry + 0x300u), wb, dwb, was_cog, cog, aero_k,
                                 (ldf(entry + 0x2F4u) + ldf(entry + 0x2F8u)) / m);
                const float split = ldf(entry + 0x280u), want_split = rc.drive == 'F' ? 0.0f : rc.drive == 'A' ? kAwdSplit : 1.0f;
                stf(entry + 0x280u, want_split);  // DriveTrainInfo.TorqueSplit (1 rear, 0 front)
                static int told = 0;
                if (told++ < 80)
                    std::fprintf(stderr, "[cars] %s: front weight %.0f -> %.0f %% (real %d), drive %.2f -> %.2f, springs x %.2f / %.2f, brake x %.2f\n",
                                 n.what, 100.0f * was_front, 100.0f * want, rc.front_pct, split, want_split, ratio[0], ratio[1],
                                 m > 0 && dm > 0 ? native::exact::pow(m / dm, kBrakeMassExp) : 1.0f);
            }
        } else {
            for (std::uint32_t i = 0; i < 4; ++i) {  // EngineInfo (+0x2B0) TorqueCurveTable[5..8] (+0x10 + 4 * k)
                const std::uint32_t at = entry + 0x2B0u + 0x10u + (5u + i) * 4u;
                stf(at, ldf(at) * kHpTorque[i]);
            }
        }
        for (std::uint32_t i = 0; i < 5; ++i) ps2::st32(entry + 0x520u + i * 4u, 0);  // LocationProb: never a random pick
        if (n.half_track_front > 0 || n.half_track_rear > 0) {  // (H84) its own physics track (WheelInfo Position y)
            const char *e = n.track_env ? std::getenv(n.track_env) : nullptr;
            const float out = e ? static_cast<float>(std::atof(e)) : n.track_out;
            float was[4], now[4];
            for (std::uint32_t w = 0; w < 4; ++w) {
                const std::uint32_t at = entry + 0x120u + w * 0x20u + 4u;
                was[w] = now[w] = ldf(at);
                const float half = (w < 2 ? n.half_track_front : n.half_track_rear);
                if (half > 0 && was[w] != 0.0f) now[w] = (was[w] > 0 ? 1.0f : -1.0f) * (half + out), stf(at, now[w]);
            }
            static int told = 0;
            if (told++ < 2)
                std::fprintf(stderr, "[cars] %s's track: wheel y %.3f %.3f %.3f %.3f (its model car's) -> %.3f %.3f %.3f %.3f (%s %.3f)\n", n.what, was[0], was[1], was[2], was[3],
                             now[0], now[1], now[2], now[3], n.track_env ? n.track_env : "", out);
        }
        ps2::st32(entry + 0x534u, static_cast<std::uint32_t>(n.type));  // Type
        ps2::st32(entry + 0x538u, 0);                                    // UsageType: race
        ps2::st32(entry + 0x53Cu, 0);                                    // InitialLockStatus: unlocked, fully visible
        ps2::st32(entry + 0x540u, 3);                                    // BeACopLockStatus: invisible
        if (n.cop_like >= 0) {  // (H-COPS) a police car: COP use and the lock states of the shipped cop car, offered in Be A Cop
            copy(entry + 0x538u, entry_of(n.cop_like) + 0x538u, 0xCu);
            ps2::st32(entry + 0x540u, 0);
            std::fprintf(stderr, "[cars] %s: a police car (UsageType %u, InitialLockStatus %u as car %d's; BeACopLockStatus 0)\n", n.what,
                         ps2::ld32(entry + 0x538u), ps2::ld32(entry + 0x53Cu), n.cop_like);
        }
        // its skins: one (its NFS skin), or (H79, H81) its own paints (the first 10 here; the car select's window: set_window)
        const std::uint32_t nskins = rows_of(n), shown = std::min(nskins, kWindow);
        for (std::uint32_t i = 0; i < 10; ++i)
            ps2::st8(entry + 0x544u + i, i < shown ? (n.paints ? n.paints[i].skin : static_cast<std::uint8_t>(n.skin)) : 0);
        ps2::st8(entry + 0xE5u, static_cast<std::uint8_t>(shown));                                       // NumAvailableSkinNumbers
        ps2::st32(entry + 0x554u, static_cast<std::uint32_t>(n.paints ? n.default_skin : n.skin));      // DefaultSkinNumber
        ps2::st32(entry + 0x558u, 0);
        const std::uint32_t status = kStatus + index(n) * 0x20u;  // our CarStatus: unlocked, its skins, the dash when the model has one
        for (std::uint32_t i = 0; i < 0x18; i += 4) ps2::st32(status + i, 0);
        for (std::uint32_t k = 0; k < nskins; ++k) {
            const std::uint8_t skin = n.paints ? n.paints[k].skin : static_cast<std::uint8_t>(n.skin);
            // its skin row: a shipped row's paint (the HP row, or for a paint the row its finish comes from), its swatch
            const std::uint32_t row = kSkins + next_row++ * kSkinSize;
            const std::int32_t from_type = n.paints ? n.paints[k].from_type : n.row_from_type, from_skin = n.paints ? n.paints[k].from_skin : n.row_from_skin;
            for (std::uint32_t r = 0; r < num_skins; ++r) {
                const std::uint32_t at = skins + r * kSkinSize;
                if (static_cast<std::int32_t>(ps2::ld32(at)) == from_type && static_cast<std::int32_t>(ps2::ld32(at + 4)) == from_skin) {
                    copy(row, at, kSkinSize);
                    break;
                }
            }
            ps2::st32(row, static_cast<std::uint32_t>(n.type));
            ps2::st32(row + 4, skin);
            if (n.swatch) ps2::st32(row + 0x30u, hash(n.swatch));  // ColourSwatchHash
            if (n.paints) ps2::st32(row + 0x30u, hash(kPaintSwatch));  // (its colour: paint_swatches)
            const char pretty[] = "NFS Edition";  // PrettyName (+0x08, 32): the copied row's own colour name would show
            const char *name = n.paints ? n.paints[k].name : n.hp ? pretty : nullptr;
            if (name)
                for (std::uint32_t i = 0; i < 32; ++i) ps2::st8(row + 8u + i, i < std::strlen(name) ? static_cast<std::uint8_t>(name[i]) : 0);
            if (k < kWindow) ps2::st8(status + 0x4u + k, skin);
        }
        ps2::st32(status + 0x10u, shown);
        ps2::st32(status + 0x14u, ps2::ld8(entry + 0x80u) ? 1u : 0u);
    }
    // (the lead 2026-11-17: the 190 E's tach "numbers don't match") the HUD's tach: its needle runs 0 .. the car's own
    // Engine.MaxRPM over the dial (Player::RenderHud: RPM / MaxRPM; the red zone RedLineRPM / MaxRPM), but the dial picture
    // (<CarTypeName>_TACH, ChooseLoadableTextures) and its layout / sweep (HudInfo +0x4D0) are the model car's, printed for
    // the model car's MaxRPM (the Corvette's 7200 under the 190's 8100). Each new car takes the dial of the shipped car whose
    // MaxRPM is the nearest at or over its own (the model car's on a tie; none over: the highest): its HudInfo here, its
    // pictures in ChooseLoadableTextures and its MaxRPM while the HUD draws (render_hud) - the engine itself unchanged
    for (const NewCar &n : kNew) {
        const std::uint32_t entry = entry_of(n.type);
        const float own = ldf(entry + 0x2B8u);
        std::int32_t best = -1;
        float best_max = 0;
        for (std::int32_t t = 0; t < 49; ++t) {  // (the race cars and cops: 49 up are traffic, no HUD of their own)
            const float m = ldf(entry_of(t) + 0x2B8u);
            const bool fits = m >= own - 1.0f, best_fits = best >= 0 && best_max >= own - 1.0f;
            if (best < 0 || (fits && (!best_fits || m < best_max || (m == best_max && t == n.model))) || (!fits && !best_fits && m > best_max))
                best = t, best_max = m;
        }
        HudDial &d = g_dial[index(n)];
        d.type = n.type, d.donor = best, d.max_rpm = best_max;
        copy(entry + 0x4D0u, entry_of(best) + 0x4D0u, 0x50u);  // CarHudInfo: its dial's sweep, places (the speedo with it)
        if (static int told = 0; told++ < static_cast<int>(kCount))
            std::fprintf(stderr, "[cars] %s: the tach of car type %d (MaxRPM %.0f; its own %.0f)\n", n.what, best, best_max, own);
    }
    set_language();
    // the acceleration tables, made by the game's own code from our entries
    // (2026-11-18: AI racers in our cars - CalculateMaxAcceleration read 0xFFFFFFFC thousands of times a race) MakeAccelerationTable
    // fills a Table the game constructed (+0 data*, +4 n, +8 min, +0xC max, +0x10 scale, the values inline after it): it reads n
    // and data* and writes only the values, so ours (zeros: n 0, data 0) stayed empty. Each gets the game's car 0 table's header,
    // its data* aimed at its own values, before the game's code fills it.
    const std::uint32_t game_accel = game::TheCarTypeAccelerationTable, game_data = ps2::ld32(game_accel);
    for (const NewCar &n : kNew) {
        const std::uint32_t t = kAccel + index(n) * kAccelSize;
        copy(t, game_accel, 0x14u);
        // (never the game's own values: data* outside its entry -> ours inline after the header when they fit, else not made)
        const std::uint32_t data = game_data >= game_accel + 0x14u && game_data < game_accel + kAccelSize ? t + (game_data - game_accel)
                                   : ps2::ld32(game_accel + 4u) <= (kAccelSize - 0x14u) / 4u                ? t + 0x14u
                                                                                                             : 0u;
        ps2::st32(t, data);
        if (data) call(c, game::MakeAccelerationTable, {t, entry_of(n.type)});
    }
    if (static int told_accel = 0; told_accel++ < 2)
        std::fprintf(stderr, "[cars] the new cars' acceleration tables: the game's header (data at +0x%X, %u values)\n", game_data - game_accel, ps2::ld32(game_accel + 4u));
    ps2::st32(kArrayPtr, kCars);
    ps2::st32(kSkinPtr, kSkins);
    ps2::st32(kNumSkinsPtr, next_row);
    ps2::st32(kStamp, kLayout);
    // (H107, the lead 2026-11-17: the 7 classes E D2 D1 C2 C1 B A, "the game needs to recognise the pools") every car's own
    // CarClass (0 A .. 4 E: AI driving, opponent picks, record tables, the list's order) = its new class's letter (D2 / D1 -> D,
    // C2 / C1 -> C): the TS50 and CL55 E -> D, the Corvette, Viper and 911 Turbo B -> C ...; a car with none (cops, traffic,
    // cut) keeps its own. The seven themselves: car_classes.hpp
    int reclassed = 0;
    for (std::int32_t type = 0; type < static_cast<std::int32_t>(kNumGameCars) + static_cast<std::int32_t>(kMaxNew); ++type) {
        const std::uint32_t entry = entry_of(type);
        char name[33] = {};
        for (std::uint32_t i = 0; i < 32; ++i) name[i] = static_cast<char>(ps2::ld8(entry + i));
        if (!name[0]) continue;
        const char *cls = native::car_classes::of(type, name);
        if (!cls) continue;
        const std::uint8_t game_class = static_cast<std::uint8_t>(native::car_classes::game_class(cls) - 1);
        if (ps2::ld8(entry + 0xE6u) != game_class) ps2::st8(entry + 0xE6u, game_class), ++reclassed;
    }
    if (static int told_classes = 0; told_classes++ < 2) std::fprintf(stderr, "[cars] Modern mode: %d cars' own class set by the 7 classes\n", reclassed);
    static int told = 0;
    if (told++ < 2)
        std::fprintf(stderr, "[cars] Modern mode: car types 64-%d added (the 360 Spider, BMW M5 and BMW Z8 NFS Editions, the Porsche 911 GT3, the Pagani Zonda C12S and Race, the VW W12 Nardo, the BMW M3 GTR; tables at 0x%08X; skins %u + %u)\n",
                     kNew[kCount - 1].type, kCars, num_skins, next_row - num_skins);
}

void adopt_game_tables(ps2::Cpu &c) {
    const std::uint32_t array = ps2::ld32(kArrayPtr), skins = ps2::ld32(kSkinPtr);
    if (!array || !skins || array == kCars || skins == kSkins) return;
    g_game_array = array, g_game_skins = skins, g_game_num_skins = ps2::ld32(kNumSkinsPtr);
    build_tables(c);
}

// LoaderCarInfo(bChunk*): the game's chunk loader, asked for every chunk of a resource (it answers 1 for its own two:
// 0x34600 the cars, 0x34601 the skins). After it has set one of its tables, our copies are made again from the game's.
bool loader_car_info(ps2::Cpu &c) {
    if (g_reentry_loader || !on()) return false;
    const std::uint32_t id = ps2::ld32(arg(c, 4));  // bChunk::ID
    if (id != kCarChunk && id != kSkinChunk) return false;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_loader = true;
        ps2::call(c, game::LoaderCarInfo, 32);
        g_reentry_loader = false;
    }
    c.r[31] = ra;
    const ps2::Reg128 result = c.r[2];
    if (id == kCarChunk) g_game_array = ps2::ld32(kArrayPtr);
    else g_game_skins = ps2::ld32(kSkinPtr), g_game_num_skins = ps2::ld32(kNumSkinsPtr);
    build_tables(c);  // once both are known; each later load of either chunk makes the copies again from the game's
    c.r[2] = result;
    return true;
}

// UnloaderCarInfo(bChunk*): asked for every chunk too; for the cars / skins chunk, the game's pointer back first (its
// code then clears it), and that table forgotten
bool unloader_car_info(ps2::Cpu &c) {
    if (!on()) return false;
    const std::uint32_t id = ps2::ld32(arg(c, 4));
    if (id == kCarChunk && g_game_array) {
        if (ps2::ld32(kArrayPtr) == kCars) ps2::st32(kArrayPtr, g_game_array);
        g_game_array = 0;
    } else if (id == kSkinChunk && g_game_skins) {
        if (ps2::ld32(kSkinPtr) == kSkins) ps2::st32(kSkinPtr, g_game_skins), ps2::st32(kNumSkinsPtr, g_game_num_skins);
        g_game_skins = 0;
    }
    return false;
}

// InitCarInfo(void): the game's (pLanguageInfo for 0..63), then the new cars'
bool init_car_info(ps2::Cpu &c) {
    if (!tables_in(c)) return false;
    static bool reentry = false;
    if (reentry) return false;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::InitCarInfo, 32);
        reentry = false;
    }
    c.r[31] = ra;
    set_language();
    return true;
}

// GetAccelerationTable(CarType): a new car's own table
bool get_acceleration_table(ps2::Cpu &c) {
    if (!tables_in(c)) return false;
    const NewCar *n = find(static_cast<std::int32_t>(arg(c, 4)));
    if (!n) return false;
    returns(c, kAccel + index(*n) * kAccelSize);
    return true;
}

// FrontendPlayerInfo::GetCarStatus(this, CarType)
bool get_car_status(ps2::Cpu &c) {
    // (the lead 2026-12-13, the event editor's rewards) any car, the game's or ours, that the events file makes a reward and
    // that is not earned: eCAR_LOCKED_FULLY_VISIBLE
    if (native::unlock_all::car_locked_by_file(c, arg(c, 5))) {
        returns(c, 1);
        return true;
    }
    if (!tables_in(c)) return false;
    const NewCar *n = find(static_cast<std::int32_t>(arg(c, 5)));
    if (!n) return false;
    returns(c, ps2::ld32(kStatus + index(*n) * 0x20u));
    return true;
}

// FrontendPlayerInfo::SetCarAvailability(this, eCarStatus, CarType, int skin, bool dash): the new cars are always available
bool set_car_availability(ps2::Cpu &c) { return tables_in(c) && find(static_cast<std::int32_t>(arg(c, 6))); }

// (H79) the paint chosen for a car with paints: kept here and in a small file beside the memory card (<card>.newcars, one
// "type skin" line each), never in Fred (the card keeps the car as its model car in its NFS skin)
std::uint8_t g_selected[kCount] = {};
bool g_selected_loaded = false;

bool has_skin(const NewCar &n, std::uint32_t skin) {
    for (std::uint32_t k = 0; k < n.num_paints; ++k)
        if (n.paints[k].skin == skin) return true;
    return false;
}

void load_selection() {
    if (g_selected_loaded) return;
    g_selected_loaded = true;
    const auto b = native::save_file::saved("PNTS", ".newcars");
    if (!b) return;
    // (H81) "v2" first: the car's own skin numbers (before it, car 67's numbers were the 911 Turbo's: not read)
    std::istringstream f(std::string(b->begin(), b->end()));
    std::string version;
    if (!(f >> version) || version != "v2") return;
    int type = 0, skin = 0;
    while (f >> type >> skin)
        if (const NewCar *n = find(type); n && n->paints && has_skin(*n, static_cast<std::uint32_t>(skin))) g_selected[index(*n)] = static_cast<std::uint8_t>(skin);
}

// (H161) kept when the game saves (save_file.hpp)
const bool g_paints_saved = native::save_file::feature("PNTS", []() -> std::optional<native::save_file::Bytes> {
    load_selection();
    std::string t = "v2\n";
    for (const NewCar &n : kNew)
        if (n.paints && g_selected[index(n)]) t += std::to_string(n.type) + " " + std::to_string(g_selected[index(n)]) + "\n";
    return native::save_file::Bytes(t.begin(), t.end());
}, [] { std::fill(std::begin(g_selected), std::end(g_selected), std::uint8_t{0}), g_selected_loaded = false; });

std::uint32_t selected_skin(const NewCar &n) {
    if (!n.paints) return static_cast<std::uint32_t>(n.skin);
    load_selection();
    const std::uint8_t s = g_selected[index(n)];
    return s && has_skin(n, s) ? s : n.default_skin;
}

// (H81) the car select's window over a car's paints (more than 10): which 10 its CarStatus aSkins holds now (read from the
// CarStatus itself, so a loaded state's is right too). The CarStatus is the car's (ours, shared by both players' car selects)
int paint_index(const NewCar &n, std::uint32_t skin) {
    for (std::uint32_t k = 0; k < n.num_paints; ++k)
        if (n.paints[k].skin == skin) return static_cast<int>(k);
    return -1;
}

std::uint32_t window_start(const NewCar &n) {
    const int k = paint_index(n, ps2::ld8(kStatus + index(n) * 0x20u + 0x4u));
    return k > 0 && static_cast<std::uint32_t>(k) + kWindow <= n.num_paints ? static_cast<std::uint32_t>(k) : 0u;
}

void set_window(const NewCar &n, std::uint32_t start) {
    if (!n.paints || n.num_paints <= kWindow) return;
    start = std::min(start, n.num_paints - kWindow);
    const std::uint32_t status = kStatus + index(n) * 0x20u;
    for (std::uint32_t i = 0; i < kWindow; ++i) ps2::st8(status + 0x4u + i, n.paints[start + i].skin);
}

// the window moved (only as far as needed) so that paint k is in it
void show_paint(const NewCar &n, std::uint32_t k) {
    if (!n.paints || n.num_paints <= kWindow) return;
    std::uint32_t start = window_start(n);
    if (k < start) start = k;
    else if (k >= start + kWindow) start = k - kWindow + 1;
    set_window(n, start);
}

// (the lead 2026-12-15: "the championship event cars dont have a skin") every driver of the race set up (FrontendDatabase::
// SetupCarsForRace, after the game's: frontend4.cpp) whose car is one of ours with a skin it does not have gets its default
// paint. Event games' opponents come as EventOpponent {car, skin 0, skill} (events.cpp: the creator's and the disc's own
// form) - 0 is no paint of ours, and the car was drawn with whatever texture sat where its skin's would be (boot 7's and
// the lead's R1's "psychedelic" AI cars). Any other way a field is made (challenges, debug races) passes here too.
// TheRaceParameters: pDriverInfoTable +0x304, NumDriverInfo +0x308; DriverInfo 0x18, CurrentRideInfo +0xC (Type +0xC,
// SkinNumber +0x11). Our cars exist in Modern only, so Original never changes.
void race_skins() {
    const std::uint32_t table = ps2::ld32(game::TheRaceParameters + 0x304u);
    const std::int32_t count = static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters + 0x308u));
    if (!table || count <= 0 || count > 64) return;
    for (std::int32_t d = 0; d < count; ++d) {
        const std::uint32_t at = table + static_cast<std::uint32_t>(d) * 0x18u;
        const std::int32_t type = static_cast<std::int32_t>(ps2::ld32(at + 0xCu));
        const std::uint32_t skin = ps2::ld8(at + 0x11u);
        const NewCar *n = find(type);
        // (a car of ours with paints: one of them; with one skin of its own: that one; the game's cars: skin 0 is none - skins
        // count from 1 - so its CarTypeInfo's DefaultSkinNumber +0x554, else 1. All the event's AI had 0, the game's cars too:
        // the lead's R1 of 2026-12-15, drivers 1..7)
        std::uint32_t good = skin;
        if (n) {
            good = n->paints ? (has_skin(*n, skin) ? skin : n->default_skin) : n->skin;
        } else if (skin == 0 && type >= 0 && type < static_cast<std::int32_t>(kNumGameCars)) {
            const std::uint32_t d = ps2::ld32(entry_of(type) + 0x554u);
            good = d >= 1 && d < 32 ? d : 1;
        }
        std::fprintf(stderr, "[cars] race driver %d: car %d%s%s, skin %u%s\n", d, type, n ? " " : "", n ? n->what : "", skin,
                     good != skin ? (" - not one it has: skin " + std::to_string(good)).c_str() : "");
        if (good != skin) ps2::st8(at + 0x11u, static_cast<std::uint8_t>(good));
    }
}

// FrontendPlayerInfo::BuildRideInfo(this, RideInfo*, CarType, uint skin, int use_dash): a new car written as its model car
// with its NFS skin
bool build_ride_info(ps2::Cpu &c) {
    if (!tables_in(c)) return false;
    const NewCar *n = find(static_cast<std::int32_t>(arg(c, 6)));
    if (!n) return false;
    const std::uint32_t ri = arg(c, 5);
    if (n->paints && has_skin(*n, arg(c, 7)) && g_selected[index(*n)] != arg(c, 7)) {  // (H79) the paint chosen: kept here
        load_selection();
        g_selected[index(*n)] = static_cast<std::uint8_t>(arg(c, 7));
        std::fprintf(stderr, "[cars] %s: paint skin %u chosen\n", n->what, arg(c, 7));
    }
    const bool dash = arg(c, 8) != 0 && ps2::ld8(entry_of(n->type) + 0x80u) != 0;  // DashGeometryFilename
    ps2::st32(ri, static_cast<std::uint32_t>(fred_type(*n)));
    ps2::st8(ri + 4, 0);                                     // InstanceIndex
    ps2::st8(ri + 5, static_cast<std::uint8_t>(fred_skin(*n)));  // SkinNumber
    ps2::st8(ri + 6, dash ? 1 : 0);                          // HasDash
    ps2::st8(ri + 7, 0);                                     // CanBeVertexDamaged
    return true;
}

// FrontendPlayerInfo::GetSelectedRideInfo(this, GameTypes): Fred's {model car, its NFS skin} read as the new car (a native
// RideInfo)
// the added cars that were cut (cut_cars.inc): a save that had one selected holds the CarType and skin that stood for it, a skin the game never offers
struct CutCar {
    std::int32_t type, fred_type, fred_skin, model;
    const char *id, *rim;
};
constexpr CutCar kCutCars[] = {
#include "cut_cars.inc"  // (ours, not a disc table: published, unlike roster/)
};

bool get_selected_ride_info(ps2::Cpu &c) {
    if (!tables_in(c)) return false;
    const std::uint32_t self = arg(c, 4), game_type = arg(c, 5);
    if (game_type >= 11) return false;
    const std::uint32_t ri = self + 0x674u + game_type * 8u;  // RideInfoByGameMode (+0x674, both builds: the game's this + 0x674 + type * 8)
    const std::int32_t type = static_cast<std::int32_t>(ps2::ld32(ri));
    const std::uint8_t skin = ps2::ld8(ri + 5);
    for (const NewCar &n : kNew) {
        if (fred_type(n) != type || fred_skin(n) != skin) continue;
        const std::uint32_t mine = kRides + ((self - (game::Fred + 0x10738u)) / 0x6D0u & 1u) * 8u;  // one per player (Fred.FrontendPlayers[2], 0x6D0 each)
        copy(mine, ri, 8);
        ps2::st32(mine, static_cast<std::uint32_t>(n.type));
        ps2::st8(mine + 5, static_cast<std::uint8_t>(selected_skin(n)));  // (H79) its chosen paint
        returns(c, mine);
        return true;
    }
    for (const CutCar &cut : kCutCars) {  // the game's car it was made on, in its first colour, from now on in the save too
        if (cut.fred_type != type || cut.fred_skin != skin) continue;
        const std::uint32_t first = ps2::ld32(entry_of(cut.model) + 0x554u);  // CarTypeInfo DefaultSkinNumber
        ps2::st32(ri, static_cast<std::uint32_t>(cut.model));
        ps2::st8(ri + 5, static_cast<std::uint8_t>(first >= 1 && first < 32 ? first : 1u));
        std::fprintf(stderr, "[cars] the save's car %d in skin %u was a cut car (%d): car %d now\n", type, skin, cut.type, cut.model);
        break;
    }
    return false;
}

// EventInfo::SetSelectedCar(this, int car, int skin, int dash): an event's car (kept on the card) is the model car
bool event_set_selected_car(ps2::Cpu &c) {
    if (!tables_in(c)) return false;
    const NewCar *n = find(static_cast<std::int32_t>(arg(c, 5)));
    if (!n) return false;
    c.r[5].sd[0] = fred_type(*n);
    c.r[6].sd[0] = fred_skin(*n);
    return false;
}

// CarSelector::UpdateThumbnails(this): before the game's, each new car's object shows its model car's picture
// (M-91) each class's carousel tile frame colour (update_thumbnails reads them from NFS's own tiles; 0 not yet)
std::uint32_t g_class_colour[5] = {};
std::int32_t g_cloak_car[5][64] = {};  // (H107) the car on THUMBNAIL_CLOAK_<n> (update_thumbnails, each frame); (H109) [0] one screen, [1 + n] player n's of the 4-way select
// (H107) a car's tile frame colour (0xFFRRGGBB) by its class of the seven (car_classes.hpp kBorder; the lead's colours); 0 none
std::uint32_t class_border(std::int32_t car_type) {
    const int i = native::car_classes::index_of(native::car_classes::of(car_type, nullptr));
    return i < 0 ? 0u : 0xFF000000u | native::car_classes::kBorder[i];
}
// (M-91) NFS's makers: their badge is their car's carousel object's picture (kept: the lead)
struct NfsMaker { const char *maker, *object; };
constexpr NfsMaker kNfsMakers[] = {
    {"chevrolet", "THUMBNAIL_CORVETTE"}, {"dodge", "THUMBNAIL_VIPERGTS"}, {"mercedes", "THUMBNAIL_CLK_GTR"},
    {"lotus", "THUMBNAIL_ELISE"}, {"jaguar", "THUMBNAIL_JAGUAR"}, {"bmw", "THUMBNAIL_BMWM5"}, {"porsche", "THUMBNAIL_911TURBO"},
    {"ferrari", "THUMBNAIL_F50"}, {"lamborghini", "THUMBNAIL_DIABLO"}, {"mclaren", "THUMBNAIL_MCLAREN"},
    {"ford", "THUMBNAIL_TS50"}, {"aston", "THUMBNAIL_VANQUISH"}, {"opel", "THUMBNAIL_OPEL"}, {"vauxhall", "THUMBNAIL_VAUXHALL"},
    {"holden", "THUMBNAIL_HOLDEN"},
};
// a car name's maker key (its first word, lower case, without "'" and from "-" on)
std::string maker_of(const char *name) {
    std::string maker;
    for (const char *k = name; k && *k && *k != ' ' && *k != '-'; ++k)
        if (*k != '\'') maker += static_cast<char>(std::tolower(static_cast<unsigned char>(*k)));
    return maker;
}

bool update_thumbnails_impl(ps2::Cpu &c);
bool g_thumbs_inside = false;           // (our own call of the game's UpdateThumbnails)
std::vector<std::uint32_t> g_cloaked;   // the cloaked cars' CarStatus, shown as visible ones while the game's runs
// (H109) players 3 / 4's selectors: ours first (their pictures), then the game's laid out as player 1 / 2's (frontend4.cpp)
bool update_thumbnails(ps2::Cpu &c) {
    static bool reentry = false;
    if (reentry) return false;
    if (update_thumbnails_impl(c)) return true;
    if (!native::frontend4::laid_out_as_other(arg(c, 4))) return false;
    reentry = true;
    native::frontend4::call_laid_out(c, game::CarSelector_UpdateThumbnails);
    reentry = false;
    return true;
}

bool update_thumbnails_impl(ps2::Cpu &c) {
    if (g_thumbs_inside) return false;  // (our own call of the game's, below)
    g_cloaked.clear();
    native::customize::help();  // (2026-12-24) the Help panel's Rims line
    if (native::customize::active(arg(c, 4))) {  // (H83) a Customize list is up: the game's strip, then the list over it
        static bool reentry = false;
        if (reentry) return false;
        const std::uint32_t self = arg(c, 4);  // (a0 is not kept by the game's call: step A's fix read it back after, drew nothing)
        const ps2::Reg128 ra = c.r[31];
        {
            ps2::NoUnwind hold;
            reentry = true;
            native::frontend4::call_laid_out(c, game::CarSelector_UpdateThumbnails);  // (H109: ra kept there too)
            reentry = false;
        }
        c.r[31] = ra;
        native::hud_layout::set_object_pictures({});  // (the cars' thumbnails are away under the list)
        native::customize::draw(c, self);
        return true;
    }
    if (!tables_in(c)) return false;
    const std::uint32_t screen = ps2::ld32(arg(c, 4) + 0x20u);  // CarSelector::ScreenHash (both builds)
    // (M-91) the spare objects THUMBNAIL_CLOAK_0..24 go to the new cars near the screen, every frame: a car's ThumbnailHash
    // (VisibleCar +0x18) is the object the game's UpdateThumbnails shows at x = the strip's slide (ThumbnailHorizCubic.Val,
    // +0x14C) + its CarIndex (+0x1C) x 39; a car outside the window gets an object that does not exist (nothing drawn).
    // The game hides 0..24 first and shows only the ones a car names (a Customize list uses 0..7 and hides the cars' own)
    constexpr int kCloaks = 25;
    constexpr float kStrip = 39.0f;
    const std::uint32_t self = arg(c, 4), head = self + 0xCu;
    const float slide = std::floor(ldf(self + 0x14Cu));
    const int first = static_cast<int>(std::ceil((-2.0f * kStrip - slide) / kStrip));  // two slots left of the screen's edge
    int used = 0;
    char name[32];
    // (M-91, the lead: GT4's maker badges for the cars that had NFS's logo) a car whose picture is NFS's logo and whose
    // maker GT4 has a badge for (exports/gt4/badges/<maker>.rgba, scripts/gt4_badges.py; the maker: its full name's first
    // word, lower case, without "'" and from "-" on) gets a spare object like the others, and the renderer draws the badge
    // on that object's quad instead of its texture (hud_layout::set_object_pictures: the game's own place, size, fades and
    // 16:9 layout; the first try drew it over the picture at a place worked out here: misplaced at 16:9, the lead's R1s)
    // A maker NFS has keeps NFS's own badge (the lead: "do not replace the manufacturer's logo that's already in the game"):
    // its car's carousel object's picture (kNfsMakers)
    static std::vector<std::string> files(std::size(kNew));
    static std::vector<const char *> pictures(std::size(kNew), nullptr);  // the picture it shows (an NFS maker's object, or its own)
    const auto badge = [](const NewCar &n) -> const std::string * {
        static std::vector<char> looked(std::size(kNew), 0);
        const std::size_t i = static_cast<std::size_t>(&n - kNew);
        if (!looked[i]) {
            looked[i] = 1;
            pictures[i] = n.picture;
            if (n.name && std::strcmp(n.picture, "tex:LOGO_NFS") == 0) {
                const std::string maker = maker_of(n.name);
                bool nfs = false;
                for (const NfsMaker &m : kNfsMakers)
                    if (maker == m.maker) pictures[i] = m.object, nfs = true;
                if (nfs) {
                    std::fprintf(stderr, "[cars] car select: %s shows NFS's %s badge (%s)\n", n.what, maker.c_str(), pictures[i]);
                    return nullptr;
                }
                const std::string file = native::paths::exports() + "gt4/badges/" + maker + ".rgba";
                if (std::FILE *f = std::fopen(file.c_str(), "rb")) std::fclose(f), files[i] = file;
                else std::fprintf(stderr, "[cars] car select: no GT4 badge %s for %s (NFS's logo then)\n", file.c_str(), n.what);
            }
        }
        return files[i].empty() ? nullptr : &files[i];
    };
    std::map<std::string, native::hud_layout::ObjectPicture> badges;  // object -> badge file, class frame colour
    // (the lead: "class specific borders") each class's frame colour, read once from an NFS car's own tile of that class
    // (CarTypeInfo +0xE6 CarClass 0 A .. 4 E; its thumbnail object's texture, decoded: the first drawn texel from the left
    // in the middle row is the border)
    std::uint32_t (&class_colour)[5] = g_class_colour;
    static int tries = 0;  // (each frame until every class has one, for 2 s: a texture pack may still be coming in)
    if (tries < 120 && !(class_colour[0] && class_colour[1] && class_colour[2] && class_colour[3] && class_colour[4])) {
        ++tries;
        std::uint32_t at_node = ps2::ld32(head);
        for (int k = 0; at_node && at_node != head && k < 256; at_node = ps2::ld32(at_node), ++k) {
            const std::int32_t type = static_cast<std::int32_t>(ps2::ld32(at_node + 0xCu));
            if (type < 0 || type >= 64) continue;
            const std::uint32_t cls = ps2::ld8(entry_of(type) + 0xE6u);
            if (cls >= 5 || class_colour[cls]) continue;
            const std::uint32_t chunk = call(c, game::FindFlailerObject_ByType, {screen, ps2::ld32(at_node + 0x18u), 2u});
            const std::uint32_t info = chunk ? call(c, game::GetTextureInfo, {ps2::ld32(chunk + 0x50u), 0u, 0u}) : 0u;
            native::DecodedTexture t;
            if (!info || !native::decode_texture(guest::TextureInfo{info}, t) || t.width < 4 || t.height < 4) continue;
            const int y = t.height / 2;
            for (int x = 0; x < t.width / 3; ++x) {
                const std::uint8_t *q = &t.rgba[(static_cast<std::size_t>(y) * t.width + x) * 4];
                if (q[3] < 128) continue;
                class_colour[cls] = 0xFF000000u | static_cast<std::uint32_t>(q[0]) << 16 | static_cast<std::uint32_t>(q[1]) << 8 | q[2];
                std::fprintf(stderr, "[cars] car select: class %c's tile frame %06X (from car %d's tile, %dx%d, x %d)\n", 'A' + cls,
                             class_colour[cls] & 0xFFFFFFu, type, t.width, t.height, x);
                break;
            }
        }
    }
    {
        // (H95) the GT bodies round the cursor (CarIndex +-4, the current first) read ahead on gt3_body's loader thread
        const std::uint32_t current = ps2::ld32(self);
        const int cur = current ? static_cast<int>(ps2::ld32(current + 0x1Cu)) : 0;
        std::vector<std::int32_t> near;
        if (current) near.push_back(static_cast<std::int32_t>(ps2::ld32(current + 0xCu)));
        for (int d = 1; d <= 4; ++d)
            for (std::uint32_t at_node = ps2::ld32(head), k = 0; at_node && at_node != head && k < 256; at_node = ps2::ld32(at_node), ++k) {
                const int at = static_cast<int>(ps2::ld32(at_node + 0x1Cu));
                if ((at == cur + d || at == cur - d) && ps2::ld32(at_node + 0xCu) >= 64) near.push_back(static_cast<std::int32_t>(ps2::ld32(at_node + 0xCu)));
            }
        native::gt3_body::prefetch(near);
    }
    // (2026-12-24, the release earns its unlocks: the lead's R1s - the game's "?" cars showed our badges, gaps, badges jumping) the
    // game gives the spare objects THUMBNAIL_CLOAK_0.. to its cloaked locked cars (CarUnlocked 0, eCAR_LOCKED_CLOAKED: its "?"
    // picture, the objects' own texture) in list order, ours took them from 0 too and painted them. Now every car near the
    // screen that shows a picture of ours or the "?" gets its object here - a locked car (the game's cloaked ones and ours) the
    // "?" (the objects' texture as first seen), an unlocked car of ours its badge - and while the game's UpdateThumbnails runs
    // its cloaked cars count as visible ones (status 1, given back after), so it shows the objects named here and hands out none
    static std::uint32_t question = 0;
    if (!question)
        if (const std::uint32_t q = call(c, game::FindFlailerObject_ByType, {screen, hash("THUMBNAIL_CLOAK_0"), 2u})) question = ps2::ld32(q + 0x50u);
    std::uint32_t node = ps2::ld32(head);
    for (int k = 0; node && node != head && k < 256; node = ps2::ld32(node), ++k) {
        const NewCar *n = find(static_cast<std::int32_t>(ps2::ld32(node + 0xCu)));
        const std::uint32_t status_at = ps2::ld32(node + 8u);
        const bool cloaked = !ps2::ld32(node + 0x10u) && status_at && ps2::ld32(status_at) == 4u;  // CarUnlocked 0, eCAR_LOCKED_CLOAKED
        if (!n && !cloaked) continue;
        const int at = static_cast<int>(ps2::ld32(node + 0x1Cu));
        if (at < first || at >= first + kCloaks || used >= kCloaks) {
            std::snprintf(name, sizeof name, "THUMBNAIL_NONE_%u", ps2::ld32(node + 0xCu));
            ps2::st32(node + 0x18u, hash(name));
            if (cloaked) g_cloaked.push_back(status_at);
            continue;
        }
        if (cloaked) {  // the "?"
            g_cloaked.push_back(status_at);
            std::snprintf(name, sizeof name, "THUMBNAIL_CLOAK_%d", used++);
            const std::uint32_t object = hash(name);
            ps2::st32(node + 0x18u, object);
            const std::uint32_t to = call(c, game::FindFlailerObject_ByType, {screen, object, 2u});
            if (to && question && ps2::ld32(to + 0x50u) != question) call(c, game::FlailerChangeTexture, {screen, object, question});
            continue;
        }
        const std::string *own = badge(*n);
        if (used < 64) g_cloak_car[1 + native::hud4::player_of_screen(screen)][used] = n->type;  // (H107: its tile's frame colour)
        std::snprintf(name, sizeof name, "THUMBNAIL_CLOAK_%d", used++);
        const std::uint32_t object = hash(name);
        ps2::st32(node + 0x18u, object);
        if (own) badges[name] = {*own, class_border(n->type), true};
        const char *pic = pictures[static_cast<std::size_t>(n - kNew)];
        const bool tex = std::strncmp(pic, "tex:", 4) == 0;
        const std::uint32_t from = tex ? 0 : call(c, game::FindFlailerObject_ByType, {screen, hash(pic), 2u});  // FLAILER_TYPE_BITMAP
        const std::uint32_t to = call(c, game::FindFlailerObject_ByType, {screen, object, 2u});
        if ((!from && !tex) || !to) continue;
        const std::uint32_t texture = tex ? hash(pic + 4) : ps2::ld32(from + 0x50u);  // FlailerBitmapChunk::TextureHash
        if (texture && ps2::ld32(to + 0x50u) != texture) call(c, game::FlailerChangeTexture, {screen, object, texture});
    }
    {
        static int told = 0;
        if (told++ < 2) std::fprintf(stderr, "[cars] car select: %d spare thumbnails (%zu with GT4 badges) on the new cars from slot %d (slide %.0f)\n",
                                     used, badges.size(), first, slide);
    }
    // (H109) the 4-way car select: each selector's badges its own (the lead's F9 2026-12-18: one shared map gave the top
    // quarters the last selector's - NFS's placeholder logo, badges of other cars at other sizes)
    if (const int who = native::hud4::player_of_screen(screen); who >= 0)
        native::hud_layout::set_player_object_pictures(who, std::move(badges));
    else
        native::hud_layout::set_object_pictures(std::move(badges));
    // (car 68) a car whose picture is a texture shows it at the top too, in the car logo (CarSelector::SetLogo set its
    // model car's: CARLOGO_<CarTypeName>)
    const std::uint32_t shown = ps2::ld32(arg(c, 4));
    native::hud_layout::set_player_picture(native::hud4::player_of_screen(screen), "#B270D4A5", {});  // (H109; set again below)
    if (const NewCar *n = shown ? find(static_cast<std::int32_t>(ps2::ld32(shown + 0xCu))) : nullptr;
        n && ps2::ld32(shown + 0x10u) && (n->name_logo || std::strncmp(n->picture, "tex:", 4) == 0)) {  // (its own name logo, whatever its carousel picture; none on a locked car: the game hides the name)
        constexpr std::uint32_t kLogoObject = 0xB270D4A5u;  // the car logo at the top (SetLogo's)
        const std::uint32_t logo = call(c, game::FindFlailerObject_ByType, {screen, kLogoObject, 2u});
        const int who = native::hud4::player_of_screen(screen);
        if (n->name_logo && logo && who >= 0) {
            // (H109) the 4-way car select: on that player's logo object (the picture follows its screen's half-size fit; the
            // overlay below is one picture in the whole screen's place)
            native::hud_layout::set_player_picture(who, "#B270D4A5", {native::paths::exports() + n->name_logo, 0u, false, true});
            call(c, game::FlailerSetVisibility, {screen, kLogoObject, 1u});
        } else if (n->name_logo && logo) {
            // its own name logo in the logo's place: the object hidden, the picture drawn over its rectangle (its top left
            // through FlailerGetTopLeftPosition(int), its size the object's)
            constexpr std::uint32_t kXY = native::modern_memory::kScratch + 0xF80u;
            call(c, game::FlailerGetTopLeftPosition_int, {screen, kLogoObject, kXY, kXY + 4u});
            const float x = static_cast<float>(static_cast<std::int32_t>(ps2::ld32(kXY))), y = static_cast<float>(static_cast<std::int32_t>(ps2::ld32(kXY + 4u)));
            const float w = static_cast<float>(static_cast<std::int32_t>(call(c, game::FlailerGetWidth, {screen, kLogoObject})));
            const float h = static_cast<float>(static_cast<std::int32_t>(call(c, game::FlailerGetHeight, {screen, kLogoObject})));
            call(c, game::FlailerSetVisibility, {screen, kLogoObject, 0u});
            static const std::string exports = native::paths::exports();
            // (the lead's R1s 2026-11-10 23:54, the F50's logo beside the Zonda's) the front end's x are 640 wide and the
            // picture 512 (x 0.8: the swatch column at 0x24B shows at ~470), and NFS's logo textures sit at the left of a
            // wide box (582 x 55 here): the picture left-aligned 16 in, the box's full height (the lead: the first size, this place)
            native::hud_label::set_picture(exports + n->name_logo, x * 0.8f + 16.0f, y, w * 0.8f, h);
            static int told = 0;
            if (told++ < 2) std::fprintf(stderr, "[cars] car select: %s's own name logo %s at %.0f, %.0f (%.0f x %.0f)\n", n->what, n->name_logo, x, y, w, h);
        } else if (logo && ps2::ld32(logo + 0x50u) != hash(n->picture + 4)) {
            call(c, game::FlailerChangeTexture, {screen, kLogoObject, hash(n->picture + 4)});
        }
    }
    // (H-COPS) a police car of ours: its model car's name logo with EA's police treatment (the gold line and the star;
    // scripts/cop_skin.py logo -> export/cop_skins/<CAR>_COP_LOGO.rgba) on a texture name of its own, drawn on the logo
    // object as the model car's logo is (hud_layout::set_texture_picture; SetLogo set CARLOGO_<CarTypeName>)
    if (const std::uint32_t shown_car = ps2::ld32(arg(c, 4)))
        if (const NewCar *n = find(static_cast<std::int32_t>(ps2::ld32(shown_car + 0xCu))); n && n->cop_like >= 0) {
            constexpr std::uint32_t kLogoObject = 0xB270D4A5u;
            const std::string stock = std::string("CARLOGO_") + n->type_name;
            const std::uint32_t police = hash((stock + "_POLICE").c_str());
            static std::uint32_t set = 0;
            if (set != police) {
                const char *dir = std::getenv("NFS_COP_SKIN_DIR");
                const std::string file = std::string(dir && *dir ? dir : native::paths::data("export/cop_skins")) + "/" + n->type_name + "_COP_LOGO.rgba";
                if (std::filesystem::exists(file)) {
                    native::hud_layout::set_texture_picture(police, {std::filesystem::absolute(file).string()}, hash(stock.c_str()));
                    set = police;
                } else if (static int told = 0; told++ < 1) {
                    std::fprintf(stderr, "[cars] car select: %s not there (scripts/cop_skin.py): %s keeps its model car's logo\n", file.c_str(), n->what);
                }
            }
            if (const std::uint32_t logo = call(c, game::FindFlailerObject_ByType, {screen, kLogoObject, 2u}); set == police && logo && ps2::ld32(logo + 0x50u) != police)
                call(c, game::FlailerChangeTexture, {screen, kLogoObject, police});
        }
    // the game's UpdateThumbnails places them; its cloaked cars as visible ones for it (above), given back
    if (g_cloaked.empty()) return false;
    for (const std::uint32_t st : g_cloaked) ps2::st32(st, 1u);
    {
        const ps2::Reg128 ra = c.r[31];
        ps2::NoUnwind hold;
        g_thumbs_inside = true;
        native::frontend4::call_laid_out(c, game::CarSelector_UpdateThumbnails);
        g_thumbs_inside = false;
        c.r[31] = ra;
    }
    for (const std::uint32_t st : g_cloaked) ps2::st32(st, 4u);
    g_cloaked.clear();
    return true;
}

// (2026-11-26) the car select's order for the in-race car changer (car_changer.cpp): the list walked after the game's sort
// and our left_of moves (VisibleCar +0 Next, +0xC eCarType), each car's full name (its CarLanguageInfo +0x558 FullName
// through GetTranslatedString); kept beside the memory card as "<type>\t<name>" lines
std::vector<CarChoice> g_order;
void read_order();

void record_order(ps2::Cpu &c, std::uint32_t head) {
    std::vector<CarChoice> list;
    const std::uint32_t array = ps2::ld32(kArrayPtr);
    std::uint32_t at = ps2::ld32(head);
    for (std::uint32_t k = 0; at && at != head && k < 256; at = ps2::ld32(at), ++k) {
        const std::int32_t type = static_cast<std::int32_t>(ps2::ld32(at + 0xCu));
        const std::uint32_t lang = array ? ps2::ld32(array + static_cast<std::uint32_t>(type) * kInfoSize + 0x558u) : 0u;
        const std::uint32_t text = lang ? call(c, game::GetTranslatedString, {ps2::ld32(lang + game::CarLanguageInfo_FullName)}) : 0u;
        std::string name;
        for (std::uint32_t i = 0; text && i < 63; ++i) {
            const char ch = static_cast<char>(ps2::ld8(text + i));
            if (!ch) break;
            name += ch;
        }
        if (name.empty()) for (std::uint32_t i = 0; i < 32 && ps2::ld8(array + static_cast<std::uint32_t>(type) * kInfoSize + i); ++i)
            name += static_cast<char>(ps2::ld8(array + static_cast<std::uint32_t>(type) * kInfoSize + i));
        list.push_back({type, name});
    }
    if (list.empty()) return;
    g_order = list;
}
void read_order() {
    const auto b = native::save_file::saved("ORDR", ".carorder");
    if (!b) return;
    std::istringstream in(std::string(b->begin(), b->end()));
    for (std::string line; std::getline(in, line);)
        if (const std::size_t tab = line.find('\t'); tab != std::string::npos)
            g_order.push_back({std::atoi(line.substr(0, tab).c_str()), line.substr(tab + 1)});
}
const bool g_order_saved = native::save_file::feature("ORDR", []() -> std::optional<native::save_file::Bytes> {
    if (g_order.empty()) return std::nullopt;
    std::string t;
    for (const CarChoice &e : g_order) t += std::to_string(e.type) + "\t" + e.name + "\n";
    return native::save_file::Bytes(t.begin(), t.end());
}, [] {});  // (the list is the game's of today: a loaded save does not change it)

}  // namespace

const std::vector<CarChoice> &car_select_order() {
    if (g_order.empty()) read_order();
    return g_order;
}

namespace {

std::vector<std::uint32_t> g_event_logos;  // an event of more than 8 cars: all its logos (else empty)
std::size_t g_event_logo_at = 0;           // the one shown
std::uint32_t g_event_logo_self = 0;
// tCarLogoAnimation::SetEvent(this, EventInfo *) (the lead 2026-12-19): the faint logo behind the event tree fades through the
// logos of the event's first 8 cars, CARLOGO_<CarTypeName> each - for a car of ours its model car's (the GT90: "McLaren F1").
// After the game's: our cars' entries (SwappableTextures +0x8, nTextures +0x28) are texture names of our own, drawn as the
// car's own name logo on the logo object (hud_layout::set_texture_picture: its place and fade stay the game's; the model
// car's texture, which SetEvent asked the front end to load, stands in for the size)
bool event_logos(ps2::Cpu &c) {
    static bool reentry = false;
    if (reentry || !on() || !tables_in(c)) return false;
    const std::uint32_t self = arg(c, 4), event = arg(c, 5);
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::tCarLogoAnimation_SetEvent, 32);
        reentry = false;
    }
    c.r[31] = ra;
    constexpr std::uint32_t kLogo = 0xC6398C48u;  // the logo object (the game's -0x39C673B8)
    const std::uint32_t count = std::min<std::uint32_t>(ps2::ld32(self + 0x28u), 8u);
    bool changed = false;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t car = call(c, game::EventInfo_GetCar, {event, i});
        const NewCar *n = car ? find(static_cast<std::int32_t>(ps2::ld8(car + 2u))) : nullptr;  // (EventCar: the car at bits 16-23)
        if (!n || !n->name_logo) continue;  // (an NFS Edition: its base car's logo is right)
        const std::string file = native::paths::exports() + n->name_logo;
        if (!std::filesystem::exists(file)) continue;
        const std::uint32_t texture = hash(("CARLOGO_NEW" + std::to_string(n->type)).c_str());
        native::hud_layout::set_texture_picture(texture, {file}, hash((std::string("CARLOGO_") + n->type_name).c_str()));
        ps2::st32(self + 8u + 4u * i, texture);
        if (i == 0) call(c, game::FlailerChangeTexture, {ps2::ld32(self), kLogo, texture});  // (the one shown first)
        changed = true;
    }
    // (the lead 2026-12-19) an event of more than 8 cars: SwappableTextures holds 8, so all its cars' logos (each once) are kept
    // here and event_logo_next passes them through the slots, one a fade
    g_event_logos.clear(), g_event_logo_at = 0, g_event_logo_self = self;
    const std::int32_t cars = static_cast<std::int8_t>(ps2::ld8(event + kEventCars));
    if (count == 8u && cars > 8) {
        const std::uint32_t array = ps2::ld32(kArrayPtr);
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(std::min(cars, 20)); ++i) {
            const std::uint32_t car = call(c, game::EventInfo_GetCar, {event, i});
            if (!car) continue;
            const std::uint32_t type = ps2::ld8(car + 2u);
            const NewCar *n = find(static_cast<std::int32_t>(type));
            std::string name = "CARLOGO_";
            for (std::uint32_t k = 0; k < 32; ++k) {  // CarTypeInfo::CarTypeName (+0), as the game's SetEvent
                const char ch = static_cast<char>(ps2::ld8(array + type * kInfoSize + k));
                if (!ch) break;
                name += ch;
            }
            std::uint32_t texture = hash(name.c_str());
            if (n && n->name_logo)
                if (const std::string file = native::paths::exports() + n->name_logo; std::filesystem::exists(file)) {
                    texture = hash(("CARLOGO_NEW" + std::to_string(n->type)).c_str());
                    native::hud_layout::set_texture_picture(texture, {file}, hash((std::string("CARLOGO_") + n->type_name).c_str()));
                }
            if (std::find(g_event_logos.begin(), g_event_logos.end(), texture) == g_event_logos.end()) g_event_logos.push_back(texture);
        }
        const std::uint32_t slots = std::min<std::uint32_t>(static_cast<std::uint32_t>(g_event_logos.size()), 8u);
        for (std::uint32_t i = 0; i < slots; ++i) ps2::st32(self + 8u + 4u * i, g_event_logos[i]);
        if (slots) ps2::st32(self + 0x28u, slots);
        static const bool log = std::getenv("NFS_LOGO_LOG") != nullptr;
        if (log) std::fprintf(stderr, "[cars] event logos: %d cars, %zu logos\n", cars, g_event_logos.size());
    }
    // the big one drifting across the blueprint behind the whole screen picks at random from tGlobalBackgroundAnimation's
    // TextureList[8] (+0x7C; CurrentMenuSystem +0x1C8): two grids, then the logos SetEvent added - the same ones from here
    const std::uint32_t menus = ps2::ld32(game::CurrentMenuSystem), background = menus ? ps2::ld32(menus + 0x1C8u) : 0;
    if (changed && background) {
        std::vector<std::uint32_t> logos;
        for (std::uint32_t i = 0; i < count; ++i)
            if (const std::uint32_t t = ps2::ld32(self + 8u + 4u * i); std::find(logos.begin(), logos.end(), t) == logos.end()) logos.push_back(t);
        for (std::uint32_t k = 0; k < 6; ++k) ps2::st32(background + 0x7Cu + 8u + 4u * k, k < logos.size() ? logos[k] : 0u);
    }
    return true;
}

// tCarLogoAnimation::StartTexture(this, bool randomize): the next logo fades in (Animate has stepped CurrentTexture, +0x2C) -
// the next of all the event's goes into the slot first; and into the big background one's list (copied when it is picked)
bool event_logo_next(ps2::Cpu &c) {
    const std::uint32_t self = arg(c, 4), slot = ps2::ld32(self + 0x2Cu);
    if (g_event_logos.size() <= 8 || self != g_event_logo_self || (arg(c, 5) & 0xFFu) == 0 || slot >= 8u) return false;
    g_event_logo_at = (g_event_logo_at + 1) % g_event_logos.size();
    const std::uint32_t texture = g_event_logos[g_event_logo_at];
    ps2::st32(self + 8u + 4u * slot, texture);
    const std::uint32_t menus = ps2::ld32(game::CurrentMenuSystem), background = menus ? ps2::ld32(menus + 0x1C8u) : 0;
    if (background) ps2::st32(background + 0x7Cu + 8u + 4u * static_cast<std::uint32_t>(g_event_logo_at % 6), texture);
    static const bool log = std::getenv("NFS_LOGO_LOG") != nullptr;
    if (log) std::fprintf(stderr, "[cars] event logo %zu of %zu (slot %u, %08X)\n", g_event_logo_at + 1, g_event_logos.size(), slot, texture);
    return false;
}

// VisibleCarSet::VisibleCarSet(this, FrontendPlayerInfo*, bool be_a_cop): the game's list, then the new cars
bool visible_car_set(ps2::Cpu &c) {
    static bool reentry = false;
    if (reentry || !on()) return false;
    if (!tables_in(c)) {
        static int told = 0;
        if (told++ < 2) std::fprintf(stderr, "[cars] car select without the new cars' tables (CarTypeInfoArray 0x%08X, skins 0x%08X)\n", ps2::ld32(kArrayPtr), ps2::ld32(kSkinPtr));
        return false;
    }
    const std::uint32_t self = arg(c, 4), player = arg(c, 5), be_a_cop = arg(c, 6) & 0xFFu;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::VisibleCarSet_ctor, 32);
        reentry = false;
    }
    c.r[31] = ra;
    const ps2::Reg128 result = c.r[2];
    const bool event = (call(c, game::FrontendDatabase_IsEventGame, {game::Fred}) & 0xFFu) != 0;
    // (2026-11-24, the lead's R1: an event set to the Mercedes 190 E Evo II gave the Corvette without paint) in an event game
    // the game's list holds only its own 64 types, so an event listing one of ours (the creator's / championship.txt's cars)
    // had none: there, exactly the new cars the event lists (TheRaceEvent.aCars, +0x84 EventCar 4 bytes: the car at bits
    // 16-23; nCars +0x6E; EventTree::SetRace fills it before the car select)
    std::vector<std::int32_t> event_cars;
    if (event && !be_a_cop) {
        const std::uint32_t ev = game::TheRaceEvent, count = std::min<std::uint32_t>(ps2::ld16(ev + 0x6Eu), 20u);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::int32_t type = static_cast<std::int32_t>((ps2::ld32(ev + 0x84u + 4u * i) >> 16) & 0xFFu);
            if (type >= 64) event_cars.push_back(type);
        }
    }
    // (H-COPS, the lead 2026-12-12: "add it to every car select where there previously were cops") a police car of ours
    // (cop_like) is offered in exactly the lists the game put its EA twin in (whatever the screen: Be A Cop's, a second
    // player's, an event's); the other new cars as before (not in Be A Cop's list, an event's own)
    const auto listed = [&](std::int32_t type) {
        const std::uint32_t head = self + 0xCu;
        std::uint32_t at = ps2::ld32(head);
        for (std::uint32_t k = 0; at && at != head && k < 256; at = ps2::ld32(at), ++k)
            if (static_cast<std::int32_t>(ps2::ld32(at + 0xCu)) == type) return true;
        return false;
    };
    bool police = false;
    for (const NewCar &n : kNew) police = police || (n.cop_like >= 0 && listed(n.cop_like));
    if (!police && (be_a_cop || (event && event_cars.empty()))) {
        static int told = 0;
        if (told++ < 2) std::fprintf(stderr, "[cars] car select (%s): the new cars are not offered there\n", be_a_cop ? "Be a Cop" : "an event game");
    } else {
        // the selection: GetSelectedRideInfo answers a new type when Fred holds one
        const std::uint32_t game_type = ps2::ld32(game::Fred + kFredGameType);
        const std::uint32_t ri = call(c, game::FrontendPlayerInfo_GetSelectedRideInfo, {player, game_type});
        std::int32_t selected = ri ? static_cast<std::int32_t>(ps2::ld32(ri)) : -1;
        // (an event with only our cars: the game's selection is one of its own types, not in the list: the first of ours)
        // (an event with a police car of the game's may list none of ours: 2026-12-19, it crashed there)
        if (event && !event_cars.empty() && std::find(event_cars.begin(), event_cars.end(), selected) == event_cars.end()) selected = event_cars.front();
        std::uint32_t added = 0;
        for (const NewCar &n : kNew) {
            // (H107, the lead 2026-11-17) a car cut from the roster (no class of the seven: car_classes.hpp) is not offered;
            // its entry stays (its number names it on cards and in records), it is only no longer in the list
            if (n.cop_like >= 0) {
                if (!listed(n.cop_like)) continue;  // (a police car: where its EA twin is)
            } else {
                if (be_a_cop || !native::car_classes::of(n.type, nullptr)) continue;
                if (event && std::find(event_cars.begin(), event_cars.end(), n.type) == event_cars.end()) continue;  // (an event: its own)
            }
            const std::uint32_t total = ps2::ld32(self + 4);
            const std::uint32_t node = call(c, game::bMalloc, {0x20u, game::DebugString, 0u, 0x10u});
            if (!node) break;
            // (2026-12-24, the release earns its unlocks: the lead's R1) a car of ours the events file makes a reward and that is not
            // won yet is locked as the game's own "?" cars: CarUnlocked 0, its CarStatus eCAR_LOCKED_CLOAKED - the game's
            // sort puts it after the unlocked ones, and its own locked look follows (the covered body, the "?" thumbnail, the
            // LOCKED panel, the red backdrop); its own thumbnail only while unlocked
            const bool locked = native::unlock_all::car_locked_by_file(c, static_cast<std::uint32_t>(n.type));
            ps2::st32(kStatus + index(n) * 0x20u, locked ? 4u : 0u);  // CarStatus::nStatus: eCAR_LOCKED_CLOAKED (the game's "?" cars)
            call(c, game::VisibleCar_ctor, {node, static_cast<std::uint32_t>(n.type), kStatus + index(n) * 0x20u, total});
            ps2::st32(node + 0x10u, locked ? 0u : 1u);   // CarUnlocked
            ps2::st32(node + 0x18u, hash(n.thumbnail));  // ThumbnailHash: its own object (UpdateThumbnails names the shown one each frame)
            const std::uint32_t head = self + 0xCu, prev = ps2::ld32(head + 4);
            ps2::st32(prev, node);       // prev->Next
            ps2::st32(head + 4, node);   // HeadNode.Prev
            ps2::st32(node + 4, prev);   // node->Prev
            ps2::st32(node, head);       // node->Next
            ps2::st32(self + 4, total + 1);
            if (!locked) ps2::st32(self + 8, ps2::ld32(self + 8) + 1);  // (the "Cars Unlocked" count: 2026-12-24, every car of ours was counted)
            const int chosen = n.paints ? paint_index(n, selected_skin(n)) : -1;
            if (chosen >= 0) show_paint(n, static_cast<std::uint32_t>(chosen));  // (H81) the chosen paint in the window
            if (selected == n.type) {
                ps2::st32(self, node);  // pCurrentVisibleCar
                call(c, game::VisibleCar_SetCurrentSkinNumber, {node, selected_skin(n)});
            }
            ++added;
        }
        call(c, game::VisibleCarSet_SortVisibleCarList, {self});
        // a car placed left of another (VisibleCar: +0 Next, +4 Prev, +0xC eCarType, +0x1C CarIndex; the list's head node
        // at +0xC), then CarIndex renumbered in list order (the thumbnails' x positions go by it)
        const std::uint32_t head = self + 0xCu;
        const auto node_of = [&](std::int32_t type) {
            std::uint32_t at = ps2::ld32(head);
            for (std::uint32_t k = 0; at && at != head && k < 256; at = ps2::ld32(at), ++k)
                if (static_cast<std::int32_t>(ps2::ld32(at + 0xCu)) == type) return at;
            return 0u;
        };
        bool moved = false;
        for (const NewCar &n : kNew) {
            if (n.left_of < 0) continue;
            const std::uint32_t mine = node_of(n.type), theirs = node_of(n.left_of);
            if (!mine || !theirs || mine == theirs) continue;
            // (2026-12-24) only beside a car of its own side of the divider (the game's sort: the unlocked ones, then the locked):
            // a locked car of ours moved beside an unlocked model stood among the unlocked ones (the lead's R1s: gaps, "?" there)
            if ((ps2::ld32(mine + 0x10u) != 0) != (ps2::ld32(theirs + 0x10u) != 0)) continue;
            const std::uint32_t mp = ps2::ld32(mine + 4), mn = ps2::ld32(mine);  // out of the list
            ps2::st32(mp, mn), ps2::st32(mn + 4, mp);
            const std::uint32_t tp = ps2::ld32(theirs + 4);  // in before theirs
            ps2::st32(mine, theirs), ps2::st32(mine + 4, tp), ps2::st32(tp, mine), ps2::st32(theirs + 4, mine);
            moved = true;
        }
        if (moved) {
            std::uint32_t at = ps2::ld32(head), k = 0;
            for (; at && at != head && k < 256; at = ps2::ld32(at), ++k) ps2::st32(at + 0x1Cu, k);
        }
        // LAN play, the host set a car class (the lead: "only that class will show up in the carousel"): the others leave the list (the lobby's cars:
        // lan_cars - the same list its Car row steps through); CarIndex in the list's order again
        const int lan_class = !event && !be_a_cop ? native::lan_menu::car_class() : -1;
        bool lan_cut = false;
        if (lan_class >= 0) {
            static LanCar all[200];
            const int n = lan_cars(all, 200);
            const auto in_class = [&](std::int32_t type) {
                for (int i = 0; i < n; ++i)
                    if (all[i].type == type) return all[i].cls == lan_class;
                return false;
            };
            std::uint32_t keep = 0, first = 0;
            for (std::uint32_t at = ps2::ld32(head), k = 0; at && at != head && k < 256; at = ps2::ld32(at), ++k)
                if (in_class(static_cast<std::int32_t>(ps2::ld32(at + 0xCu)))) first = first ? first : at, ++keep;
            if (keep) {
                std::uint32_t cut = 0;
                for (std::uint32_t at = ps2::ld32(head), k = 0; at && at != head && k < 256; ++k) {
                    const std::uint32_t next = ps2::ld32(at), prev = ps2::ld32(at + 4);
                    if (!in_class(static_cast<std::int32_t>(ps2::ld32(at + 0xCu)))) {
                        ps2::st32(prev, next), ps2::st32(next + 4, prev);
                        ps2::st32(self + 4, ps2::ld32(self + 4) - 1);
                        if (ps2::ld32(at + 0x10u)) ps2::st32(self + 8, ps2::ld32(self + 8) - 1);
                        if (ps2::ld32(self) == at) ps2::st32(self, first);
                        ++cut;
                    }
                    at = next;
                }
                std::uint32_t at = ps2::ld32(head), k = 0;
                for (; at && at != head && k < 256; at = ps2::ld32(at), ++k) ps2::st32(at + 0x1Cu, k);
                lan_cut = true;
                std::fprintf(stderr, "[cars] car select (LAN play, class %s): %u cars of the class, %u left out\n", native::car_classes::kNames[lan_class], keep, cut);
            }
        }
        if (!event && !be_a_cop && !lan_cut) record_order(c, head);  // (the in-race car changer's list)
        // (2026-12-24, the release's unlocks) NFS_UNLOCK_LOG=1: every car of the list as the game holds it
        if (std::getenv("NFS_UNLOCK_LOG")) {
            const std::uint32_t game_type = ps2::ld32(game::Fred + kFredGameType);
            for (std::uint32_t at = ps2::ld32(head), k = 0; at && at != head && k < 256; at = ps2::ld32(at), ++k) {
                const std::uint32_t type = ps2::ld32(at + 0xCu), status = ps2::ld32(at + 8u) ? ps2::ld32(ps2::ld32(at + 8u)) : 99u;
                const std::uint32_t info = ps2::ld32(game::CarTypeInfoArray) + type * 0x560u;
                const bool game_says = (call(c, game::IsCarUnlocked_hook, {type, game_type}) & 0xFFu) != 0;
                std::fprintf(stderr, "[unlock] list %2u: type %3u %-24s unlocked %u status %u | IsCarUnlocked %d initial %u file-locked %d thumb %08X\n", ps2::ld32(at + 0x1Cu), type,
                             guest_string(info).c_str(), ps2::ld32(at + 0x10u), status, game_says, ps2::ld32(info + 0x53Cu),
                             native::unlock_all::car_locked_by_file(c, type), ps2::ld32(at + 0x18u));
            }
        }
        static int told = 0;
        if (told++ < 4) std::fprintf(stderr, "[cars] car select%s: %u new cars listed (%u cars)\n", be_a_cop ? " (Be A Cop)" : event ? " (an event game: its own new cars)" : "", added, ps2::ld32(self + 4));
    }
    c.r[2] = result;
    return true;
}

std::string guest_string(std::uint32_t at) {
    std::string s;
    for (std::uint32_t i = 0; at && i < 127; ++i) {
        const char ch = static_cast<char>(ps2::ld8(at + i));
        if (!ch) break;
        s += ch;
    }
    return s;
}

}  // namespace

// (H81) VisibleCar::NextSkin / PrevSkin(this): for a car with more than 10 paints, the step goes over all of them (wrapping),
// the window slides by one at its ends; SkinIndex (+0x14) is the place in the window, returned as the game's does
bool step_skin(ps2::Cpu &c, int step) {
    const std::uint32_t car = arg(c, 4);
    const NewCar *n = car && on() ? find(static_cast<std::int32_t>(ps2::ld32(car + 0xCu))) : nullptr;
    if (!n || !n->paints || n->num_paints <= kWindow) return false;
    const std::uint32_t count = n->num_paints, at = std::min(ps2::ld32(car + 0x14u), kWindow - 1);
    const std::uint32_t k = (window_start(*n) + at + count + static_cast<std::uint32_t>(step)) % count;
    show_paint(*n, k);
    const std::uint32_t place = k - window_start(*n);
    ps2::st32(car + 0x14u, place);
    returns(c, place);
    return true;
}
bool next_skin(ps2::Cpu &c) { return step_skin(c, 1); }
bool prev_skin(ps2::Cpu &c) { return step_skin(c, -1); }

// (H81) GetUsedCarTextureInfo(info, RideInfo*, int front_end_only): the skin textures are loaded by name from the ride's car
// and skin number (<CarTypeName>_SKIN%d / %dB); a new car's own paint numbers name the model car's skin behind them
// for the call (the ride is restored after: only the names change)
bool used_car_texture_info(ps2::Cpu &c) {
    static bool reentry = false;
    const std::uint32_t ride = arg(c, 5);
    if (reentry || !ride || !on()) return false;
    const NewCar *n = find(static_cast<std::int32_t>(ps2::ld32(ride)));
    const int k = n && n->paints ? paint_index(*n, ps2::ld8(ride + 5)) : -1;
    if (k < 0) return false;
    const std::uint8_t skin = ps2::ld8(ride + 5);
    ps2::st8(ride + 5, n->paints[k].model_skin);
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::GetUsedCarTextureInfo, 32);
        reentry = false;
    }
    c.r[31] = ra;
    ps2::st8(ride + 5, skin);
    return true;
}

// (2026-12-17, the lead: "the swatches get mixed up, even the native cars, and in the ingame HUD the swatches dont even appear") each
// paint's swatch is a texture of its own: a name hash of ours with a flat picture in the paint's colour (hud_layout::set_texture_picture, the
// white swatch's TextureInfo behind it). An object shows it while it asks for that hash and no longer: the game's ChangeTexture for the next
// car takes it away, nothing is written on the shared objects. Before, the car select's SWATCH objects' vertex colours were tinted and put
// back by address, per selector: one tinted by a selector since gone was never put back, and tinted the next car's swatches; the HUD's
// list had no tint at all (white). The colours come from tables only: they no longer change when the body has been loaded
struct PaintSwatch {
    std::int32_t type;
    std::uint32_t skin, texture;
    std::uint32_t row = 0;  // its skin row, once seen; 1: it has none
    std::uint32_t own = 0;  // that row's own swatch, while ours is in it
};
struct SwatchRgb {
    std::int32_t type;
    std::uint8_t paint;
    std::uint32_t rgb;  // 0xBBGGRR
};
#if __has_include("roster/swatch_rgb.inc") && !defined(PS2_NO_DISC_TABLES)
constexpr SwatchRgb kSwatchRgb[] = {
#include "roster/swatch_rgb.inc"
};
#else  // (no table: every swatch its paint's own UI colour)
constexpr std::span<const SwatchRgb> kSwatchRgb{};
#endif

// our cars with one paint and no paint table: their row is a shipped car's with that car's swatch (the 190 E's was gold, the W12's yellow, the
// Impreza's light blue, the Esprit's orange, the Carlton's and the M3 GTR's red), seen in the race HUD only (a car with one colour has no
// swatches in the car select). 0xRRGGBB as shown: GT4's own colour for the car (exports/<code>/paints.txt); the W12 (it has none): the
// median of its orange texels; the Zonda race car: its black texels x 2 (GT3's)
struct OneColour {
    std::int32_t type;
    std::uint32_t rgb;
};
constexpr OneColour kOneColour[] = {
    {68, 0x848484}, {69, 0x323232}, {70, 0xA12100}, {71, 0x818181}, {99, 0x888888}, {101, 0x02285E}, {105, 0x590B0D},
    {110, 0x7C0010}, {113, 0x0F0F0F}, {126, 0x0D0F0D}, {137, 0xC0C0C0},
};

std::uint32_t swatch_texture(std::int32_t type, std::uint32_t skin) {
    char name[24];
    std::snprintf(name, sizeof name, "NEWCAR_%03d_%03u", static_cast<int>(type), skin);  // (fixed width: no two hash alike)
    return hash(name);
}

// 0xFFRRGGBB as shown: the colour as the body shows it (GT3's texel median, swatch_rgb.inc) or the game's own UI colour for the paint, GS
// units (0x80 = 1.0) x 255 / 128; the Porsche's as it is (the lead, 2026-11-10)
std::uint32_t swatch_colour(const NewCar &n, const Paint &p) {
    std::uint32_t rgb = p.rgb;
    float lift = 255.0f / 128.0f;
    for (const SwatchRgb &s : kSwatchRgb)
        if (s.type == n.type && s.paint == p.paint) {
            rgb = s.rgb;
            if (n.type == 67) lift = 1.0f;
        }
    std::uint32_t out = 0xFF000000u;
    for (int ch = 0; ch < 3; ++ch)
        out |= static_cast<std::uint32_t>(std::min(255.0f, static_cast<float>(rgb >> (8 * ch) & 0xFFu) * lift + 0.5f)) << (16 - 8 * ch);
    return out;
}

// every paint's swatch, its picture set the first time. A two-colour paint ("Red, White Stripes") has both, split as the disc's striped
// ones, when the car has a paint whose main colour is the stripes' (its colour); else its one colour
std::vector<PaintSwatch> &paint_swatches() {
    static std::vector<PaintSwatch> all = [] {
        std::vector<PaintSwatch> made;
        const std::string_view ending = " Stripes";
        const auto main_name = [](const Paint &p) { const std::string_view v = p.name; return v.substr(0, v.find(',')); };
        for (const NewCar &n : kNew)
            for (std::uint32_t k = 0; n.paints && k < n.num_paints; ++k) {
                const Paint &p = n.paints[k];
                native::hud_layout::ObjectPicture picture;
                picture.fill[0] = picture.fill[1] = swatch_colour(n, p);
                const std::string_view name = p.name;
                if (const std::size_t comma = name.find(", "); comma != std::string_view::npos && name.ends_with(ending)) {
                    const std::string_view second = name.substr(comma + 2, name.size() - comma - 2 - ending.size());
                    for (std::uint32_t j = 0; j < n.num_paints; ++j)
                        if (main_name(n.paints[j]) == second) {
                            picture.fill[1] = swatch_colour(n, n.paints[j]);
                            break;
                        }
                }
                made.push_back({n.type, p.skin, swatch_texture(n.type, p.skin)});
                native::hud_layout::set_texture_picture(made.back().texture, picture, hash(kPaintSwatch));
            }
        for (const OneColour &one : kOneColour)
            if (const NewCar *n = find(one.type); n && !n->paints) {
                native::hud_layout::ObjectPicture picture;
                picture.fill[0] = picture.fill[1] = 0xFF000000u | one.rgb;
                made.push_back({n->type, static_cast<std::uint32_t>(n->skin), swatch_texture(n->type, static_cast<std::uint32_t>(n->skin))});
                native::hud_layout::set_texture_picture(made.back().texture, picture, hash(kPaintSwatch));
            }
        std::fprintf(stderr, "[cars] %zu paint swatches of our cars\n", made.size());
        return made;
    }();
    return all;
}

// the skin rows name our swatches (on) while the game's race HUD runs (the live split list: GetSkinInfo(type, skin)->ColourSwatchHash put on
// its LIVE_SPLIT_SWATCH objects), their own again in the front end: the car select places and lights by the row's texture, a real one.
// (2026-12-18, the lead's F9: the M3 GTR Race's box red) on from the race's first HUD, not swapped round each: the list is the release's real
// RenderHud (0x17F040), which the busted overlay leaves with another stack (hud4.cpp: not called from a hook)
bool g_hud_rows = false;
void hud_swatches(bool ours) {
    if (!ours && !g_hud_rows) return;
    g_hud_rows = ours;
    const std::uint32_t rows = ps2::ld32(kNumSkinsPtr);
    std::vector<PaintSwatch> &all = paint_swatches();
    for (PaintSwatch &s : all) {
        const auto is = [&](std::uint32_t row) { return static_cast<std::int32_t>(ps2::ld32(row)) == s.type && ps2::ld32(row + 4u) == s.skin; };
        if (s.row == 1u) continue;
        if (!s.row || !is(s.row)) {
            s.row = 0;
            for (std::uint32_t r = 0; r < rows && !s.row; ++r)
                if (is(kSkins + r * kSkinSize)) s.row = kSkins + r * kSkinSize;
            if (!s.row) {
                s.row = 1u;
                continue;
            }
        }
        const std::uint32_t now = ps2::ld32(s.row + 0x30u);
        if (ours && now != s.texture) s.own = now, ps2::st32(s.row + 0x30u, s.texture);
        else if (!ours && now == s.texture) ps2::st32(s.row + 0x30u, s.own ? s.own : hash(kPaintSwatch));
    }
}

// CarSelector::UpdateSwatches(this): the game's (every frame: it places the white swatch of a new car's rows), then each shown SWATCH object
// asks for its paint's own texture (FlailerBitmapChunk TextureHash +0x50) until the game's next call
// CarSelector: +0 VisibleCars.pCurrentVisibleCar, +0x20 ScreenHash, +0xE8 NumSwatches, +0xEC SwatchFlailerHashes[10]
bool update_swatches(ps2::Cpu &c) {
    static bool reentry = false;
    if (native::customize::active(arg(c, 4))) return true;  // (H83) a Customize list is up: no colour swatches
    if (reentry || (!on() && !native::players::moved())) return false;  // (Original: the game's alone, as before)
    hud_swatches(false);
    const std::uint32_t self = arg(c, 4);
    reentry = true;
    native::frontend4::call_laid_out(c, game::CarSelector_UpdateSwatches);  // (H109: players 3 / 4's as 1 / 2's)
    reentry = false;
    if (!on()) return true;
    const std::uint32_t car = self ? ps2::ld32(self) : 0;
    const NewCar *n = car ? find(static_cast<std::int32_t>(ps2::ld32(car + 0xCu))) : nullptr;
    if (!n || !n->paints) return true;
    paint_swatches();
    const std::uint32_t screen = ps2::ld32(self + 0x20u), count = std::min(ps2::ld32(self + 0xE8u), kWindow), white = hash(kPaintSwatch);
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t object = call(c, game::FindFlailerObject_ByType, {screen, ps2::ld32(self + 0xECu + 4u * i), 2u});  // FLAILER_TYPE_BITMAP
        const std::uint32_t k = window_start(*n) + i;
        if (object && k < n->num_paints && ps2::ld32(object + 0x50u) == white) ps2::st32(object + 0x50u, swatch_texture(n->type, n->paints[k].skin));
    }
    return true;
}

void fix_race_skins() { race_skins(); }
bool is_new_car(std::int32_t car_type) { return car_type >= 64 && on(); }

// (the lead, 2026-12-17) our cars' short names, without the maker as the game's own ("Viper", "F50"): the race HUD's
// position list (Player::RenderHud, the release's only GetShortName), whose text holds 15 letters. The full names keep it
struct ShortName {
    std::int32_t type;
    const char *name;
};
constexpr ShortName kShortNames[] = {
    {67, "911 GT3"}, {68, "Zonda C12S"}, {70, "W12 Nardo"}, {71, "M3 GTR"}, {78, "SLK 230"}, {79, "Elise Sport 190"},
    {82, "Supra RZ"}, {86, "S2000"}, {92, "Clio V6"}, {99, "Esprit 350"}, {101, "Impreza 22B"}, {102, "NSX"},
    {104, "Tuscan Speed 6"}, {105, "GTR R-Tune"}, {106, "400R"}, {108, "CTR2"}, {109, "XJ220"}, {110, "Viper GTS-R"},
    {113, "190 E Evo II"}, {114, "S7"}, {115, "GT Concept"}, {116, "V16T"}, {117, "C12"}, {118, "V8 Vantage"},
    {119, "SL 55 AMG"}, {120, "Corvette ZR-1"}, {123, "RX-7 Spirit R"},
    {124, "E 55 AMG"}, {125, "RS 6"}, {126, "Carlton"}, {127, "Speedster Turbo"}, {128, "M Coupe"},
    {129, "Berlinette R/S"}, {137, "M3 GTR Race"}, {138, "RX-7 Bathurst"}, {139, "GT90"},
};

// GetTranslatedString's answer for our name ids (handling_menu.cpp asks first): the model car's name + the game's own HP
// ending (CORVETTEHP's name minus CORVETTE's: ": NFS Edition" in English), in the language being played
std::uint32_t text(ps2::Cpu &c, std::uint32_t id) {
    if (id >= kStatText && id < kStatText + kCount * 4u && tables_in(c)) {  // (H93) a stat string
        const NewCar &n = kNew[(id - kStatText) / 4u];
        const std::uint32_t k = (id - kStatText) & 3u;
        char s[16];
        const Stats st = stats_of(n);
        if (k == 0) std::snprintf(s, sizeof s, "%s", st.zero60 ? st.zero60 : "");
        else if (k == 1) std::snprintf(s, sizeof s, "%d", st.top_mph);
        else if (k == 2) std::snprintf(s, sizeof s, "%d", static_cast<int>(std::lround(st.top_mph * 1.609344)));
        else std::snprintf(s, sizeof s, "%d", st.bhp);
        const std::uint32_t out = kStats + (id - kStatText) * kStatRoom;
        for (std::uint32_t i = 0; i < kStatRoom; ++i) ps2::st8(out + i, i < std::strlen(s) && i + 1 < kStatRoom ? static_cast<std::uint8_t>(s[i]) : 0);
        return out;
    }
    if (id < kFirstText || id >= kFirstText + kCount * 2u || !tables_in(c)) return 0;
    const NewCar &n = kNew[(id - kFirstText) / 2u];
    const bool full = ((id - kFirstText) & 1u) == 0;
    const std::uint32_t field = full ? game::CarLanguageInfo_FullName : game::CarLanguageInfo_ShortName;
    const auto name_of = [&](std::int32_t type) {
        const std::uint32_t info = ps2::ld32(entry_of(type) + 0x558u);
        return info ? guest_string(call(c, game::GetTranslatedString, {ps2::ld32(info + field)})) : std::string();
    };
    const std::string base = name_of(n.model), hp = name_of(kHpNameCar), plain = name_of(kBaseNameCar);
    const std::string ending = !plain.empty() && hp.size() > plain.size() && hp.compare(0, plain.size(), plain) == 0 ? hp.substr(plain.size()) : std::string(": NFS Edition");
    std::string s = n.name ? std::string(n.name) : base + ending;
    if (!full)
        for (const ShortName &k : kShortNames)
            if (k.type == n.type) s = k.name;
    const std::uint32_t out = kNames + (index(n) * 2u + (full ? 0u : 1u)) * kNameRoom;
    for (std::uint32_t i = 0; i < kNameRoom; ++i) ps2::st8(out + i, i < s.size() && i + 1 < kNameRoom ? static_cast<std::uint8_t>(s[i]) : 0);
    static int told = 0;
    if (told++ < 6) std::fprintf(stderr, "[cars] type %d's %s name: \"%s\"\n", n.type, full ? "full" : "short", s.c_str());
    return out;
}

// (H79) the car's own paint for its chosen skin (car 67: the GT3 body's paint), -1 without paints
int gt3_paint(std::int32_t car_type) {
    const NewCar *n = find(car_type);
    if (!n || !n->paints || !on()) return -1;
    const std::uint32_t skin = selected_skin(*n);
    for (std::uint32_t k = 0; k < n->num_paints; ++k)
        if (n->paints[k].skin == skin) return n->paints[k].paint;
    return -1;
}

// (H79 0b) the car's own paint for one of its skins (car 67: the GT3 body's paint), -1 none
int paint_for_skin(std::int32_t car_type, std::uint32_t skin) {
    const NewCar *n = find(car_type);
    if (!n || !n->paints || !on()) return -1;
    for (std::uint32_t k = 0; k < n->num_paints; ++k)
        if (n->paints[k].skin == skin) return n->paints[k].paint;
    return -1;
}

// the RacingCar's car (+0 Car*, Car +0xC pCarTypeInfo, CarTypeInfo +0x534 Type) is a new car
bool racing_new_car(std::uint32_t racing_car) {
    if (!racing_car || !on()) return false;
    const std::uint32_t car = ps2::ld32(racing_car), info = car ? ps2::ld32(car + 0xCu) : 0;
    return info && is_new_car(static_cast<std::int32_t>(ps2::ld32(info + 0x534u)));
}

std::uint32_t tile_border(const char *object) {
    if (!native::modern_mode::on() || std::strncmp(object, "THUMBNAIL_", 10) != 0) return 0;
    const char *rest = object + 10;
    if (std::strncmp(rest, "CLOAK_", 6) == 0) {
        const int k = std::atoi(rest + 6), who = native::hud_layout::element_player();
        const std::int32_t (&cars)[64] = g_cloak_car[who >= 0 && who < 4 ? 1 + who : 0];
        return k >= 0 && k < 64 && cars[k] ? class_border(cars[k]) & 0xFFFFFFu : 0u;
    }
    const int i = native::car_classes::index_of(native::car_classes::of(0, rest));  // (the game's cars: by name)
    return i < 0 ? 0u : native::car_classes::kBorder[i];
}

bool carousel_picture(std::int32_t car_type, std::string *file, std::uint32_t *border, std::string *nfs_object) {
    std::string object;
    if (!maker_badge(car_type, file, &object)) return false;
    *nfs_object = object;
    *border = file->empty() ? 0u : class_border(car_type);
    return true;
}

std::string name_logo(std::int32_t car_type) {
    const NewCar *n = find(car_type);
    if (!n || !n->name_logo) return std::string();
    return native::paths::exports() + n->name_logo;
}

bool maker_badge(std::int32_t car_type, std::string *file, std::string *nfs_object) {
    const NewCar *n = find(car_type);
    if (!n || !n->name) return false;
    const std::string maker = maker_of(n->name);
    for (const NfsMaker &m : kNfsMakers)
        if (maker == m.maker) return *nfs_object = m.object, file->clear(), true;
    const std::string f = native::paths::exports() + "gt4/badges/" + maker + ".rgba";
    std::FILE *fp = std::fopen(f.c_str(), "rb");
    if (!fp) return false;
    std::fclose(fp);
    *file = f, nfs_object->clear();
    return true;
}

// CarListSort(VisibleCar *before, VisibleCar *after): the car select's order (H107, the lead: "the cars are scrambled": the
// game sorts by its own five classes, so D2 / D1 and C2 / C1 mixed by name). Its own key with the class part from the seven:
// unlocked first, cops last, the HP editions after the rest, then class E, D2, D1, C2, C1, B, A, then the full name
// (VisibleCar +0xC eCarType, +0x10 CarUnlocked; CarTypeInfo +0xE4 HighPerformance, +0xE6 CarClass, +0x538 UsageType).
// A car with none of the seven (cops, traffic): its own class at the seven's place for its letter. Modern only.
bool car_list_sort(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return false;
    hud_swatches(false);  // (a race's swatches out of the skin rows, before the car select reads them)
    const std::uint32_t before = c.r[4].w[0], after = c.r[5].w[0], array = ps2::ld32(kArrayPtr);
    if (!before || !after || !array) return false;
    const auto key = [&](std::uint32_t car, std::uint32_t &info) {
        const std::int32_t type = static_cast<std::int32_t>(ps2::ld32(car + 0xCu));
        info = array + static_cast<std::uint32_t>(type) * kInfoSize;
        char name[33] = {};
        for (std::uint32_t i = 0; i < 32; ++i) name[i] = static_cast<char>(ps2::ld8(info + i));
        int rank = native::car_classes::index_of(native::car_classes::of(type, name));  // 0 E .. 6 A
        if (rank < 0) {
            static constexpr int kByLetter[5] = {6, 5, 4, 2, 0};  // A B C D E -> A, B, C1, D1, E
            const std::uint8_t game_class = ps2::ld8(info + 0xE6u);
            rank = game_class < 5 ? kByLetter[game_class] : 0;
        }
        std::uint32_t k = ps2::ld32(car + 0x10u) ? 0u : 0x40000000u;
        if (ps2::ld32(info + 0x538u) == 1u) k += 0x1000000u;  // CAR_USAGE_TYPE_COP
        k += static_cast<std::uint32_t>(ps2::ld8(info + 0xE4u)) * 0x10000u;
        k += static_cast<std::uint32_t>(rank + 1) * 0x100u;
        return k;
    };
    std::uint32_t info_b = 0, info_a = 0;
    const std::uint32_t kb = key(before, info_b), ka = key(after, info_a);
    const std::uint32_t name_b = call(c, game::CarTypeInfo_GetFullName, {info_b}), name_a = call(c, game::CarTypeInfo_GetFullName, {info_a});
    const std::int32_t cmp = static_cast<std::int32_t>(call(c, game::bStrCmp, {name_b, name_a}));
    c.r[2].sd[0] = (ka < kb + (cmp > 0 ? 1u : 0u)) ? 0 : 1;  // (the game's: (ka < kb + (cmp > 0)) ^ 1)
    return true;
}

// GenerateRandomRideInfo(RideInfo *out, CarUsageType usage, int car_class): a random car for an AI racer (FrontendDatabase::
// SetupCarsForRace; the lead 2026-11-18: "the new classes ... it doesnt recognise them for challange mode"). The game's walks
// types 0..63 only (our cars never seen) whose UsageType is usage, +0x40 set, CarClass (+0xE6, 0 A .. 4 E) the one asked (-1
// any) and with skins, each weighted by its LocationProb[the race's location] (+0x520; ours 0), picks one with bRandom(sum)
// and gives it GetRandomSkin. The 5 letters mix the seven (D2 / D1, C2 / C1). Modern, race cars, outside event games (their
// lists are their own): the same walk and pick over the 7-class roster - the game's cars and ours (cut cars: no class, out)
// - of the PLAYER's class of the seven when the asked letter is his car's (the usual case: the opponents of the player's
// class), else every car whose class is that letter (-1: every car with a class). A game car keeps its own weight (0: never
// picked, as the game has it: the HP editions); ours get the mean weight of the game's cars picked from (1 when none). One
// bRandom(float) per call, as the game's (the game's random stream: replays the same). NFS_NEW_CAR_AI=0: the game's.
// (the lead 2026-12-13: "when the game picks opponents, it is one unique car each until there are no unique cars left, then
// it can pick uniquely randomly") a car is picked from the ones the race has fewest of: the drivers placed so far
// (TheRaceParameters pDriverInfoTable +0x304, NumDriverInfo +0x308: DriverInfo 0x18, nEliminatedRank +0, CurrentRideInfo.Type
// +0xC - what the game's own AreThereAnyCarsOfType walks) and the player's car, so every car of the class appears once
// before any appears twice, twice before thrice. The game's own loop (SetupCarsForRace) already asks again up to 100 times
// when the type is in the race, but gives up there, and its pick ignores what is placed. NFS_UNIQUE_OPPONENTS=0: any car.
bool unique_opponents() {
    static const bool v = [] { const char *e = std::getenv("NFS_UNIQUE_OPPONENTS"); return !(e && *e == '0'); }();
    return v;
}
// RaceParameters::AreThereTooManyUniqueCarGeometries(RaceParameters *, RideInfo *): the game lets a race hold 5 different
// car model files (CompressedGeometryFilename; a 6th distinct one is "too many": SetupCarsForRace asks GenerateRandomRideInfo
// again, up to 1001 times, then takes it anyway) - the PS2's memory for car models. That cap is why a big grid repeated
// its cars. Modern with unique opponents: never too many (the models load into Modern's memory). Event games: the game's.
bool too_many_unique_geometries(ps2::Cpu &c) {
    static const bool enabled = [] { const char *e = std::getenv("NFS_NEW_CAR_AI"); return !(e && *e == '0'); }();
    if (!enabled || !unique_opponents() || !tables_in(c) || !native::modern_memory::limits_on()) return false;
    if ((call(c, game::FrontendDatabase_IsEventGame, {game::Fred}) & 0xFFu) != 0) return false;
    returns(c, 0);
    return true;
}
bool generate_random_ride_info(ps2::Cpu &c) {
    static const bool enabled = [] { const char *e = std::getenv("NFS_NEW_CAR_AI"); return !(e && *e == '0'); }();
    if (!enabled || !tables_in(c)) return false;
    const std::uint32_t out = arg(c, 4), usage = arg(c, 5);
    const std::int32_t want = static_cast<std::int32_t>(arg(c, 6));
    if (!out || usage != 0) return false;  // (cops, traffic: the game's)
    if ((call(c, game::FrontendDatabase_IsEventGame, {game::Fred}) & 0xFFu) != 0) return false;
    const auto class_of = [](std::int32_t type) {
        char name[33] = {};
        for (std::uint32_t i = 0; i < 32; ++i) name[i] = static_cast<char>(ps2::ld8(entry_of(type) + i));
        return native::car_classes::of(type, name);
    };
    // the player's class of the seven (player 1's chosen car for this game type; a cop / none: by the letter only)
    const std::uint32_t game_type = ps2::ld32(game::Fred + kFredGameType);
    const std::uint32_t ri = game_type < 11 ? call(c, game::FrontendPlayerInfo_GetSelectedRideInfo, {game::Fred + 0x10738u, game_type}) : 0;
    const char *player = ri ? class_of(static_cast<std::int32_t>(ps2::ld32(ri))) : nullptr;
    const bool by_player = player && want == native::car_classes::game_class(player) - 1;
    std::int32_t loc = static_cast<std::int32_t>(call(c, game::RaceParameters_GetLocationIndex, {game::TheRaceParameters}));
    loc = loc < 0 ? 0 : loc > 4 ? 4 : loc;
    struct Pick {
        std::int32_t type;
        float weight;
    };
    Pick picks[kNumGameCars + kMaxNew];
    std::uint32_t n = 0, game_n = 0;
    float game_sum = 0.0f;
    const auto consider = [&](std::int32_t type) {
        const std::uint32_t e = entry_of(type);
        if (ps2::ld32(e + 0x538u) != usage || ps2::ld8(e + 0x40u) == 0) return;
        const char *cls = class_of(type);
        if (!cls) return;
        if (by_player ? std::strcmp(cls, player) != 0 : want >= 0 && native::car_classes::game_class(cls) - 1 != want) return;
        if (static_cast<std::int32_t>(call(c, game::CarTypeInfo_GetNumAvailableSkins, {e})) <= 0) return;
        float w = -1.0f;  // (ours: set below)
        if (type < static_cast<std::int32_t>(kNumGameCars)) {
            w = ldf(e + 0x520u + static_cast<std::uint32_t>(loc) * 4u);
            if (!(w > 0.0f)) return;
            game_sum += w, ++game_n;
        }
        picks[n++] = {type, w};
    };
    for (std::int32_t type = 0; type < static_cast<std::int32_t>(kNumGameCars); ++type) consider(type);
    for (const NewCar &nc : kNew) consider(nc.type);
    if (n == 0) return false;  // (nothing of that class: the game's own pick)
    const float ours = game_n ? game_sum / static_cast<float>(game_n) : 1.0f;
    for (std::uint32_t i = 0; i < n; ++i)
        if (picks[i].weight < 0.0f) picks[i].weight = ours;
    // unique cars: the ones not taken yet (the weights were set from the whole list: a car's chance does not depend on
    // which were taken); none left: a new round
    const bool unique = unique_opponents();
    const std::uint32_t all = n;
    if (unique) {
        const std::uint32_t table = ps2::ld32(game::TheRaceParameters + 0x304u);
        const std::int32_t placed = static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters + 0x308u));
        const std::int32_t mine = ri ? static_cast<std::int32_t>(ps2::ld32(ri)) : -1;
        const auto in_race = [&](std::int32_t type) {
            std::int32_t k = 0;
            bool player_seen = false;
            if (table && placed > 0 && placed <= 64)
                for (std::int32_t d = 0; d < placed; ++d) {
                    const std::uint32_t at = table + static_cast<std::uint32_t>(d) * 0x18u;
                    if (static_cast<std::int8_t>(ps2::ld8(at)) != 0) continue;
                    const std::int32_t t = static_cast<std::int32_t>(ps2::ld32(at + 0xCu));
                    k += t == type, player_seen = player_seen || (t == mine && ps2::ld32(at + 8u) == 1u);  // (DRIVER_TYPE_PLAYER)
                }
            return k + (type == mine && !player_seen ? 1 : 0);  // (the player's car, when he is not placed yet)
        };
        std::int32_t count[kNumGameCars + kMaxNew], least = 0x7FFFFFFF;
        for (std::uint32_t i = 0; i < all; ++i) least = std::min(least, count[i] = in_race(picks[i].type));
        std::uint32_t m = 0;
        for (std::uint32_t i = 0; i < all; ++i)
            if (count[i] == least) picks[m++] = picks[i];
        n = m;
    }
    float sum = 0.0f;
    for (std::uint32_t i = 0; i < n; ++i) sum += picks[i].weight;
    // bRandom(float range) (f12 in, f0 out): the game's random stream
    float r;
    {
        const ps2::Cpu saved = c;
        {
            ps2::NoUnwind hold;
            std::memcpy(&c.f[12], &sum, 4);
            ps2::call(c, game::bRandom_float, 32);
            std::memcpy(&r, &c.f[0], 4);
        }
        c = saved;
    }
    std::uint32_t i = 0;
    for (; i + 1 < n; ++i)
        if ((r -= picks[i].weight) <= 0.0f) break;
    const std::uint32_t e = entry_of(picks[i].type);
    const std::uint32_t skin = call(c, game::CarTypeInfo_GetRandomSkin, {e});
    ps2::st32(out, ps2::ld32(e + 0x534u));  // Type
    ps2::st8(out + 4, 0);                    // InstanceIndex
    ps2::st8(out + 5, static_cast<std::uint8_t>(skin));  // SkinNumber
    ps2::st8(out + 6, 0);                    // HasDash
    ps2::st8(out + 7, 0);                    // CanBeVertexDamaged
    static int told = 0;
    if (told++ < 48)
        std::fprintf(stderr, "[cars] AI racer's car: type %d, class %s (%s; %u of %u cars to pick from, ours weighted %.3f)\n", picks[i].type,
                     class_of(picks[i].type), by_player ? "the player's class" : "the class asked", n, all, ours);
    returns(c, 1);
    return true;
}

// ChooseLoadableTextures(int icar_type, eUnitsSetting, tLoadableHudTextures *): a new car's HUD pictures (speedo, tach,
// overlay) are its dial car's (build_tables): the game's own code with that type
bool choose_hud_textures(ps2::Cpu &c) {
    if (!on() || !tables_in(c)) return false;
    if (const HudDial *d = dial_of(static_cast<std::int32_t>(c.r[4].w[0]))) c.r[4].sd[0] = d->donor;
    return false;
}

// Player::RenderHud: the tach needle and red zone of a new car on its dial car's scale - every new car's Engine.MaxRPM is its
// dial's while the game's own RenderHud runs, then its own again (the HUD only reads it; the engine runs between frames)
namespace {
bool g_reentry_hud = false;
template <class F> void with_max_rpm(F &&run, bool dash) {
    float was[kMaxNew] = {};
    for (std::uint32_t i = 0; i < kCount; ++i) {
        const HudDial &d = g_dial[i];
        if (d.donor < 0) continue;
        const std::uint32_t at = entry_of(d.type) + 0x2B8u;
        was[i] = ldf(at);
        // the in-car dash (CarRenderInfo::RenderDashboard) is the model car's own art: its MaxRPM there
        stf(at, dash ? ldf(entry_of(kNew[i].model) + 0x2B8u) : d.max_rpm);
    }
    run();
    for (std::uint32_t i = 0; i < kCount; ++i)
        if (g_dial[i].donor >= 0) stf(entry_of(g_dial[i].type) + 0x2B8u, was[i]);
}
}  // namespace
void race_hud_swatches() {
    if (on() && ps2::ld32(kStamp) == kLayout) hud_swatches(true);
}
bool render_hud(ps2::Cpu &c) {
    if (g_reentry_hud || !on() || ps2::ld32(kStamp) != kLayout) return false;
    const ps2::Reg128 ra = c.r[31];
    with_max_rpm([&] {
        ps2::NoUnwind hold;
        g_reentry_hud = true;
        ps2::call(c, game::Player_RenderHud, 32);
        g_reentry_hud = false;
    }, false);
    c.r[31] = ra;
    return true;
}
bool g_reentry_dash = false;
bool render_dashboard(ps2::Cpu &c) {
    if (g_reentry_dash || !on() || ps2::ld32(kStamp) != kLayout) return false;
    const ps2::Reg128 ra = c.r[31];
    with_max_rpm([&] {
        ps2::NoUnwind hold;
        g_reentry_dash = true;
        ps2::call(c, game::CarRenderInfo_RenderDashboard, 32);
        g_reentry_dash = false;
    }, true);
    c.r[31] = ra;
    return true;
}

std::vector<KeptAs> kept_as() {
    std::vector<KeptAs> all;
    for (const NewCar &n : kNew) all.push_back({n.type, fred_type(n), fred_skin(n)});
    return all;
}


// ---- (H166, the lead 2026-12-28) the police radio names our cars by kind and colour: "<colour> sports car", the top class (A) "<colour>
// exotic". The game's own way for a car it has no name line for (tPursuit::GetExactVehicleDescription 0xFFFFFFFF: the Holdens, some cars by
// language -> speech::mgr_t::raiseBeginPursuitIdGeneral(mgr, cop, racerVehicleSportsCar 1 / ExoticCar 2, colour)); ours (type >= 64) had
// Speech::ConvertCarTypeToDescription's 0 and the colour of the shipped row their finish is copied from. The colour is SkinInfo.PaintType
// (+0x28) = SPCH1Type_carColor, a bit by Speech::CarColourNames' order; the rows themselves stay (PickRandomSkinOfUniqueColour reads them).
namespace {
constexpr const char *kRadioColours[] = {"black", "blue", "red", "yellow", "white", "silver", "gold", "purple", "green", "brown", "orange", "light blue", "light green"};

// the paint's own name when it names exactly one of the game's colours, else -1: a word of the game's list ("Guards Red", "Silver
// Metallic"; "light blue" before "blue"), or the makers' own languages - a German word's ending ("Imolarot", "Alpinweiss", "Tansanitblau"),
// a French / Italian word ("Bleu Iliade", "Rosso Pearlescent"). A two-colour paint: its main colour, before the comma. Grey has no line
// of its own and is left to the colour itself (the game calls its "Dark Grey" black)
int radio_colour_by_name(const char *name) {
    std::string n;
    for (const char *q = name; q && *q && *q != ','; ++q) n += static_cast<char>(std::tolower(static_cast<unsigned char>(*q)));
    struct Word { const char *word; int colour; bool ending; };
    static constexpr Word kWords[] = {
        {"black", 0, false}, {"blue", 1, false}, {"red", 2, false}, {"yellow", 3, false}, {"white", 4, false}, {"silver", 5, false}, {"gold", 6, false},
        {"purple", 7, false}, {"green", 8, false}, {"brown", 9, false}, {"orange", 10, false},
        {"schwarz", 0, true}, {"blau", 1, true}, {"rot", 2, true}, {"gelb", 3, true}, {"weiss", 4, true}, {"silber", 5, true}, {"grun", 8, true},
        {"noir", 0, false}, {"bleu", 1, false}, {"rouge", 2, false}, {"jaune", 3, false}, {"blanc", 4, false}, {"gris", 5, false}, {"vert", 8, false},
        {"nero", 0, false}, {"blu", 1, false}, {"rosso", 2, false}, {"giallo", 3, false}, {"bianco", 4, false}, {"argento", 5, false}, {"verde", 8, false},
    };
    unsigned found = 0;
    std::string before;
    for (std::size_t at = 0; at <= n.size();) {
        std::size_t end = at;
        while (end < n.size() && std::isalpha(static_cast<unsigned char>(n[end]))) ++end;
        const std::string word = n.substr(at, end - at);
        if (!word.empty()) {
            if (before == "light" && (word == "blue" || word == "green")) found &= ~(1u << (word == "blue" ? 1 : 8)), found |= 1u << (word == "blue" ? 11 : 12);
            else
                for (const Word &w : kWords)
                    if (word == w.word || (w.ending && word.size() > std::strlen(w.word) && word.ends_with(w.word))) found |= 1u << w.colour;
            before = word;
        }
        at = end + 1;
    }
    return std::popcount(found) == 1 ? std::countr_zero(found) : -1;
}

// the nearest of the game's 13 to a colour as the car select's swatch shows it (0xRRGGBB; our paints' swatches are dark: the whites are
// 0xB7 - 0xCB, the silvers 0x54 - 0x87): without colour (saturation under 0.15) white from value 0.70, silver from 0.33, else black (the
// game calls its own "Dark Grey" and "Meteorite" black); darker than 0.16 black, but a strong dark colour (saturation over 0.5, value over
// 0.10) keeps its hue. By hue: red (330 - 10 degrees), orange (10 - 42), yellow (42 - 70), green (70 - 185), blue (185 - 262), purple
// (262 - 330); brown = an orange / yellow hue darker than 0.45; gold = hue 30 - 60 of saturation under 0.65 and value under 0.85; light
// blue / light green = that hue with value over 0.70 and saturation under 0.55
int radio_colour_by_rgb(std::uint32_t rgb) {
    const float r = static_cast<float>(rgb >> 16 & 0xFFu) / 255.0f, g = static_cast<float>(rgb >> 8 & 0xFFu) / 255.0f, b = static_cast<float>(rgb & 0xFFu) / 255.0f;
    const float v = std::max({r, g, b}), lo = std::min({r, g, b}), d = v - lo, sat = v > 0.0f ? d / v : 0.0f;
    if (sat < 0.15f) return v >= 0.70f ? 4 : v >= 0.33f ? 5 : 0;
    if (v < 0.16f && !(sat > 0.5f && v > 0.10f)) return 0;
    float hue = v == r ? (g - b) / d : v == g ? 2.0f + (b - r) / d : 4.0f + (r - g) / d;
    hue *= 60.0f;
    if (hue < 0.0f) hue += 360.0f;
    if (hue >= 330.0f || hue < 10.0f) return 2;
    if (hue < 70.0f) {
        if (v < 0.45f) return 9;
        if (hue >= 30.0f && hue < 60.0f && sat < 0.65f && v < 0.85f) return 6;
        return hue < 42.0f ? 10 : 3;
    }
    if (hue < 185.0f) return v > 0.70f && sat < 0.55f ? 12 : 8;
    if (hue < 262.0f) return v > 0.70f && sat < 0.55f ? 11 : 1;
    return 7;
}

// one of our cars in a paint (its skin): the colour's index in kRadioColours, -1 when the car has no paint of its own (an NFS model in a
// shipped livery: the copied row's colour is right)
int radio_colour(std::int32_t type, std::uint32_t skin, const char **why, std::uint32_t *shown, const char **paint_name) {
    const NewCar *n = find(type);
    if (!n) return -1;
    for (std::uint32_t k = 0; n->paints && k < n->num_paints; ++k)
        if (n->paints[k].skin == skin) {
            *shown = swatch_colour(*n, n->paints[k]) & 0xFFFFFFu, *paint_name = n->paints[k].name;
            if (const int by_name = radio_colour_by_name(n->paints[k].name); by_name >= 0) return *why = "its name", by_name;
            return *why = "its colour", radio_colour_by_rgb(*shown);
        }
    for (const OneColour &one : kOneColour)
        if (one.type == type && !n->paints) return *shown = one.rgb, *paint_name = "", *why = "its colour", radio_colour_by_rgb(one.rgb);
    return -1;
}

std::int32_t g_radio_type = -1;  // the chased car the radio last asked the colour of (GetChasedCarColour comes right before each raise)

// the chased car of a tPursuit (+0x10 pChasedCar; Car +0x10 pRideInfo: Type +0, SkinNumber +5)
bool radio_chased(std::uint32_t pursuit, std::int32_t *type, std::uint32_t *skin) {
    const std::uint32_t car = pursuit ? ps2::ld32(pursuit + 0x10u) : 0u, ride = car ? ps2::ld32(car + 0x10u) : 0u;
    if (!ride) return false;
    *type = static_cast<std::int32_t>(ps2::ld32(ride)), *skin = ps2::ld8(ride + 5u);
    return true;
}
}  // namespace

void radio_list();

// tPursuit::GetExactVehicleDescription(this): one of ours (not a police car: UsageType +0x538 1 says "patrol car" in the game's code) has
// no name line - 0xFFFFFFFF, the game's "describe it in general"
bool radio_exact_description(ps2::Cpu &c) {
    std::int32_t type = -1;
    std::uint32_t skin = 0;
    if (!on() || !radio_chased(arg(c, 4), &type, &skin) || type < 64 || !find(type)) return false;
    if (ps2::ld32(entry_of(type) + 0x538u) == 1u) return false;
    returns(c, 0xFFFFFFFFu);
    return true;
}

// tPursuit::GetChasedCarColour(this): one of ours in a paint of its own - that paint's colour
bool radio_colour_hook(ps2::Cpu &c) {
    std::int32_t type = -1;
    std::uint32_t skin = 0, shown = 0;
    g_radio_type = -1;
    radio_list();
    if (!on() || !radio_chased(arg(c, 4), &type, &skin)) return false;
    g_radio_type = type;
    const char *why = "", *paint = "";
    const int colour = type >= 64 ? radio_colour(type, skin, &why, &shown, &paint) : -1;
    if (colour < 0) return false;
    static std::int32_t told_type = -1;
    static std::uint32_t told_skin = 0;
    if (told_type != type || told_skin != skin) {
        told_type = type, told_skin = skin;
        std::fprintf(stderr, "[radio] car %d, skin %u (%s, #%06X): the police call it %s by %s\n", static_cast<int>(type), skin, paint, shown, kRadioColours[colour], why);
    }
    returns(c, 1u << colour);
    return true;
}

// speech::mgr_t::raiseBeginPursuitIdGeneral(this, cop, racerVehicleApproximateDescription_t, colour): one of ours of the top class (CarClass
// +0xE6 0 = A) is an "exotic" (2), every other a "sports car" (1, what the game passes); then the game's own. (The lead 2026-12-28: "keep
// exotic", after an hour of "sports car" for all while no line was heard at all: the SPU2 dropped it, D3.)
// NFS_RADIO_EXOTIC=0: every one a "sports car" (the comparison)
bool radio_exotic(std::int32_t type) {
    static const bool off = [] { const char *v = std::getenv("NFS_RADIO_EXOTIC"); return v && *v == '0'; }();
    return !off && ps2::ld8(entry_of(type) + 0xE6u) == 0u;
}

bool radio_general(ps2::Cpu &c) {
    const std::int32_t type = g_radio_type;
    if (!on() || type < 64 || !find(type)) return false;
    const bool exotic = radio_exotic(type);
    static const bool log = std::getenv("NFS_RADIO_LOG") != nullptr;
    if (log) std::fprintf(stderr, "[radio] frame %llu: \"%s %s\" (car %d, colour bits 0x%X)\n", static_cast<unsigned long long>(ps2::frame_count()),
                          "<colour>", exotic ? "exotic" : "sports car", static_cast<int>(type), static_cast<unsigned>(arg(c, 7)));
    if (exotic) c.r[6].sd[0] = 2;
    return false;
}

// NFS_RADIO_COLOURS=1: every paint of our cars and what the police call it, once at the first race (to check the list by eye)
void radio_list() {
    static bool done = false;
    if (done) return;
    done = true;
    if (!std::getenv("NFS_RADIO_COLOURS")) return;
    for (const NewCar &n : kNew) {
        const bool exotic = radio_exotic(n.type);
        for (std::uint32_t k = 0; k < std::max<std::uint32_t>(n.paints ? n.num_paints : 1u, 1u); ++k) {
            const char *why = "", *paint = "";
            std::uint32_t shown = 0;
            const std::uint32_t skin = n.paints ? n.paints[k].skin : static_cast<std::uint32_t>(n.skin);
            const int colour = radio_colour(n.type, skin, &why, &shown, &paint);
            if (colour >= 0) std::fprintf(stderr, "[radio list] car %d %s | %s | #%06X | %s %s | by %s\n", static_cast<int>(n.type), n.what, paint, shown, kRadioColours[colour], exotic ? "exotic" : "sports car", why);
            else std::fprintf(stderr, "[radio list] car %d %s | skin %u | the shipped row's colour | %s\n", static_cast<int>(n.type), n.what, skin, exotic ? "exotic" : "sports car");
        }
    }
}

}  // namespace native::new_cars
NFS_NATIVE(game::tPursuit_GetExactVehicleDescription_hook, "tPursuit::GetExactVehicleDescription", native::new_cars::radio_exact_description);
NFS_NATIVE(game::tPursuit_GetChasedCarColour_hook, "tPursuit::GetChasedCarColour", native::new_cars::radio_colour_hook);
NFS_NATIVE(game::speech_mgr_raiseBeginPursuitIdGeneral_hook, "speech::mgr_t::raiseBeginPursuitIdGeneral", native::new_cars::radio_general);
NFS_NATIVE(game::ChooseLoadableTextures_hook, "ChooseLoadableTextures", native::new_cars::choose_hud_textures);
NFS_NATIVE(game::CarRenderInfo_RenderDashboard_hook, "CarRenderInfo::RenderDashboard", native::new_cars::render_dashboard);

NFS_NATIVE(game::LoaderCarInfo_hook, "LoaderCarInfo", native::new_cars::loader_car_info);
NFS_NATIVE(game::CarListSort_hook, "CarListSort", native::new_cars::car_list_sort);
NFS_NATIVE(game::UnloaderCarInfo_hook, "UnloaderCarInfo", native::new_cars::unloader_car_info);
NFS_NATIVE(game::InitCarInfo_hook, "InitCarInfo", native::new_cars::init_car_info);
NFS_NATIVE(game::GetAccelerationTable_hook, "GetAccelerationTable", native::new_cars::get_acceleration_table);
NFS_NATIVE(game::FrontendPlayerInfo_GetCarStatus_hook, "FrontendPlayerInfo::GetCarStatus", native::new_cars::get_car_status);
NFS_NATIVE(game::FrontendPlayerInfo_SetCarAvailability_hook, "FrontendPlayerInfo::SetCarAvailability", native::new_cars::set_car_availability);
NFS_NATIVE(game::FrontendPlayerInfo_BuildRideInfo_hook, "FrontendPlayerInfo::BuildRideInfo", native::new_cars::build_ride_info);
NFS_NATIVE(game::FrontendPlayerInfo_GetSelectedRideInfo_hook, "FrontendPlayerInfo::GetSelectedRideInfo", native::new_cars::get_selected_ride_info);
NFS_NATIVE(game::EventInfo_SetSelectedCar_hook, "EventInfo::SetSelectedCar", native::new_cars::event_set_selected_car);
NFS_NATIVE(game::tCarLogoAnimation_StartTexture_hook, "tCarLogoAnimation::StartTexture", native::new_cars::event_logo_next);
NFS_NATIVE(game::tCarLogoAnimation_SetEvent_hook, "tCarLogoAnimation::SetEvent", native::new_cars::event_logos);
NFS_NATIVE(game::VisibleCarSet_ctor_hook, "VisibleCarSet::VisibleCarSet", native::new_cars::visible_car_set);
NFS_NATIVE(game::CarSelector_UpdateThumbnails_hook, "CarSelector::UpdateThumbnails", native::new_cars::update_thumbnails);
NFS_NATIVE(game::CarSelector_UpdateSwatches_hook, "CarSelector::UpdateSwatches", native::new_cars::update_swatches);
NFS_NATIVE(game::VisibleCar_NextSkin_hook, "VisibleCar::NextSkin", native::new_cars::next_skin);
NFS_NATIVE(game::VisibleCar_PrevSkin_hook, "VisibleCar::PrevSkin", native::new_cars::prev_skin);
NFS_NATIVE(game::GetUsedCarTextureInfo_hook, "GetUsedCarTextureInfo", native::new_cars::used_car_texture_info);
NFS_NATIVE(game::GenerateRandomRideInfo_hook, "GenerateRandomRideInfo", native::new_cars::generate_random_ride_info);
NFS_NATIVE(game::RaceParameters_AreThereTooManyUniqueCarGeometries_hook, "RaceParameters::AreThereTooManyUniqueCarGeometries", native::new_cars::too_many_unique_geometries);

namespace native::new_cars {
// the skin (paint) the player chose for one of our cars in the car select; -1: not one of ours (LAN: sent to the other devices with the car)
int lan_skin(std::int32_t type) {
    const NewCar *n = find(type);
    return n && on() ? static_cast<int>(selected_skin(*n)) : -1;
}
int lan_ride_type(std::int32_t type, std::uint8_t skin) {
    if (on())
        for (const NewCar &n : kNew)
            if (fred_type(n) == type && fred_skin(n) == skin) return n.type;
    return type;
}
// the cars' names as the game shows them (CarTypeInfo::GetFullName, a game call: asked once, from a hook - lan_names), by car type
char g_lan_names[kNumGameCars + kMaxNew][33];
bool g_lan_names_read = false;
bool lan_names(ps2::Cpu &c) {
    if (g_lan_names_read) return true;
    if (!ps2::ld32(kArrayPtr)) return false;
    for (std::uint32_t type = 0; type < kNumGameCars + kMaxNew; ++type) {
        const std::uint32_t entry = ps2::ld32(kArrayPtr) + type * kInfoSize;
        g_lan_names[type][0] = 0;
        if (!ps2::ld8(entry) || ps2::ld32(entry + 0x538u) != 0u || ps2::ld8(entry + 0x40u) == 0) continue;
        const std::uint32_t name = call(c, game::CarTypeInfo_GetFullName, {entry});
        if (name < 0x100000u || name >= 0x8000000u) continue;
        for (std::uint32_t i = 0; i < 32; ++i) {
            const char ch = static_cast<char>(ps2::ld8(name + i));
            g_lan_names[type][i] = ch, g_lan_names[type][i + 1] = 0;
            if (!ch) break;
        }
    }
    return g_lan_names_read = true;
}

int lan_cars(LanCar *out, int max) {
    int n = 0;
    if (!ps2::ld32(kArrayPtr)) return 0;
    for (std::int32_t type = 0; n < max && type < static_cast<std::int32_t>(kNumGameCars) + static_cast<std::int32_t>(kMaxNew); ++type) {
        const std::uint32_t entry = ps2::ld32(kArrayPtr) + static_cast<std::uint32_t>(type) * kInfoSize;
        LanCar c;
        c.type = type;
        for (std::uint32_t i = 0; i < 32; ++i) c.name[i] = static_cast<char>(ps2::ld8(entry + i));
        if (!c.name[0]) continue;
        // (a racer's car the game lists, as generate_random_ride_info's: UsageType +0x538 racer 0, +0x40 set - a pursuit version has a class by its name
        // but is a cop's: "VIPERGTSHP" chosen gave player 1 another car, 2026-12-22)
        if (ps2::ld32(entry + 0x538u) != 0u || ps2::ld8(entry + 0x40u) == 0) continue;
        const char *cls = native::car_classes::of(type, c.name);
        if (!cls) continue;
        c.cls = native::car_classes::index_of(cls);
        // our cars: their own name (the CarTypeName is the game car's whose name-built assets they use: "VIPERGTS" for the S2000)
        if (g_lan_names_read && g_lan_names[type][0]) std::snprintf(c.name, sizeof c.name, "%s", g_lan_names[type]);
        else if (type >= 64) {
            const char *own = nullptr;
            for (const ShortName &sn : kShortNames)
                if (sn.type == type) own = sn.name;
            if (const NewCar *nc = find(type); !own && nc) own = nc->name ? nc->name : nc->what;
            if (own) {
                if (std::strncmp(own, "the ", 4) == 0) own += 4;
                std::snprintf(c.name, sizeof c.name, "%s", own);
            }
        }
        out[n++] = c;
    }
    return n;
}
}  // namespace native::new_cars
