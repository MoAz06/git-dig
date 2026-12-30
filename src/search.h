#pragma once

#include <string>
#include <vector>

#include "index.h"
#include "pattern.h"

struct SearchOptions {
    enum Only { kBoth, kAdded, kRemoved };
    enum Format { kLines, kOneline, kHashes, kJson };

    std::string pattern;  // as it was typed, see pattern.h
    bool regex = false;
    bool ignore_case = false;
    std::vector<std::string> paths;  // from the top of the repository, without a slash at the end
    Only only = kBoth;               // only the commits after which there are more matches, or fewer
    Format format = kLines;
    long max_count = -1;  // -1 means all commits
    bool reverse = false;
    bool longest = false;  // the lines that had been there the longest first, only with kRemoved
    bool color = false;
    bool terminal = false;  // somebody is reading along, so make it easy to read and say how long it took
    double started = 0;     // when that somebody started to wait
    int threads = 1;
};

struct CommitCount {
    size_t printed = 0;
    size_t changed = 0;  // all commits that changed the number of matches, without a look at `only` or `max_count`
};

// Prints the commits in which the number of matches changed.
CommitCount search(const Index& index, const Pattern& pattern, const SearchOptions& options);
