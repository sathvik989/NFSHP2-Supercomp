#pragma once

// An object's identity for caches (the lead 2026-12-15: "the underlying problem not symptom"): a decoded mesh or texture
// keyed by its ADDRESS is mistaken for whatever is made at that address after it is freed - at once on the console's
// allocator (the car select's colours changing on a return visit, boot 9), rarely on the PC's. ObjectId is a number never
// given twice in a run: made with the object, a NEW one for every copy (a copy may be changed after: gt3_body.cpp's plate
// textures), so a cache keyed by it can never answer for a different object. Key caches by .id, never by the address of
// something they do not own.

#include <atomic>
#include <cstdint>

namespace native {

struct ObjectId {
    std::uint64_t id;
    ObjectId() noexcept : id(next()) {}
    ObjectId(const ObjectId &) noexcept : id(next()) {}
    ObjectId &operator=(const ObjectId &) noexcept {
        id = next();
        return *this;
    }
    static std::uint64_t next() noexcept {
        static std::atomic<std::uint64_t> counter{1};
        return counter.fetch_add(1, std::memory_order_relaxed);
    }
};

}
