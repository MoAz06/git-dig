#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "scratch.h"
#include "util.h"

inline uint64_t mix(uint64_t a, uint64_t b) {
    auto product = static_cast<unsigned __int128>(a) * b;
    return uint64_t(product) ^ uint64_t(product >> 64);
}

// Same idea as wyhash. Never returns 0, that marks an empty slot.
inline uint64_t hash_line(const uint8_t* p, size_t n) {
    constexpr uint64_t k0 = 0xa0761d6478bd642f, k1 = 0xe7037ed1a0b428db;
    uint64_t hash = mix(n ^ k0, k1);
    uint64_t a = 0, b = 0;
    for (; n > 16; p += 16, n -= 16) {
        memcpy(&a, p, 8);
        memcpy(&b, p + 8, 8);
        hash = mix(a ^ k1, b ^ hash);
    }
    a = b = 0;
    if (n >= 8) {
        memcpy(&a, p, 8);
        memcpy(&b, p + n - 8, 8);
    } else {
        memcpy(&a, p, n);
    }
    hash = mix(a ^ k0 ^ hash, b ^ k1);
    return hash ? hash : 1;
}

// All unique lines, split in shards so threads rarely wait for each other. Only their hashes have to stay
// in memory, most of the text is in the scratch file.
class LineStore {
public:
    static constexpr int kShardBits = 8;
    static constexpr int kShards = 1 << kShardBits;

    explicit LineStore(ScratchFile& scratch) : scratch_(scratch) {}

    // Returns an id that says in which shard the line is and which number it has there.
    uint32_t add(uint64_t hash, const uint8_t* line, size_t length) {
        uint32_t shard = hash >> (64 - kShardBits);
        return shards_[shard].add(hash, line, length, scratch_) << kShardBits | shard;
    }

    // Call this when all lines are in. After it no line can be added.
    void finish() {
        for (Shard& shard : shards_) {
            if (shard.count > UINT32_MAX >> kShardBits) die("too many unique lines");
            std::vector<uint64_t>().swap(shard.hashes);
            std::vector<uint32_t>().swap(shard.numbers);
        }
    }

    static int shard_of(uint32_t id) { return id % kShards; }
    static uint32_t number_in_shard(uint32_t id) { return id >> kShardBits; }

    uint32_t count(int shard) const { return shards_[shard].count; }

    // Calls use(data, size) for the text of a shard, in pieces that end at the end of a line.
    template <class Use>
    void read_text(int shard, Use use) const {
        std::string text;
        for (ScratchFile::Piece piece : shards_[shard].pieces) {
            text.resize(piece.size);
            scratch_.get(piece, text.data());
            use(text.data(), text.size());
        }
        use(shards_[shard].text.data(), shards_[shard].text.size());
    }

private:
    static constexpr size_t kPieceSize = 1 << 17;

    struct Shard {
        std::mutex mutex;
        // A hash table. The number of the line with hashes[i] is numbers[i].
        std::vector<uint64_t> hashes = std::vector<uint64_t>(64);
        std::vector<uint32_t> numbers = std::vector<uint32_t>(64);
        uint32_t count = 0;
        std::vector<ScratchFile::Piece> pieces;
        std::string text;  // what comes after the pieces

        static size_t find(const std::vector<uint64_t>& hashes, uint64_t hash) {
            size_t mask = hashes.size() - 1;
            size_t i = hash & mask;
            while (hashes[i] && hashes[i] != hash) i = (i + 1) & mask;
            return i;
        }

        uint32_t add(uint64_t hash, const uint8_t* line, size_t length, ScratchFile& scratch) {
            std::lock_guard lock(mutex);
            size_t slot = find(hashes, hash);
            if (hashes[slot]) return numbers[slot];

            uint32_t number = count++;
            hashes[slot] = hash;
            numbers[slot] = number;
            text.append(reinterpret_cast<const char*>(line), length);
            text.push_back('\n');
            if (text.size() >= kPieceSize) {
                pieces.push_back(scratch.put(text.data(), text.size()));
                text.clear();
            }
            if (count > hashes.size() / 4 * 3) grow();
            return number;
        }

        void grow() {
            std::vector<uint64_t> more_hashes(hashes.size() * 2);
            std::vector<uint32_t> more_numbers(hashes.size() * 2);
            for (size_t i = 0; i < hashes.size(); i++) {
                if (!hashes[i]) continue;
                size_t slot = find(more_hashes, hashes[i]);
                more_hashes[slot] = hashes[i];
                more_numbers[slot] = numbers[i];
            }
            hashes.swap(more_hashes);
            numbers.swap(more_numbers);
        }
    };

    ScratchFile& scratch_;
    std::vector<Shard> shards_ = std::vector<Shard>(kShards);
};

// Splits files into line ids. One per thread.
class LineSplitter {
public:
    explicit LineSplitter(LineStore& store) : store_(store) {
        if (!cache_) die("out of memory");
    }

    // The ids are valid until the next call.
    const std::vector<uint32_t>& split(const uint8_t* p, size_t size) {
        ids_.clear();
        const uint8_t* end = p + size;
        while (p < end) {
            auto newline = static_cast<const uint8_t*>(memchr(p, '\n', end - p));
            size_t length = (newline ? newline : end) - p;
            uint64_t hash = hash_line(p, length);
            // Versions of a file share most lines, so this cache avoids nearly all locking.
            Cached& cached = cache_[hash >> (64 - kCacheBits)];
            if (cached.hash != hash) cached = {hash, store_.add(hash, p, length)};
            ids_.push_back(cached.id);
            p += length + 1;
        }
        return ids_;
    }

private:
    static constexpr int kCacheBits = 18;

    struct Cached {
        uint64_t hash;
        uint32_t id;
    };
    struct Free {
        void operator()(void* p) const { free(p); }
    };

    LineStore& store_;
    // From calloc: the system only hands out the parts of it that get used, which keeps small updates fast.
    std::unique_ptr<Cached[], Free> cache_{static_cast<Cached*>(calloc(size_t(1) << kCacheBits, sizeof(Cached)))};
    std::vector<uint32_t> ids_;
};
