#pragma once

#include <vector>

#include "results.h"

// Finds out who had added the lines that these commits removed, and puts it in added_by. It is what
// git blame would say about the version before the commit, but a line that only moved inside a file
// keeps its author. `matched` holds every line of the index with the pattern in it.
void find_origins(const Index& index, const std::vector<std::vector<MatchedLine>>& matched, std::vector<Result>& results,
                  int threads);
