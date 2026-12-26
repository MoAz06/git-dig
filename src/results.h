#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "index.h"

// A line of the index with the pattern in it.
struct MatchedLine {
    uint32_t segment;
    uint32_t number;
    uint64_t start, size;  // where its text is
};

struct CommitPlace {
    uint32_t segment, commit;

    bool operator==(const CommitPlace&) const = default;
};

// A line that a commit added or removed.
struct ShownLine {
    uint32_t change;  // the changed file
    bool added;
    MatchedLine line;
    std::optional<CommitPlace> added_by = {};  // with --removed: the commit that had added it, see origin.h
};

// A commit in which the number of matches changed.
struct Result {
    CommitPlace commit;
    int64_t change;                // how many more matches there are after it, negative if there are fewer
    std::vector<ShownLine> lines;  // the first few in the order we print them
    uint32_t more_lines = 0;       // how many there are after those
};

inline std::string_view text_of(const Index& index, const MatchedLine& line) {
    return {reinterpret_cast<const char*>(index.segment(line.segment).text()) + line.start, line.size};
}
