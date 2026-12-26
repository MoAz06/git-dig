#pragma once

#include <memory>
#include <optional>
#include <regex.h>
#include <string>
#include <string_view>

#include "finder.h"

// What to look for: a string or a regex. It looks at one line at a time and counts matches the
// way git log -S does.
class Pattern {
public:
    struct Match {
        size_t start, end;
    };

    // Stops the program if the regex is not valid.
    Pattern(const std::string& text, bool regex, bool ignore_case);

    // glibc lets only one thread at a time use a compiled regex, so every thread makes a copy.
    Pattern(const Pattern& other) : Pattern(other.text_, other.is_regex_, other.ignore_case_) {}

    // Finds a string that every match contains, null if there is none. A line without it cannot match.
    const Finder* finder() const { return finder_ ? &*finder_ : nullptr; }

    // `line` has to be part of an index, see Finder::each.
    int count(std::string_view line) const;

    // The first match that starts at `from` or later and is not empty. This one takes any text.
    std::optional<Match> find(std::string_view line, size_t from) const;

private:
    struct FreeRegex {
        void operator()(regex_t* regex) const {
            regfree(regex);
            delete regex;
        }
    };

    bool match_regex(std::string_view line, size_t from, Match& match) const;

    std::string text_;
    bool is_regex_;
    bool ignore_case_;
    std::unique_ptr<regex_t, FreeRegex> regex_;  // null for a string
    std::optional<Finder> finder_;
};
