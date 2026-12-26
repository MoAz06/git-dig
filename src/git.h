#pragma once

#include <cstdio>
#include <string>
#include <sys/types.h>
#include <thread>
#include <vector>

#include "util.h"

// A running git command.
class Git {
public:
    enum Flags {
        kQuiet = 1,    // hide its error messages
        kNoFetch = 2,  // in a partial clone: fail on a file that is not here, do not download it
    };

    // `input` goes to the standard input of the command.
    explicit Git(const std::vector<std::string>& arguments, std::string input = {}, int flags = 0);
    ~Git();
    Git(const Git&) = delete;
    Git& operator=(const Git&) = delete;

    FILE* out() const { return out_; }
    int wait();  // the exit status of git

private:
    pid_t pid_ = -1;
    FILE* out_ = nullptr;
    std::thread writer_;
};

struct Repository {
    std::string common_dir;    // the .git directory that all worktrees of the repository share
    std::string objects_dir;
    std::string shallow_file;  // lists where the history of a shallow clone stops
    std::string prefix;        // where we are inside the work tree: empty or ending in /
    std::vector<Sha> starts;   // where the history starts: at HEAD, or at every branch and tag
};

// With `all` the history is that of git log --all, otherwise that of git log.
Repository find_repository(bool all);

// The commits that the `starts` have and the `known` ones do not, newest first.
std::vector<Sha> list_commits(const std::vector<Sha>& starts, const std::vector<Sha>& known);
