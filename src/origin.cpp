#include "origin.h"

#include <algorithm>
#include <atomic>
#include <string_view>
#include <unordered_map>

#include "commit_table.h"

namespace {

constexpr uint32_t kNone = UINT32_MAX;
constexpr size_t kBatch = 64;  // commits, one for every bit of a mask

// The commits of the history, numbered so that every commit comes before its parents. After a merge
// the side of its first parent comes first, because that is where git blame looks first.
class Ancestry {
public:
    explicit Ancestry(const Index& index) : index_(index) {
        std::vector<CommitPlace> places(index.commit_count(), {kNone, kNone});  // by position in git log
        size_t count = 0;
        for (uint32_t s = 0; s < index.segment_count(); s++) {
            for (uint32_t i = 0; i < index.segment(s).commit_count(); i++) {
                uint32_t position = index.position(s, i);
                if (position == Index::kNotInHistory) continue;
                if (position >= places.size()) die(kDamaged);
                places[position] = {s, i};
                count++;
            }
        }
        places.resize(count);
        for (CommitPlace place : places)
            if (place.segment == kNone) die(kDamaged);

        CommitTable positions(places.size());
        for (uint32_t i = 0; i < places.size(); i++) positions.add(sha_of(places[i]), i);

        std::vector<std::vector<uint32_t>> parents(places.size());
        std::vector<uint32_t> children(places.size(), 0);  // that have no number yet
        for (uint32_t i = 0; i < places.size(); i++) {
            for (const Sha& sha : index.segment(places[i].segment).parents(places[i].commit)) {
                uint32_t parent = positions.find(sha);
                if (parent == CommitTable::kNone) die(kDamaged);
                parents[i].push_back(parent);
                children[parent]++;
            }
        }

        numbers_.assign(places.size(), kNone);
        std::vector<uint32_t> ready, order;
        for (uint32_t i = places.size(); i-- > 0;)
            if (children[i] == 0) ready.push_back(i);
        while (!ready.empty()) {
            uint32_t commit = ready.back();
            ready.pop_back();
            numbers_[commit] = order.size();
            order.push_back(commit);
            for (size_t i = parents[commit].size(); i-- > 0;)
                if (--children[parents[commit][i]] == 0) ready.push_back(parents[commit][i]);
        }
        if (order.size() != places.size()) die(kDamaged);

        for (uint32_t commit : order) {
            for (uint32_t parent : parents[commit]) parents_.push_back(numbers_[parent]);
            parents_end_.push_back(parents_.size());
        }
    }

    // kNone if the commit is not in the history.
    uint32_t number(CommitPlace place) const {
        uint32_t position = index_.position(place.segment, place.commit);
        return position == Index::kNotInHistory ? kNone : numbers_[position];
    }

    // Sets bit i in the mask of every ancestor of commits[i].
    void mark_ancestors(const std::vector<uint32_t>& commits, std::vector<uint64_t>& masks) const {
        masks.assign(parents_end_.size(), 0);
        for (size_t i = 0; i < commits.size(); i++) masks[commits[i]] |= uint64_t(1) << i;
        for (uint32_t commit = 0, parent = 0; commit < masks.size(); commit++)
            for (; parent < parents_end_[commit]; parent++) masks[parents_[parent]] |= masks[commit];
    }

private:
    const Sha& sha_of(CommitPlace place) const { return index_.segment(place.segment).sha(place.commit); }

    const Index& index_;
    std::vector<uint32_t> numbers_;      // by position
    std::vector<uint32_t> parents_;      // the numbers of the parents of commit 0, then those of commit 1, and so on
    std::vector<uint32_t> parents_end_;  // by number, where in parents_ the ones of this commit end
};

// Gives a path the same number in every segment.
class PathNumbers {
public:
    explicit PathNumbers(const Index& index) {
        std::unordered_map<std::string_view, uint32_t> seen;
        for (size_t s = 0; s < index.segment_count(); s++) {
            std::vector<uint32_t>& numbers = numbers_.emplace_back();
            for (uint32_t i = 0; i < index.segment(s).path_count(); i++)
                numbers.push_back(seen.try_emplace(index.segment(s).path(i), seen.size()).first->second);
        }
    }

