#pragma once

#include <string>
#include <vector>

#include "git.h"
#include "segment.h"

// Writes a segment with the changes of these commits.
void build_segment(const Repository& repo, const std::vector<Sha>& commits, const std::string& path, int threads);

// Writes one segment that holds everything from the given ones.
void merge_segments(const std::vector<const Segment*>& segments, const std::string& path, int threads);
