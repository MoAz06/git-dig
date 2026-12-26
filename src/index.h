#pragma once

#include <string>
#include <vector>

#include "git.h"
#include "segment.h"

// The index of a repository: segment files and a state file in .git/dig.
// Every update adds a segment for the new commits. Small segments get merged.
// The segments can hold more commits than the history that is searched, which is either that of
// HEAD or that of all branches.
class Index {
public:
    static constexpr uint32_t kNotInHistory = UINT32_MAX;

    // `all` tells which of the two histories this is about, repo.starts are the commits it starts at.
    Index(const Repository& repo, bool all);

    // Makes the index match the repository, by building or updating it if needed. Before a lot of
    // work it checks that there is memory for it, unless `force` is set. Returns whether it was so
    // much work that it has told the user about it.
    bool refresh(int threads, bool rebuild, bool force);

    // The commits at which a shallow clone cuts its history off, sorted. None in a full clone.
    const std::vector<Sha>& shallow_commits() const { return shallow_commits_; }

    size_t segment_count() const { return entries_.size(); }
    const Segment& segment(size_t number) const { return entries_[number].segment; }

    size_t commit_count() const;  // of all segments together
    size_t history_size() const;  // only the commits of the history that is searched

    // The place of a commit in the output of git log, kNotInHistory if this history does not have it.
    uint32_t position(size_t segment, uint32_t commit) const { return history().positions[segment][commit]; }

private:
    struct Entry {
        uint64_t id;
        Segment segment;
    };

    struct History {
        std::vector<Sha> starts;
        std::vector<std::vector<uint32_t>> positions;  // per segment and commit, empty if they are not known
    };

    History& history() { return histories_[all_]; }
    const History& history() const { return histories_[all_]; }

    bool load();
    void save() const;
    bool is_current() const {
        return !history().positions.empty() && history().starts == repo_.starts && shallow_ == shallow_now_;
    }
    void forget();
    void update(int threads, bool force);
    void add_new_commits(int threads, bool force);
    void merge_small_segments(int threads);
    bool order_commits();
    void remove_unused_files() const;
    std::string segment_file(uint64_t id) const;

    const Repository& repo_;
    bool all_;
    bool mentioned_ = false;  // that commits were being indexed
    std::string directory_;
    uint64_t shallow_now_ = 0;  // fingerprint of the shallow file, 0 if there is none
    std::vector<Sha> shallow_commits_;

    // The rest is what the state file holds.
    uint64_t shallow_ = 0;
    uint64_t next_id_ = 1;
    std::vector<Sha> tips_;  // the last few commits that HEAD was at, newest first
    History histories_[2];   // that of HEAD and that of all branches, so that you can switch between them
    std::vector<Entry> entries_;
};
