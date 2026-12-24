#pragma once

// (H109) a copy of a loaded flailer screen under a hash of its own (the HUDs of players 3 / 4: hud4.cpp; their car select
// screens: frontend4.cpp), made the way LoaderFlailerChunk links the game's: the screen's chunk group (0x80010201: the
// screen chunk 0x10203, then its objects, each after its bChunk header) is copied whole into a block of the game's heap
// (bMalloc), the copy's screen is put after its original in the original's project, its objects into its own ObjectList
// (their FlailerStrip 0: made when first drawn), then FlailerScreenChunk::UpdateLanguageText as the loader does.

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::flailer_clone {

// The copy of screen `source` (a FlailerScreenChunk, FindFlailerScreen's) as `hash`, not shown yet; 0 when the source is
// not where its chunk group should be or no memory is left. `block` (guest uint32) holds the copy's heap block: a block
// already there (an earlier copy, its source unloaded since, so no project holds it) is taken off the visible screens and
// freed first. `name` (guest char[8]) receives `label` (bMalloc keeps the pointer). `who` names it in the log.
std::uint32_t make(ps2::Cpu &c, std::uint32_t source, std::uint32_t hash, std::uint32_t block, std::uint32_t name, const char (&label)[8],
                   const char *who);

// The copy held in `block` freed (the block set to 0): taken off the visible screens; while its project is still loaded
// (FindFlailerScreen finds it), hidden as UnloaderFlailerChunk hides a project's screens (its objects' strips go) and
// unlinked. A project unloaded already hid it (the copy is in its screen list). Nothing held: nothing done.
void release(ps2::Cpu &c, std::uint32_t block);

}  // namespace native::flailer_clone
