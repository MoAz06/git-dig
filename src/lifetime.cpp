#include "lifetime.h"

#include <algorithm>
#include <string_view>
#include <unordered_map>

namespace {

struct AgedLine {
    int64_t seconds;  // -1 if nobody knows
    ShownLine line;
};

std::string_view without_indentation(std::string_view text) {
    size_t start = std::min(text.size(), text.find_first_not_of(" \t"));
    size_t end = text.find_last_not_of(" \t\r");
    return end == text.npos ? "" : text.substr(start, end + 1 - start);
}

// The lines that are gone after this commit, the oldest first. A line that it only moved to another
// place or gave another indentation is still there.
std::vector<AgedLine> removed_lines(const Index& index, const Result& result) {
    std::vector<AgedLine> removed;
    std::unordered_map<std::string_view, int> added;
    for (const ShownLine& line : result.lines) {
        if (line.added) {
            added[without_indentation(text_of(index, line.line))]++;
        } else {
            std::optional<uint64_t> seconds = lifetime_of(index, result, line);
            removed.push_back({seconds ? int64_t(*seconds) : -1, line});
        }
    }
    std::sort(removed.begin(), removed.end(), [&](const AgedLine& a, const AgedLine& b) {
        if (a.seconds != b.seconds) return a.seconds > b.seconds;
        if (a.line.change != b.line.change) return a.line.change < b.line.change;
        return text_of(index, a.line.line) < text_of(index, b.line.line);
    });

    std::vector<AgedLine> gone;
    for (const AgedLine& line : removed) {
        auto again = added.find(without_indentation(text_of(index, line.line.line)));
        if (again == added.end() || again->second-- <= 0) gone.push_back(line);
    }
    return gone.empty() ? removed : gone;  // empty if a line was there three times and is there once now
}

}  // namespace

std::optional<uint64_t> lifetime_of(const Index& index, const Result& result, const ShownLine& line) {
    if (!line.added_by) return {};
    uint64_t added = index.segment(line.added_by->segment).time(line.added_by->commit);
    uint64_t removed = index.segment(result.commit.segment).time(result.commit.commit);
    return removed - std::min(added, removed);  // a clock can be wrong
}

void longest_first(const Index& index, std::vector<Result>& results, size_t max_lines) {
    std::vector<std::pair<int64_t, Result>> sorted;
    for (Result& result : results) {
        std::vector<AgedLine> lines = removed_lines(index, result);
        result.more_lines = lines.size() - std::min(lines.size(), max_lines);
        result.lines.clear();
        for (size_t i = 0; i < std::min(lines.size(), max_lines); i++) result.lines.push_back(lines[i].line);
        result.lines.shrink_to_fit();
        sorted.emplace_back(lines.empty() ? -1 : lines[0].seconds, std::move(result));
    }
    std::stable_sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = 0; i < results.size(); i++) results[i] = std::move(sorted[i].second);
}
