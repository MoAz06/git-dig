#include "search.h"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <mutex>
#include <tuple>

#include "lifetime.h"
#include "origin.h"
#include "output.h"
#include "pager.h"
#include "system.h"

namespace {

constexpr uint32_t kNone = UINT32_MAX;
constexpr uint64_t kBlocksPerTask = 16;
constexpr size_t kMaxLinesPerCommit = 6;

// Adds up, per changed file, how much the number of matches went up or down.
class BlockScanner {
public:
    BlockScanner(const Pattern& pattern, std::vector<std::vector<std::atomic<int>>>& totals, std::vector<MatchedLine>* matched)
        : pattern_(pattern), totals_(totals), matched_(matched) {}

    void scan(const Segment& segment, uint32_t segment_number, uint64_t block) {
        if (pattern_.finder()) {
            scan_matches(segment, segment_number, block, *pattern_.finder());
        } else {
            scan_lines(segment, segment_number, block);
        }
    }

private:
    // Goes from one place where the finder finds something to the next.
    void scan_matches(const Segment& segment, uint32_t segment_number, uint64_t block, const Finder& finder) {
        const uint8_t* text = segment.text();
        uint64_t text_size = segment.text_size();
        uint64_t start = block * kBlockSize;
        uint64_t end = std::min(text_size, start + kBlockSize + finder.size() - 1);  // matches may run into the next block

        uint32_t line = segment.line_at_block(block);
        uint64_t counted_to = start;  // newlines before this point are in `line`
        uint64_t done_to = start;     // end of the last line we handled

        finder.each(text + start, end - start, [&](size_t offset) {
            uint64_t at = start + offset;
            if (at < done_to) return true;
            line += std::count(text + counted_to, text + at, '\n');
            counted_to = at;

            auto backwards = std::find(std::reverse_iterator(text + at), std::reverse_iterator(text), '\n');
            uint64_t line_start = backwards.base() - text;
            uint64_t line_end = static_cast<const uint8_t*>(memchr(text + at, '\n', text_size - at)) - text;
            done_to = line_end;

            // A line belongs to the block with its first match, otherwise it would count twice.
            if (line_start < start) {
                uint64_t earlier_end = std::min(start + finder.size() - 1, line_end);
                if (finder.matches(text + line_start, earlier_end - line_start)) return true;
            }
            use(segment, {segment_number, line, line_start, line_end - line_start});
            return true;
        });
    }

    // For a regex that gives the finder nothing to go on: tries every line that starts in the block.
    void scan_lines(const Segment& segment, uint32_t segment_number, uint64_t block) {
        const uint8_t* text = segment.text();
        uint64_t at = block * kBlockSize, end = std::min(segment.text_size(), at + kBlockSize);
        uint32_t line = segment.line_at_block(block);
        auto line_end = [&] { return static_cast<const uint8_t*>(memchr(text + at, '\n', segment.text_size() - at)) - text; };

        if (at > 0 && text[at - 1] != '\n') {
            at = line_end() + 1;
            line++;
        }
        for (uint64_t next; at < end; at = next, line++) {
            next = line_end() + 1;
            use(segment, {segment_number, line, at, next - 1 - at});
        }
    }

    void use(const Segment& segment, const MatchedLine& line) {
        int64_t matches = pattern_.count({reinterpret_cast<const char*>(segment.text()) + line.start, line.size});
        if (matches == 0) return;
        segment.postings(line.number).read_line([&](uint32_t change, int32_t delta) {
            totals_[line.segment][change].fetch_add(int(delta * matches), std::memory_order_relaxed);
        });
        if (matched_) matched_->push_back(line);
    }

    Pattern pattern_;
    std::vector<std::vector<std::atomic<int>>>& totals_;  // per segment and changed file
    std::vector<MatchedLine>* matched_;                   // null if nobody needs the lines
};

// Tells which changed files are in the paths the user asked for.
class PathFilter {
public:
    PathFilter(const Index& index, const std::vector<std::string>& paths) : paths_(paths) {
        if (paths.empty()) return;
        for (size_t s = 0; s < index.segment_count(); s++) answers_.emplace_back(index.segment(s).path_count(), kUnknown);
    }

    bool wants(const Segment& segment, uint32_t segment_number, const Change& change) {
        if (paths_.empty()) return true;
        return wants(segment, segment_number, change.path) || wants(segment, segment_number, change.old_path);
    }

private:
    static constexpr int8_t kUnknown = -1;

    bool wants(const Segment& segment, uint32_t segment_number, uint32_t path) {
        int8_t& answer = answers_[segment_number][path];
        if (answer == kUnknown) answer = matches(segment.path(path));
        return answer;
    }

    bool matches(std::string_view path) const {
        for (const std::string& wanted : paths_) {
            if (wanted.empty()) return true;  // the top of the repository
            // The file itself or something in the directory. Otherwise it may be a pattern like *.c
            bool inside = path.starts_with(wanted) && (path.size() == wanted.size() || path[wanted.size()] == '/');
            if (inside || matches_glob(wanted, std::string(path))) return true;
        }
        return false;
    }

