// The save's CARS part (H161, SAVE_SYSTEM_PLAN.md section 3): which of our cars stands behind every {car, skin} the game's own save holds for one.
//
// Fred (the game's save) never holds a car past its 64: each of ours is kept there as a car of the game in a skin that car never offers (new_cars.cpp), a pair
// of its own. The pair is all that says which car it is - so if a later version keeps a car as another pair, every save made before would turn into the
// wrong car. CARS is the table of the day the save was made: at a load each pair it names is taken over to the one of today.
// Where Fred holds cars: the two players' choice per game mode (RideInfoByGameMode[11]) and the car picked in a tournament's or a knockout's state (the two
// event trees). The records hold none (none are made with our cars).
// Text: "cars 1", then a line per car: our type, the game's car, its skin.

#include "new_cars.hpp"
#include "save_file.hpp"

#include "game/game.hpp"

#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cstdio>
#include <map>
#include <sstream>
#include <string>
#include <utility>

namespace native::save_cars {
namespace {

using Pair = std::pair<std::int32_t, std::int32_t>;

std::optional<native::save_file::Bytes> make() {
    std::string s = "cars 1\n";
    for (const native::new_cars::KeptAs &k : native::new_cars::kept_as()) s += std::to_string(k.type) + " " + std::to_string(k.model) + " " + std::to_string(k.skin) + "\n";
    return native::save_file::Bytes(s.begin(), s.end());
}

void restore() {
    const std::uint32_t fred = native::save_file::loading_fred();
    const auto kept = native::save_file::saved("CARS", ".no_such_file");
    if (!fred || !kept) return;
    std::map<std::int32_t, Pair> today;
    for (const native::new_cars::KeptAs &k : native::new_cars::kept_as()) today[k.type] = {k.model, k.skin};
    std::istringstream in(std::string(kept->begin(), kept->end()));
    std::string word;
    int version = 0;
    if (!(in >> word >> version) || word != "cars" || version != 1) return;
    std::map<Pair, Pair> moved;  // the pair of that day -> today's, where they differ
    for (std::int32_t type, model, skin; in >> type >> model >> skin;)
        if (const auto it = today.find(type); it != today.end() && it->second != Pair{model, skin}) moved[{model, skin}] = it->second;
    if (moved.empty()) return;
    int changed = 0;
    for (std::uint32_t player = 0; player < 2; ++player)
        for (std::uint32_t mode = 0; mode < 11; ++mode) {
            const std::uint32_t ride = fred + 0x10738u + player * 0x6D0u + 0x674u + mode * 8u;  // RideInfo: +0 the car, +5 the skin
            const auto it = moved.find({static_cast<std::int32_t>(ps2::ld32(ride)), ps2::ld8(ride + 5)});
            if (it == moved.end()) continue;
            ps2::st32(ride, static_cast<std::uint32_t>(it->second.first)), ps2::st8(ride + 5, static_cast<std::uint8_t>(it->second.second)), ++changed;
        }
    // EventTree: +0x3C its EventInfo[] (0xBC each), +0x44 how many. EventInfo: +4 its state, inside Fred; +0x29 3 a tournament, 4 a knockout. Both states: +8 the
    // car (int16), +10 the skin
    for (const std::uint32_t tree_at : {game::pUltimateTree, game::pHotPursuitTree}) {
        const std::uint32_t tree = ps2::ld32(tree_at);
        if (!tree) continue;
        const std::uint32_t events = ps2::ld32(tree + 0x3C), count = ps2::ld32(tree + 0x44);
        for (std::uint32_t k = 0; k < count && count < 256; ++k) {
            const std::uint32_t event = events + k * 0xBCu, state = ps2::ld32(event + 4), type = ps2::ld8(event + 0x29);
            if ((type != 3 && type != 4) || state < game::Fred || state + 12 > game::Fred + 0x114E0u) continue;
            const std::uint32_t at = fred + (state - game::Fred);
            const auto it = moved.find({static_cast<std::int16_t>(ps2::ld16(at + 8)), ps2::ld8(at + 10)});
            if (it == moved.end()) continue;
            ps2::st16(at + 8, static_cast<std::uint16_t>(it->second.first)), ps2::st8(at + 10, static_cast<std::uint8_t>(it->second.second)), ++changed;
        }
    }
    std::fprintf(stderr, "[save] cars kept another way since this save was made: %zu, %d places in it put right\n", moved.size(), changed);
}

const bool g_feature = native::save_file::feature("CARS", make, restore);

}  // namespace
}  // namespace native::save_cars