    uint32_t of(uint32_t segment, uint32_t path) const { return numbers_[segment][path]; }

private:
    std::vector<std::vector<uint32_t>> numbers_;
};

// Something that happened to a file: a line was added to it, or it got its name.
struct Event {
    uint32_t path;
    uint32_t commit;  // the number of the commit
    CommitPlace place;
    uint32_t old_path = kNone;  // for a rename
};

void sort_events(std::vector<Event>& events) {
    std::sort(events.begin(), events.end(), [](const Event& a, const Event& b) {
        return std::pair(a.path, a.commit) < std::pair(b.path, b.commit);
    });
}

// The last of these that happened to the file before the commit, in one of the ancestors that have this bit.
const Event* last_before(const std::vector<Event>& events, uint32_t path, uint32_t commit,
                         const std::vector<uint64_t>& ancestors, uint64_t bit) {
    auto event = std::upper_bound(events.begin(), events.end(), std::pair(path, commit), [](const auto& place, const Event& e) {
        return place < std::pair(e.path, e.commit);
    });
    for (; event != events.end() && event->path == path; ++event)
        if (ancestors[event->commit] & bit) return &*event;
    return nullptr;
}

// Goes back in time from a removal to the commit that had added the line, null if there is none.
// `path` is the name of the file before the removal, `bit` marks the ancestors of the removal.
const Event* find_addition(const std::vector<Event>& additions, const std::vector<Event>& renames, uint32_t path,
                           uint32_t removal, const std::vector<uint64_t>& ancestors, uint64_t bit) {
    const Event* on_a_branch = nullptr;
    for (uint32_t commit = removal;;) {
        const Event* addition = last_before(additions, path, commit, ancestors, bit);
        const Event* rename = last_before(renames, path, commit, ancestors, bit);
        if (addition && (!rename || addition->commit <= rename->commit)) return addition;
        if (!rename) return on_a_branch;

        // Before the rename the line was added to a file with another name. Or that happened on a
        // branch that did not have the rename yet, and then it is not older than the rename.
        path = rename->old_path;
        commit = rename->commit;
        if (!on_a_branch) on_a_branch = last_before(additions, path, removal, ancestors, bit);
    }
}

}  // namespace

void find_origins(const Index& index, const std::vector<std::vector<MatchedLine>>& matched, std::vector<Result>& results,
                  int threads) {
    std::unordered_map<std::string_view, std::vector<Event>> additions;  // of the lines that we need to know about
    std::vector<Result*> removals;
    for (Result& result : results) {
        bool removes = false;
        for (const ShownLine& line : result.lines) {
            if (line.added) continue;
            additions[text_of(index, line.line)];
            removes = true;
        }
        if (removes) removals.push_back(&result);
    }
    if (removals.empty()) return;

    Ancestry ancestry(index);
    PathNumbers paths(index);
    for (const std::vector<MatchedLine>& part : matched) {
        for (const MatchedLine& line : part) {
            auto wanted = additions.find(text_of(index, line));
            if (wanted == additions.end()) continue;
            const Segment& segment = index.segment(line.segment);
            segment.postings(line.number).read_line([&](uint32_t number, int32_t delta) {
                if (delta <= 0) return;
                Change change = segment.change(number);
                CommitPlace place{line.segment, change.commit};
                uint32_t commit = ancestry.number(place);
                if (commit != kNone) wanted->second.push_back({paths.of(line.segment, change.path), commit, place});
            });
        }
    }
    for (auto& [text, events] : additions) sort_events(events);

    std::vector<Event> renames;
    for (uint32_t s = 0; s < index.segment_count(); s++) {
        for (uint64_t i = 0; i < index.segment(s).change_count(); i++) {
            Change change = index.segment(s).change(i);
            uint32_t commit = change.path == change.old_path ? kNone : ancestry.number({s, change.commit});
            if (commit != kNone)
                renames.push_back({paths.of(s, change.path), commit, {s, change.commit}, paths.of(s, change.old_path)});
        }
    }
    sort_events(renames);

    std::atomic<size_t> next{0};
    run_parallel(std::clamp<size_t>(removals.size() / kBatch, 1, threads), [&](int) {
        std::vector<uint64_t> ancestors;
        for (size_t start; (start = next.fetch_add(kBatch)) < removals.size();) {
            size_t end = std::min(start + kBatch, removals.size());
            std::vector<uint32_t> commits;
            for (size_t i = start; i < end; i++) commits.push_back(ancestry.number(removals[i]->commit));
            ancestry.mark_ancestors(commits, ancestors);

            for (size_t i = start; i < end; i++) {
                uint64_t bit = uint64_t(1) << (i - start);
                for (ShownLine& line : removals[i]->lines) {
                    if (line.added) continue;
                    const std::vector<Event>& added = additions.find(text_of(index, line.line))->second;
                    uint32_t segment = line.line.segment;
                    uint32_t path = paths.of(segment, index.segment(segment).change(line.change).old_path);
                    const Event* addition = find_addition(added, renames, path, commits[i - start], ancestors, bit);
                    if (addition) line.added_by = addition->place;
                }
            }
        }
    });
}
