// (H109) copies of flailer screens (flailer_clone.hpp).

#include "flailer_clone.hpp"

#include "game/game.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <cstdio>
#include <initializer_list>

namespace native::flailer_clone {

namespace {

constexpr std::uint32_t kGroupId = 0x80010201u, kScreenId = 0x10203u;
constexpr std::uint32_t kScreenVisible = 0x1Eu;                                                  // FlailerScreenChunk::Visible (0 shown, 1 not)
constexpr std::uint32_t kVisibleScreens = 0xE8u;                                                 // FlailerRenderManager::pVisibleFlailerScreens[8]
constexpr std::uint32_t kObjectList = 0x20u, kStrip = 0x2Cu, kDirty = 0x2Bu, kNameHash = 0x08u;  // FlailerScreenChunk / FlailerObjectChunk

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

}  // namespace

std::uint32_t make(ps2::Cpu &c, std::uint32_t source, std::uint32_t hash, std::uint32_t block, std::uint32_t name, const char (&label)[8],
                   const char *who) {
    const std::uint32_t group = source - 16u;
    if (ps2::ld32(group) != kGroupId || ps2::ld32(source - 8u) != kScreenId) {
        std::fprintf(stderr, "[flailer] screen %08X: not where its chunk group should be (no %s)\n", ps2::ld32(source + kNameHash), who);
        return 0;
    }
    release(c, block);
    const std::uint32_t bytes = ps2::ld32(group + 4) + 8u;
    for (std::uint32_t i = 0; i < 8; ++i) ps2::st8(name + i, static_cast<std::uint8_t>(label[i]));
    const std::uint32_t room = call(c, game::bMalloc, {bytes, name, 0u, 0x10u});
    if (!room) {
        std::fprintf(stderr, "[flailer] screen %08X: no memory for its copy (%u bytes; no %s)\n", ps2::ld32(source + kNameHash), bytes, who);
        return 0;
    }
    ps2::st32(block, room);
    for (std::uint32_t i = 0; i < bytes; i += 4) ps2::st32(room + i, ps2::ld32(group + i));
    std::uint32_t copy = 0;
    for (std::uint32_t h = room + 8u; h < room + bytes;) {
        const std::uint32_t id = ps2::ld32(h), size = ps2::ld32(h + 4), item = h + 8u;
        if (id == kScreenId) {  // after its original in the project's screen list, its own empty object list
            copy = item;
            const std::uint32_t next = ps2::ld32(source);
            ps2::st32(copy, next), ps2::st32(copy + 4, source);
            ps2::st32(next + 4, copy), ps2::st32(source, copy);
            ps2::st32(copy + kNameHash, hash);
            ps2::st16(copy + kScreenVisible, 1);  // not shown yet (as the loader leaves a screen: the original's state was copied)
            ps2::st32(copy + kObjectList, copy + kObjectList), ps2::st32(copy + kObjectList + 4, copy + kObjectList);
        } else if (copy) {  // an object: at the end of the copy's list, no strip yet
            const std::uint32_t list = copy + kObjectList, last = ps2::ld32(list + 4);
            ps2::st32(last, item), ps2::st32(list + 4, item);
            ps2::st32(item + 4, last), ps2::st32(item, list);
            ps2::st32(item + kStrip, 0);
            ps2::st8(item + kDirty, 1);  // its strip made at the next render (unchanging objects are drawn from their strip)
        }
        h = item + size;
    }
    if (!copy) return 0;
    call(c, game::FlailerScreenChunk_UpdateLanguageText, {copy});
    std::fprintf(stderr, "[flailer] %s: a copy of screen %08X (%u bytes)\n", who, ps2::ld32(source + kNameHash), bytes);
    return copy;
}

void release(ps2::Cpu &c, std::uint32_t block) {
    const std::uint32_t room = ps2::ld32(block);
    if (!room) return;
    const std::uint32_t copy = room + 16u;  // (the group's bChunk header, then the screen chunk's: as make() lays it out)
    if (ps2::ld32(room + 8u) == kScreenId && call(c, game::FindFlailerScreen, {ps2::ld32(copy + kNameHash)}) == copy) {
        call(c, game::FlailerRenderManager_SetScreenVisibility, {game::TheFlailerRenderManager, copy, 1u});
        const std::uint32_t next = ps2::ld32(copy), prev = ps2::ld32(copy + 4);
        ps2::st32(prev, next), ps2::st32(next + 4, prev);
    }
    for (std::uint32_t i = 0; i < 8; ++i) {
        const std::uint32_t at = game::TheFlailerRenderManager + kVisibleScreens + 4u * i;
        if (ps2::ld32(at) == copy) ps2::st32(at, 0);
    }
    call(c, game::bFree, {room});
    ps2::st32(block, 0);
}

}  // namespace native::flailer_clone
