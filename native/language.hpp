#pragma once

// The game's languages on every disc (H172, REGIONAL_PLAN.md; the lead, 2026-12-28: every region's disc runs the US way, the language
// choice is given by us - for US-disc players too, whose disc carries every language as well).

#include "ps2/cpu.hpp"

namespace native::language {

inline constexpr int kCount = 6;  // e_Languages 0 English, 1 French, 2 German, 3 Italian, 4 Spanish, 5 Swedish (6 / 7: the developers')
extern const char *const kKey;    // settings.ini's line: NFS_LANGUAGE=english | french | german | italian | spanish | swedish
const char *name(int language);   // the line's value
int current();                    // the game's language now (TheLanguageManager; English while it has none)
bool european_disc();             // the disc asked for PAL (its PAL.TAG): a European one
// one of OUR added texts in the game's language now: language_texts.inc's line for it, else the English given (the key)
const char *tr(const char *english);

}  // namespace native::language
