#pragma once

#include <functional>
#include <string>

#include "pattern.h"
#include "search.h"

// What keeps fzf from doing the live search: it is not there or too old. Empty if it can.
std::string problem_with_fzf();

// Search while you type. Runs fzf and starts a new search at every keystroke, which only
// works because a search takes a few hundredths of a second. The options are as the user typed
// them, paths too. In a shallow clone the header says what that means for the oldest commits.
// Returns the exit status.
int live_search(const SearchOptions& options, bool all, bool shallow);

// Whether fzf started us to run a command, as if we are a shell: git-dig -c <command>. Only on Windows.
bool is_shell_of_fzf();

// Runs that command. If it is one for git-dig itself, `run` gets the arguments. Returns the exit status.
int run_for_fzf(const std::string& command, const std::function<int(int, char**)>& run);

// Prints the commit on one line and, of its diff, the lines around the pattern. This is what the
// live search shows under the list of commits. Returns 1 if the commit leaves the pattern alone.
int show_commit(const std::string& commit, const Pattern& pattern, const SearchOptions& options);
