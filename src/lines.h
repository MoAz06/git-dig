#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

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

// All unique lines, split in shards so threads rarely wait for each other.
class LineStore {
public:
    static constexpr int kShardBits = 8;
    static constexpr int kShards = 1 << kShardBits;

    // Returns a temporary id. final_number() turns it into the position in the index.
    uint32_t add(uint64_t hash, const uint8_t* line, size_t length) {
        uint32_t shard = hash >> (64 - kShardBits);
        return shards_[shard].add(hash, line, length) << kShardBits | shard;
    }

    // Call this when all lines are in.
    void finish() {
        for (int i = 0; i < kShards; i++) {
            if (shards_[i].count > UINT32_MAX >> kShardBits) die("too many unique lines");
            first_line_[i + 1] = first_line_[i] + shards_[i].count;
        }
    }

    uint32_t final_number(uint32_t id) const { return first_line_[id % kShards] + (id >> kShardBits); }
    uint64_t line_count() const { return first_line_[kShards]; }
    const std::string& text(int shard) const { return shards_[shard].text; }

private:
    struct Slot {
        uint64_t hash = 0;
        uint32_t number = 0;
    };

    struct Shard {
        std::mutex mutex;
        std::vector<Slot> slots = std::vector<Slot>(64);
        std::string text;
        uint32_t count = 0;

        static Slot& find(std::vector<Slot>& slots, uint64_t hash) {
            size_t mask = slots.size() - 1;
            size_t i = hash & mask;
            while (slots[i].hash && slots[i].hash != hash) i = (i + 1) & mask;
            return slots[i];
        }

        uint32_t add(uint64_t hash, const uint8_t* line, size_t length) {
            std::lock_guard lock(mutex);
            Slot& slot = find(slots, hash);
            if (slot.hash) return slot.number;

            uint32_t number = count++;
            slot = {hash, number};
            text.append(reinterpret_cast<const char*>(line), length);
            text.push_back('\n');
            if (2 * count > slots.size()) grow();
            return number;
        }

        void grow() {
            std::vector<Slot> bigger(slots.size() * 2);
            for (auto& slot : slots)
                if (slot.hash) find(bigger, slot.hash) = slot;
            slots.swap(bigger);
        }
    };

    std::vector<Shard> shards_ = std::vector<Shard>(kShards);
    std::vector<uint64_t> first_line_ = std::vector<uint64_t>(kShards + 1, 0);
};

struct LineList {
    const uint32_t* ids = nullptr;
    uint32_t count = 0;
};

// Splits files into line ids. One per thread, the lists live as long as the splitter.
class LineSplitter {
public:
    explicit LineSplitter(LineStore& store) : store_(store) {
        if (!cache_) die("out of memory");
    }

    LineList split(const uint8_t* p, size_t size) {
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
        return keep();
    }

private:
    static constexpr int kCacheBits = 18;
    static constexpr size_t kChunk = 1 << 22;

    LineList keep() {
        if (ids_.size() > room_) {
            room_ = std::max(ids_.size(), kChunk);
            chunks_.emplace_back(new uint32_t[room_]);
            next_ = chunks_.back().get();
        }
        std::copy(ids_.begin(), ids_.end(), next_);
        LineList list{next_, uint32_t(ids_.size())};
        next_ += ids_.size();
        room_ -= ids_.size();
        return list;
    }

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
    std::vector<std::unique_ptr<uint32_t[]>> chunks_;
    uint32_t* next_ = nullptr;
    size_t room_ = 0;
};
