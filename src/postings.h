#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "lines.h"
#include "scratch.h"

struct Posting {
    uint32_t line;  // the id that LineStore::add gave
    uint32_t change;
    int32_t delta;  // how many more times the line occurs after the change
};

// All postings, sorted by the shard of their line. Most of them are in the scratch file.
class PostingStore {
public:
    PostingStore(ScratchFile& scratch, int threads) : scratch_(scratch), parts_(size_t(threads) * LineStore::kShards) {}

    // Every thread has a number of its own.
    void add(int thread, const Posting& posting) {
        Part& part = parts_[size_t(thread) * LineStore::kShards + LineStore::shard_of(posting.line)];
        part.postings.push_back(posting);
        if (part.postings.size() < kPerPiece) return;
        part.pieces.push_back(scratch_.put(part.postings.data(), kPerPiece * sizeof(Posting)));
        part.postings.clear();
    }

    std::vector<Posting> of_shard(int shard) const {
        size_t count = 0;
        for (size_t i = shard; i < parts_.size(); i += LineStore::kShards)
            count += parts_[i].pieces.size() * kPerPiece + parts_[i].postings.size();

        std::vector<Posting> all(count);
        Posting* end = all.data();
        for (size_t i = shard; i < parts_.size(); i += LineStore::kShards) {
            for (ScratchFile::Piece piece : parts_[i].pieces) {
                scratch_.get(piece, end);
                end += kPerPiece;
            }
            end = std::copy(parts_[i].postings.begin(), parts_[i].postings.end(), end);
        }
        return all;
    }

private:
    static constexpr size_t kPerPiece = 512;

    struct Part {
        std::vector<Posting> postings;
        std::vector<ScratchFile::Piece> pieces;
    };

    ScratchFile& scratch_;
    std::vector<Part> parts_;  // for every thread one per shard
};
