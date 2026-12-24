#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::events {

// (H104, the lead 2026-11-16) the Championship tree's new events, besides the game's 32: BLUE (b) between two neighbouring
// green (game) events of a row, unlocked when BOTH are passed; YELLOW (y) at the row's right end, unlocked when every green
// and blue event of its row is passed. The lead's layout (g = the game's events in their art rows):
//     row 1:  g                  y
//     row 2:  g   b   g          y        (that b is S1)
//     row 3:  g b g b g b g b g  y
//     row 4:  g b g b g b g b g b g  y
//     row 5:  g b g b g b g b g b g b g  y
//     row 6:  g b g b g b g b g b g  y
//     row 7:  b g   b   g b        y      (H107: the outer two open on their one neighbour)
// Numbers 33..61 in reading order over b and y, then (H107) 62 / 63: row 7's outer A's. Names (extra_label): a blue its class,
// the yellows S1..S7. Classes (H107, the lead 2026-11-17: E D2 D1 C2 C1 B A): see the table. All races (nType 0: one byte of
// the card's Championship state each: 215 + 29 of its 256 bytes).
struct ExtraEvent {
    std::int8_t number;  // EventInfo::nNumber
    char kind;           // 'b' blue, 'y' yellow
    std::int8_t row;     // the art row, 1 = event 1's (Generation = row - 1)
    std::int8_t left;    // b: the green event on its left (0: none, H107: row 7's outer A's); y: its row's first green event
    std::int8_t right;   // b: the green event on its right (0: none); y: its row's last green event (the row's greens: left..right)
    const char *car_class;  // (H107) one of car_classes.hpp's seven: "E" "D2" "D1" "C2" "C1" "B" "A" (its name too, if blue)
};
inline constexpr ExtraEvent kExtraEvents[] = {
    {33, 'b', 2, 2, 3, "E"},
    {34, 'y', 1, 1, 1, "E"},     // S1
    {35, 'y', 2, 2, 3, "E"},     // S2
    {36, 'b', 3, 4, 5, "E"},    {37, 'b', 3, 5, 6, "D2"},   {38, 'b', 3, 6, 7, "D2"},   {39, 'b', 3, 7, 8, "D2"},
    {40, 'y', 3, 4, 8, "D2"},    // S3
    {41, 'b', 4, 9, 10, "D1"},  {42, 'b', 4, 10, 11, "D1"}, {43, 'b', 4, 11, 12, "D1"}, {44, 'b', 4, 12, 13, "C2"},
    {45, 'b', 4, 13, 14, "C2"},
    {46, 'y', 4, 9, 14, "C2"},   // S4
    {47, 'b', 5, 15, 16, "C2"}, {48, 'b', 5, 16, 17, "C2"}, {49, 'b', 5, 17, 18, "C1"}, {50, 'b', 5, 18, 19, "C1"},
    {51, 'b', 5, 19, 20, "C1"}, {52, 'b', 5, 20, 21, "C1"},
    {53, 'y', 5, 15, 21, "C1"},  // S5
    {54, 'b', 6, 22, 23, "B"},  {55, 'b', 6, 23, 24, "B"},  {56, 'b', 6, 24, 25, "B"},  {57, 'b', 6, 25, 26, "B"},
    {58, 'b', 6, 26, 27, "B"},
    {59, 'y', 6, 22, 27, "B"},   // S6
    {60, 'b', 7, 28, 29, "A"},
    {61, 'y', 7, 28, 29, "A"},   // S7
    {62, 'b', 7, 0, 28, "A"},   // (H107) left of 28: opens when 28 is passed
    {63, 'b', 7, 29, 0, "A"},   // (H107) right of 29: opens when 29 is passed
};
inline constexpr int kFirstExtra = 33, kExtraCount = sizeof kExtraEvents / sizeof kExtraEvents[0];
static_assert(kExtraCount == 31 && kExtraEvents[kExtraCount - 1].number == kFirstExtra + kExtraCount - 1);
// (H106) an event's car class now: the configurator's (event_editor/championship.txt, events.cpp) or the table's; nullptr: none
const char *event_class(int number);
// the Custom tree (EVENTS.md section 5): loaded (events in event_editor/custom.txt); open it as the main menu's CUSTOM EVENTS
// does (track_editor_menu.cpp); off at the main menu's next highlight
bool custom_ready();
void open_custom(ps2::Cpu &c);  // (sets it up; the main menu then goes on as for WORLD RACING)
bool cops_off_event(ps2::Cpu &c);
void custom_off();
// (the lead 2026-11-17, H107) its name on the box and in the blurb: a blue one its car class ("D2"); a yellow one "S" numbered
// from the top, S1 (row 1) .. S7 (row 7). Into `out` (>= 4 chars).
inline void extra_label(int number, char *out) {
    out[0] = 0;
    if (number < kFirstExtra || number >= kFirstExtra + kExtraCount) return;
    const ExtraEvent &e = kExtraEvents[number - kFirstExtra];
    if (e.kind == 'b') {
        const char *c = event_class(number);
        int i = 0;
        for (; c && c[i] && i < 3; ++i) out[i] = c[i];
        out[i] = 0;
        return;
    }
    int n = 1;
    for (const ExtraEvent &o : kExtraEvents)
        if (o.kind == 'y' && o.row < e.row) ++n;
    out[0] = 'S', out[1] = static_cast<char>('0' + n), out[2] = 0;
}
// (the lead 2026-12-13, rewards) the events file's rewards (events.cpp) for a car type / a track and direction (0 forward,
// 1 backward), while the event trees are loaded: 0 none; else 4 | bit 0 (one is earned) | bit 1 (one says "or the game's
// own condition"). hide_file_rewards: the game's events' reward lists as the disc has them (to ask the game its own answer).
int file_reward(ps2::Cpu &c, bool track, int item, int dir);
void hide_file_rewards(bool hide);
// the entry of event `number` (nullptr: a game event)
inline const ExtraEvent *extra_event(int number) {
    return number >= kFirstExtra && number < kFirstExtra + kExtraCount ? &kExtraEvents[number - kFirstExtra] : nullptr;
}

// (M-102 / H102) the custom Championship event S1's texts (events.cpp: event 33) for GetTranslatedString (0: not one of ours)
std::uint32_t text(std::uint32_t id);
// (M-102) S1's leaf is being drawn now (compose.cpp: its "unlocked" panel texture drawn with green and blue swapped)
bool s1_drawing();
// (H104) a yellow new event's leaf is being drawn now (its "unlocked" panel texture with red set from green: yellow)
bool yellow_drawing();
// FlailerTextChunk::SetString's arguments (modern_memory.cpp's hook, first): S1's box number "33" -> "S1"
void s1_set_string(ps2::Cpu &c);

}  // namespace native::events
