#pragma once

#include <string>
#include <vector>

#include "pattern.h"
#include "results.h"

// The commits with the lines they added or removed. A result without lines gives only its first line.
std::string as_text(const Index& index, const std::vector<Result>& results, const Pattern& pattern, bool color);

// One JSON object per commit, each on a line of its own.
std::string as_json(const Index& index, const std::vector<Result>& results, const Pattern& pattern);