    const std::vector<std::string>& paths_;
    std::vector<std::vector<int8_t>> answers_;  // per segment and path, so every path is checked once
};

// One file in which the number of matches changed. `position` is that of its commit in git log.
struct Hit {
    uint32_t position;
    uint32_t segment;
    uint32_t change;
    uint32_t commit;
    int matches;  // how many more there are after the commit, negative if there are fewer
};

// The lines of one commit: the first few in the order we print them, and how many there are in
// all. A common string matches millions of lines, so the rest is only counted.
struct CommitLines {
    std::mutex mutex;
    uint32_t count = 0;
    uint32_t kept = 0;
    ShownLine lines[kMaxLinesPerCommit];

    template <class Before>
    void add(const ShownLine& line, Before before) {
        std::lock_guard lock(mutex);
        count++;
        uint32_t at = kept;
        while (at > 0 && before(line, lines[at - 1])) at--;
        if (at == kMaxLinesPerCommit) return;
        kept = std::min<uint32_t>(kept + 1, kMaxLinesPerCommit);
        std::move_backward(lines + at, lines + kept - 1, lines + kept);
        lines[at] = line;
    }
};

// Gives every result the matching lines that its commit added or removed: the first few in the order
// we print them, or `all` of them in any order.
void add_lines(const Index& index, const std::vector<std::vector<MatchedLine>>& matched, const std::vector<Hit>& hits,
               std::vector<Result>& results, bool all) {
    std::vector<std::vector<uint32_t>> result_of_commit, result_of_change;
    for (size_t s = 0; s < index.segment_count(); s++) {
        result_of_commit.emplace_back(index.segment(s).commit_count(), kNone);
        result_of_change.emplace_back(index.segment(s).change_count(), kNone);
    }
    for (uint32_t i = 0; i < results.size(); i++) result_of_commit[results[i].commit.segment][results[i].commit.commit] = i;
    for (const Hit& hit : hits) result_of_change[hit.segment][hit.change] = result_of_commit[hit.segment][hit.commit];

    // Per file first what was removed, then what was added. The index does not know where in
    // the file a line was, so within those the order is that of the text.
    auto before = [&](const ShownLine& a, const ShownLine& b) {
        auto place = [](const ShownLine& x) { return std::tie(x.change, x.added); };
        return place(a) != place(b) ? place(a) < place(b) : text_of(index, a.line) < text_of(index, b.line);
    };

    // Every thread goes through the lines it found itself.
    auto for_every_line = [&](int part, auto use) {
        for (const MatchedLine& line : matched[part]) {
            index.segment(line.segment).postings(line.number).read_line([&](uint32_t change, int32_t delta) {
                uint32_t result = result_of_change[line.segment][change];
                if (result != kNone) use(result, ShownLine{change, delta > 0, line});
            });
        }
    };
    if (all) {
        std::mutex mutex;
        run_parallel(matched.size(), [&](int part) {
            std::vector<std::pair<uint32_t, ShownLine>> lines;
            for_every_line(part, [&](uint32_t result, const ShownLine& line) { lines.emplace_back(result, line); });
            std::lock_guard lock(mutex);
            for (const auto& [result, line] : lines) results[result].lines.push_back(line);
        });
        return;
    }

    std::vector<CommitLines> lines(results.size());
    run_parallel(matched.size(), [&](int part) {
        for_every_line(part, [&](uint32_t result, const ShownLine& line) { lines[result].add(line, before); });
    });
    for (size_t i = 0; i < results.size(); i++) {
        results[i].lines.assign(lines[i].lines, lines[i].lines + lines[i].kept);
        results[i].more_lines = lines[i].count - lines[i].kept;
    }
}

// In a shallow clone the commits at the cut have no parents here. To git and to us they add
// everything that is in their files, which reads like a wrong answer if nobody says so.
void mention_shallow_commits(const Index& index, const std::vector<Result>& results) {
    const std::vector<Sha>& shallow = index.shallow_commits();
    if (shallow.empty()) return;

    size_t count = 0;
    std::string first;
    for (const Result& result : results) {
        const Sha& sha = index.segment(result.commit.segment).sha(result.commit.commit);
        if (!std::binary_search(shallow.begin(), shallow.end(), sha)) continue;
        if (count++ == 0) first = to_hex(sha).substr(0, 12);
    }
    if (count == 1) {
        note("this is a shallow clone. Its history starts at " + first + ", so that commit seems to add everything older");
    } else if (count > 1) {
        note("this is a shallow clone. Its history starts at " + std::to_string(count) +
             " of these commits, so they seem to add everything older");
    }
}

// 134984 becomes 134,984.
std::string with_commas(size_t number) {
    std::string text = std::to_string(number);
    for (int at = int(text.size()) - 3; at > 0; at -= 3) text.insert(at, ",");
    return text;
}

// The last line on a terminal, such as "3 of 17 commits, searched 134,984 in 0.02 s".
std::string summary(size_t shown, size_t found, size_t searched, double seconds) {
    char time[32];
    snprintf(time, sizeof time, seconds < 0.01 ? "%.3f" : seconds < 10 ? "%.2f" : "%.1f", seconds);
    return (shown < found ? with_commas(shown) + " of " : "") + with_commas(found) + (found == 1 ? " commit" : " commits") +
           ", searched " + with_commas(searched) + " in " + time + " s";
}

}  // namespace

