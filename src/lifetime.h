#pragma once

#include <optional>
#include <vector>

#include "results.h"

// How long a line had been there when this commit removed it, in seconds. Empty if the line was added
// by the commit, or if it is not known who had added it. This goes by the committer dates, because an
// author date can be anything: Linux has commits that were written in 1970 and in 2085.
std::optional<uint64_t> lifetime_of(const Index& index, const Result& result, const ShownLine& line);

// For --longest: sorts the results by the oldest line that they removed. Of every result this keeps the
// oldest lines, `max_lines` at most.
void longest_first(const Index& index, std::vector<Result>& results, size_t max_lines);
