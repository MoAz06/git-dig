#pragma once

#include <bit>
#include <cstdint>
#include <vector>

#include "util.h"

// Finds the number that a commit was given. This runs on every update, and for that
// std::unordered_map turned out to be several times too slow.
class CommitTable {
public:
    static constexpr uint32_t kNone = UINT32_MAX;

    explicit CommitTable(size_t commits) : slots_(std::bit_ceil(2 * commits + 2)) {}

    // Gives the commit this number, unless it has one already.
    void add(const Sha& sha, uint32_t number) {
        Slot& slot = slots_[slot_of(sha)];
        if (slot.number == kNone) slot = {sha, number};
    }

    uint32_t find(const Sha& sha) const { return slots_[slot_of(sha)].number; }  // kNone if it is not there

private:
    struct Slot {
        Sha sha;
        uint32_t number = kNone;
    };

    size_t slot_of(const Sha& sha) const {
        size_t mask = slots_.size() - 1;
        size_t i = ShaHash()(sha) & mask;
        while (slots_[i].number != kNone && slots_[i].sha != sha) i = (i + 1) & mask;
        return i;
    }

    std::vector<Slot> slots_;
};
