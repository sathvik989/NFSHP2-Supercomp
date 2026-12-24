#pragma once

// H107 (the lead 2026-11-17): the restructured car classes, Modern mode: E, D2, D1, C2, C1, B, A (slowest to fastest), from
// the lead's roster sheet (Road_Cars_Final_Master_57_v10.xlsx). The game's own CarClass (CarTypeInfo +0xE6: 0 A .. 4 E,
// which the card's record tables go by) is left as it is; these seven live here and drive the car select's tile borders,
// the Championship's new events and the event configurator (scripts/event_editor.py reads this file too: keep its tables'
// one-entry-per-line form).

#include <cstdint>
#include <cstring>

namespace native::car_classes {

// slowest to fastest; their tile border colours (0xRRGGBB; the lead: A navy, B red, C1 orange, C2 purple, D1 sage, D2 green,
// E teal: A / E / old B / old C / old D the game's own frame colours, red and purple new ones in their tone)
inline constexpr const char *kNames[] = {"E", "D2", "D1", "C2", "C1", "B", "A"};
inline constexpr std::uint32_t kBorder[] = {
    0x35B5BF,  // E  teal (the game's E)
    0x3E6C2B,  // D2 green (the game's D)
    0x9DAA8F,  // D1 sage (the game's C)
    0x7B4FA3,  // C2 purple (new)
    0xE88F36,  // C1 orange (the game's B)
    0xC8423A,  // B  red (new)
    0x2B3D7C,  // A  navy (the game's A)
};
inline constexpr int kCount = 7;

// the game's own cars by CarTypeName (an "HP" edition is its base car's class; cops / traffic: none)
struct ByName {
    const char *name, *cls;
};
inline constexpr ByName kGameCars[] = {
    {"CORVETTE", "C1"},
    {"VIPERGTS", "C1"},
    {"CLK_GTR", "A"},
    {"MCLAREN", "A"},
    {"MCLARENLM", "A"},
    {"MUSTANG", "C2"},
    {"TS50", "D2"},
    {"HOLDEN", "D1"},
    {"CARRERAGT", "B"},
    {"BMWM5", "D1"},
    {"BMWZ8", "C2"},
    {"SPIDER", "C1"},  // (the lead 2026-11-17: C1, over the sheet's C2; its HP edition too)
    {"F50", "B"},
    {"BARCHETTA", "C2"},
    {"JAGUAR", "D1"},
    {"VANQUISH", "C2"},
    {"VAUXHALL", "E"},
    {"OPEL", "E"},
    {"911TURBO", "C1"},
    {"ELISE", "E"},
    {"CL55AMG", "D2"},
    {"DIABLO", "B"},
    {"MURCIELAGO", "B"},
};
// our added cars by car type (new_cars.cpp kNew / roster); a car cut from the roster has none
struct ByNumber {
    int number;
    const char *cls;
};
inline constexpr ByNumber kAddedCars[] = {
    {64, "C1"},   // 360 Spider NFS Edition (the 360's: C1, the lead 2026-11-17)
    {65, "D1"},   // BMW M5 NFS Edition (the M5's)
    {66, "C2"},   // BMW Z8 NFS Edition (the Z8's)
    {67, "C1"},   // Porsche 911 GT3 (the 911 Turbo's)
    {68, "B"},    // Pagani Zonda C12S
    {70, "B"},    // Volkswagen W12 Nardo
    {71, "C1"},   // BMW M3 GTR
    {78, "E"},    // Mercedes-Benz SLK 230 Kompressor
    {79, "D2"},   // Lotus Elise Sport 190
    {82, "D2"},   // Toyota Supra RZ
    {86, "D2"},   // Honda S2000 Type V
    {92, "D2"},   // Renault Clio Sport V6 24V
    {99, "C2"},   // Lotus Esprit Sport 350
    {101, "C2"},  // Subaru Impreza 22B-STi Version
    {102, "C2"},  // Honda NSX Type S Zero
    {104, "C1"},  // TVR Tuscan Speed 6
    {105, "C1"},  // Nismo Skyline GT-R R-Tune
    {106, "C1"},  // Nismo 400R
    {108, "B"},   // RUF CTR2
    {109, "B"},   // Jaguar XJ220
    {110, "B"},   // Dodge Viper GTS-R Concept
    {113, "D2"},  // Mercedes-Benz 190 E 2.5-16 Evolution II (H108, GT4; the lead 2026-12-13: up a class, from E)
    {114, "B"},   // Saleen S7 (H108 batch, GT4)
    {115, "B"},   // Ford GT Concept (H108 batch, GT4)
    {116, "C1"},  // Cizeta V16T (H108 batch, GT4)
    {117, "C1"},  // Callaway C12 (H108 batch, GT4)
    {118, "C2"},  // Aston Martin V8 Vantage (H108 batch, GT4)
    {119, "C2"},  // Mercedes-Benz SL 55 AMG (H108 batch, GT4)
    {120, "C2"},  // Chevrolet Corvette ZR-1 (H108 batch, GT4)
    {123, "C2"},  // Mazda RX-7 Spirit R Type A (H108 batch, GT4)
    {124, "D1"},  // Mercedes-Benz E 55 AMG (H108 batch, GT4)
    {125, "D1"},  // Audi RS 6 (H108 batch, GT4)
    {126, "D1"},  // Lotus Carlton (H108 batch, GT4)
    {127, "D2"},  // Opel Speedster Turbo (H108 batch, GT4)
    {128, "D2"},  // BMW M Coupe (H108 batch, GT4)
    {129, "E"},   // Hommell Berlinette R/S Coupe (H108 batch, GT4)
    // (130, the Supra RZ with GT4's body: cut 2026-11-19 - car 82 itself wears GT4's body now)
    {137, "B"},   // BMW M3 GTR Race Car (H108 batch, GT4)
    {138, "C2"},  // Mazda RX-7 Type R Bathurst R (H108 batch, GT4)
    {139, "A"},  // Ford GT90 (H160, Ford Street Racing)
    {140, "C2"},  // Mitsubishi Lancer Evolution IV GSR (H108 batch, GT4)
};

// the class's index (0 E .. 6 A), -1 none
inline int index_of(const char *cls) {
    for (int i = 0; cls && i < kCount; ++i)
        if (std::strcmp(cls, kNames[i]) == 0) return i;
    return -1;
}
// a car's class: by its number for our cars (>= 64), else by its CarTypeName ("...HP": its base's); nullptr none
inline const char *of(int car_type, const char *type_name) {
    if (car_type >= 64) {
        for (const ByNumber &c : kAddedCars)
            if (c.number == car_type) return c.cls;
        return nullptr;
    }
    if (!type_name) return nullptr;
    char base[32] = {};
    std::strncpy(base, type_name, sizeof base - 1);
    const std::size_t n = std::strlen(base);
    if (n > 2 && std::strcmp(base + n - 2, "HP") == 0) base[n - 2] = 0;
    for (const ByName &c : kGameCars)
        if (std::strcmp(c.name, base) == 0) return c.cls;
    return nullptr;
}
// the game's own CarClass letter a class collapses to (EventInfo::nClass: 1 A .. 5 E)
inline int game_class(const char *cls) {
    return !cls ? 5 : cls[0] == 'A' ? 1 : cls[0] == 'B' ? 2 : cls[0] == 'C' ? 3 : cls[0] == 'D' ? 4 : 5;
}

}  // namespace native::car_classes