CommitCount search(const Index& index, const Pattern& pattern, const SearchOptions& options) {
    struct Task {
        uint32_t segment;
        uint64_t first_block;
    };
    std::vector<Task> tasks;
    std::vector<std::vector<std::atomic<int>>> totals;  // per segment and changed file
    for (uint32_t s = 0; s < index.segment_count(); s++) {
        totals.emplace_back(index.segment(s).change_count());
        for (uint64_t block = 0; block < index.segment(s).block_count(); block += kBlocksPerTask) tasks.push_back({s, block});
    }

    int threads = std::clamp<size_t>(tasks.size(), 1, options.threads);
    bool prints_lines = options.format == SearchOptions::kLines || options.format == SearchOptions::kJson;
    bool with_lines = prints_lines || options.longest;
    std::vector<std::vector<MatchedLine>> matched(threads);
    std::atomic<size_t> next{0};
    run_parallel(threads, [&](int thread) {
        BlockScanner scanner(pattern, totals, with_lines ? &matched[thread] : nullptr);
        for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < tasks.size();) {
            const Segment& segment = index.segment(tasks[i].segment);
            uint64_t end = std::min(tasks[i].first_block + kBlocksPerTask, segment.block_count());
            for (uint64_t block = tasks[i].first_block; block < end; block++) scanner.scan(segment, tasks[i].segment, block);
        }
    });

    PathFilter filter(index, options.paths);
    std::vector<Hit> hits;
    for (uint32_t s = 0; s < index.segment_count(); s++) {
        const Segment& segment = index.segment(s);
        for (uint32_t i = 0; i < segment.change_count(); i++) {
            int matches = totals[s][i].load(std::memory_order_relaxed);
            if (matches == 0) continue;
            Change change = segment.change(i);
            uint32_t position = index.position(s, change.commit);
            if (position == Index::kNotInHistory || !filter.wants(segment, s, change)) continue;
            hits.push_back({position, s, i, change.commit, matches});
        }
    }
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        return std::tie(a.position, a.change) < std::tie(b.position, b.change);
    });

    std::vector<Result> results;
    size_t changed = 0;
    for (size_t i = 0; i < hits.size(); changed++) {
        Result result{{hits[i].segment, hits[i].commit}, 0, {}};
        for (uint32_t position = hits[i].position; i < hits.size() && hits[i].position == position; i++)
            result.change += hits[i].matches;
        // A commit that moves the string to another file has a total of zero: nothing was added or removed for good.
        if (options.only == SearchOptions::kAdded && result.change <= 0) continue;
        if (options.only == SearchOptions::kRemoved && result.change >= 0) continue;
        results.push_back(std::move(result));
    }
    if (options.reverse) std::reverse(results.begin(), results.end());
    size_t found = results.size();
    auto keep_first = [&] {
        if (options.max_count >= 0 && results.size() > size_t(options.max_count)) results.resize(options.max_count);
    };

    if (!options.longest) keep_first();
    if (with_lines) add_lines(index, matched, hits, results, options.longest);
    if (with_lines && options.only == SearchOptions::kRemoved) find_origins(index, matched, results, options.threads);
    if (options.longest) {
        longest_first(index, results, prints_lines ? kMaxLinesPerCommit : 0);
        keep_first();
        if (!prints_lines)
            for (Result& result : results) result.more_lines = 0;
    }

    std::string out;
    if (options.format == SearchOptions::kHashes) {
        for (const Result& result : results) out += to_hex(index.segment(result.commit.segment).sha(result.commit.commit)) + '\n';
    } else if (options.format == SearchOptions::kJson) {
        out = as_json(index, results, pattern);
    } else if (options.format == SearchOptions::kLines && options.terminal) {
        out = for_reading(index, results, pattern, options.color);
    } else {
        out = as_text(index, results, pattern, options.color);
    }
    double seconds = seconds_now() - options.started;
    bool for_people = options.terminal && (options.format == SearchOptions::kLines || options.format == SearchOptions::kOneline);
    if (for_people) {
        print_in_pager(out);
    } else {
        fwrite(out.data(), 1, out.size(), stdout);
    }
    if (for_people && !results.empty() && !quiet) {
        std::string last = summary(results.size(), found, index.history_size(), seconds);
        printf(options.color ? "\n\033[32m%s\033[m\n" : "\n%s\n", last.c_str());
    }
    if (fflush(stdout) != 0) die("cannot write the results");
    mention_shallow_commits(index, results);
    return {results.size(), changed};
}
