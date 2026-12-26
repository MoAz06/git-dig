#include "pattern.h"

#include <algorithm>

#include "util.h"

namespace {

bool is_letter_or_digit(char c) { return (lower(c) >= 'a' && lower(c) <= 'z') || (c >= '0' && c <= '9'); }

// The position after the bracket expression that starts here, like [a-z] or []x[:digit:]].
size_t skip_brackets(std::string_view regex, size_t at) {
    at++;
    if (at < regex.size() && regex[at] == '^') at++;
    if (at < regex.size() && regex[at] == ']') at++;  // as the first one it is an ordinary character
    while (at < regex.size() && regex[at] != ']') {
        char kind = regex[at] == '[' && at + 1 < regex.size() ? regex[at + 1] : 0;
        if (kind == ':' || kind == '.' || kind == '=') {
            size_t end = regex.find(std::string{kind, ']'}, at + 2);
            at = end == regex.npos ? regex.size() : end + 2;
        } else {
            at++;
        }
    }
    return std::min(at + 1, regex.size());
}

// The position after the group that starts here.
size_t skip_group(std::string_view regex, size_t at) {
    int depth = 0;
    while (at < regex.size()) {
        char c = regex[at];
        if (c == '[') {
            at = skip_brackets(regex, at);
            continue;
        }
        at += c == '\\' ? 2 : 1;
        if (c == '(') depth++;
        if (c == ')' && --depth == 0) break;
    }
    return std::min(at, regex.size());
}

// The longest string that every match of this valid regex contains, empty if none is found.
// Looking for that first is a lot faster than trying the regex on every line.
std::string literal_in(std::string_view regex, bool ignore_case) {
    std::string longest, run;
    auto end_run = [&] {
        if (run.size() > longest.size()) longest = run;
        run.clear();
    };
    for (size_t at = 0; at < regex.size();) {
        char c = regex[at];
        if (c == '|') return {};  // one side has to match, not both
        if (c == '(' || c == '[') {
            end_run();
            at = c == '(' ? skip_group(regex, at) : skip_brackets(regex, at);
        } else if (c == '*' || c == '?' || c == '{') {
            // The character before it may be missing. Take all bytes of it if this is UTF-8.
            while (run.size() > 1 && (run.back() & 0xc0) == 0x80) run.pop_back();
            if (!run.empty()) run.pop_back();
            end_run();
            at = c == '{' ? std::min(regex.find('}', at), regex.size() - 1) + 1 : at + 1;
        } else if (c == '.' || c == '^' || c == '$' || c == '+' || c == ')') {
            end_run();
            at++;
        } else {
            if (c == '\\') {
                c = at + 1 < regex.size() ? regex[at + 1] : 0;
                at++;
                // \w, \1 and \< have a meaning of their own, \. is just a dot.
                if (is_letter_or_digit(c) || std::string_view("<>`'").find(c) != std::string_view::npos) c = 0;
            }
            // Without regard to case glibc also takes the letters ſ for s and ı for i.
            bool other_forms = ignore_case && (c & 0x80 || lower(c) == 's' || lower(c) == 'i');
            if (c == 0 || other_forms) {
                end_run();
            } else {
                run += c;
            }
            at++;
        }
    }
    end_run();
    return longest;
}

// A regex that matches this text and nothing else.
std::string escaped(const std::string& text) {
    std::string regex;
    for (char c : text) {
        if (std::string_view("\\^$.[]|()*+?{}").find(c) != std::string_view::npos) regex += '\\';
        regex += c;
    }
    return regex;
}

}  // namespace

Pattern::Pattern(const std::string& text, bool regex, bool ignore_case)
    : text_(text), is_regex_(regex), ignore_case_(ignore_case) {
    // Git looks for É when you type é, and for that it needs a regex.
    bool only_ascii = std::none_of(text.begin(), text.end(), [](char c) { return c & 0x80; });
    if (!regex && (!ignore_case || only_ascii)) {
        finder_.emplace(text, ignore_case);
        return;
    }

    std::string source = regex ? text : escaped(text);
    regex_.reset(new regex_t{});
    int error = regcomp(regex_.get(), source.c_str(), REG_EXTENDED | REG_NEWLINE | (ignore_case ? REG_ICASE : 0));
    if (error) {
        char message[200];
        regerror(error, regex_.get(), message, sizeof message);
        die("this regex is not valid: " + std::string(message));
    }
    Match match;
    if (match_regex("", 0, match)) die("this regex also matches an empty string, so it matches everywhere");

    std::string literal = literal_in(source, ignore_case);
    if (!literal.empty()) finder_.emplace(literal, ignore_case);
}

bool Pattern::match_regex(std::string_view line, size_t from, Match& match) const {
    regmatch_t found{0, regoff_t(line.size() - from)};
    int flags = REG_STARTEND | (from > 0 ? REG_NOTBOL : 0);
    int status = regexec(regex_.get(), line.data() + from, 1, &found, flags);
    if (status == REG_ESPACE) die("out of memory");
    if (status != 0) return false;
    match = {from + found.rm_so, from + found.rm_eo};
    return true;
}

int Pattern::count(std::string_view line) const {
    if (!regex_) return finder_->count(reinterpret_cast<const uint8_t*>(line.data()), line.size());

    int total = 0;
    Match match;
    for (size_t at = 0; at < line.size() && match_regex(line, at, match); total++)
        at = match.end + (match.start == match.end);
    return total;
}

std::optional<Pattern::Match> Pattern::find(std::string_view line, size_t from) const {
    if (regex_) {
        Match match;
        while (from < line.size() && match_regex(line, from, match)) {
            if (match.start < match.end) return match;
            from = match.end + 1;
        }
        return {};
    }
    if (!ignore_case_) {
        size_t at = line.find(text_, from);
        return at == line.npos ? std::nullopt : std::optional(Match{at, at + text_.size()});
    }
    auto text = reinterpret_cast<const uint8_t*>(line.data());
    for (size_t at = from; at + text_.size() <= line.size(); at++)
        if (finder_->equal(text + at)) return Match{at, at + text_.size()};
    return {};
}
