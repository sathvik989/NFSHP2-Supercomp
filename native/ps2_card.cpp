// The PS2 memory card's file system (ps2_card.hpp): pages of 512 bytes, with 16 bytes of ECC after each in a raw image (8,650,752 bytes; 8,388,608 without).
// Page 0 is the superblock: page size +0x28, pages in a cluster +0x2A, the first data cluster +0x34, the root folder's cluster +0x3C, the clusters of the
// allocation table's index +0x50 (32). A folder entry is 512 bytes: mode (0x8000 in use, 0x20 a folder, 0x10 a file), +4 bytes (a folder: entries),
// +0x10 its first cluster, +0x40 its name.

#include "ps2_card.hpp"

#include <algorithm>
#include <cstring>

namespace native::ps2_card {
namespace {

using Bytes = std::vector<std::uint8_t>;

struct Card {
    const Bytes &b;
    std::size_t page = 528, cluster_pages = 2, first = 0;
    std::uint32_t root = 0;
    std::uint8_t super[512] = {};

    explicit Card(const Bytes &bytes) : b(bytes) {}
    static std::uint32_t le32(const std::uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<std::uint32_t>(p[3]) << 24; }
    static std::uint32_t le16(const std::uint8_t *p) { return static_cast<std::uint32_t>(p[0] | p[1] << 8); }

    bool open() {
        if (b.size() < 512 || std::memcmp(b.data(), "Sony PS2 Memory Card Format ", 28) != 0) return false;
        std::memcpy(super, b.data(), 512);
        if (le16(super + 0x28) != 512) return false;
        cluster_pages = le16(super + 0x2A);
        if (cluster_pages != 2) return false;
        const std::size_t pages = static_cast<std::size_t>(le32(super + 0x30)) * cluster_pages;
        page = b.size() >= pages * 528 ? 528 : 512;
        first = le32(super + 0x34), root = le32(super + 0x3C);
        return pages != 0 && b.size() >= pages * page;
    }
    bool cluster(std::size_t n, std::uint8_t *to) const {
        for (std::size_t k = 0; k < cluster_pages; ++k) {
            const std::size_t at = (n * cluster_pages + k) * page;
            if (at + 512 > b.size()) return false;
            std::memcpy(to + k * 512, b.data() + at, 512);
        }
        return true;
    }
    // the cluster after data cluster n; 0xFFFFFFFF: the last one (or a broken table)
    std::uint32_t next(std::uint32_t n) const {
        std::uint8_t c[1024];
        const std::uint32_t k = n / 256;
        if (k / 256 >= 32 || !cluster(le32(super + 0x50 + k / 256 * 4), c) || !cluster(le32(c + k % 256 * 4), c)) return 0xFFFFFFFFu;
        const std::uint32_t v = le32(c + n % 256 * 4);
        return v == 0xFFFFFFFFu || !(v & 0x80000000u) ? 0xFFFFFFFFu : v & 0x7FFFFFFFu;
    }
    Bytes chain(std::uint32_t n, std::size_t size) const {
        Bytes out;
        std::uint8_t c[1024];
        while (n != 0xFFFFFFFFu && out.size() < size && cluster(first + n, c)) {
            out.insert(out.end(), c, c + 1024);
            n = next(n);
        }
        if (out.size() < size) return {};
        out.resize(size);
        return out;
    }
};

}  // namespace

std::optional<Bytes> file_of_size(const Bytes &image, const std::string &folder, std::size_t size) {
    Card card(image);
    if (!card.open()) return std::nullopt;
    const Bytes first = card.chain(card.root, 512);  // ("." : its length is the root's count of entries)
    if (first.empty()) return std::nullopt;
    const auto name_is = [](const std::uint8_t *e, const std::string &s) { return std::string(reinterpret_cast<const char *>(e + 0x40), ::strnlen(reinterpret_cast<const char *>(e + 0x40), 32)) == s; };
    const Bytes root = card.chain(card.root, std::min<std::size_t>(Card::le32(first.data() + 4), 4096) * 512);
    for (std::size_t at = 0; at + 512 <= root.size(); at += 512) {
        const std::uint8_t *e = &root[at];
        if ((Card::le16(e) & 0x8020u) != 0x8020u || !name_is(e, folder)) continue;
        const Bytes dir = card.chain(Card::le32(e + 0x10), std::min<std::size_t>(Card::le32(e + 4), 4096) * 512);
        for (std::size_t k = 0; k + 512 <= dir.size(); k += 512) {
            const std::uint8_t *f = &dir[k];
            if ((Card::le16(f) & 0x8010u) != 0x8010u || Card::le32(f + 4) != size) continue;
            if (Bytes got = card.chain(Card::le32(f + 0x10), size); !got.empty()) return got;
        }
    }
    return std::nullopt;
}

}  // namespace native::ps2_card
