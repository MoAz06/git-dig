#include "output.h"

#include <algorithm>
#include <chrono>
#include <ctime>

#include "lifetime.h"

namespace {

struct Colors {
    const char* hash = "";
    const char* added = "";
    const char* removed = "";
    const char* match = "";
    const char* match_end = "";
    const char* subject = "";
    const char* detail = "";
    const char* reset = "";
};

constexpr Colors kColors = {"\033[33m", "\033[32m", "\033[31m", "\033[1m", "\033[22m", "\033[1m", "\033[2m", "\033[m"};

struct CommitInfo {
    std::string_view date, author, subject;
};

CommitInfo info_of(const Index& index, CommitPlace place) {
    std::string_view info = index.segment(place.segment).info(place.commit);  // date \n author \n subject
    size_t date_end = info.find('\n');
    size_t author_end = date_end == info.npos ? info.npos : info.find('\n', date_end + 1);
    if (author_end == info.npos) die(kDamaged);
    return {info.substr(0, date_end), info.substr(date_end + 1, author_end - date_end - 1), info.substr(author_end + 1)};
}

std::string hash_of(const Index& index, CommitPlace place) { return to_hex(index.segment(place.segment).sha(place.commit)); }

// The part of a line that we print: without its indentation, and of a long line only what is
// around the first match.
struct Excerpt {
    size_t start, end;
    bool cut_start, cut_end;
};

Excerpt excerpt_of(std::string_view line, size_t match) {
    constexpr size_t kBefore = 60, kWidth = 200;
    auto inside_character = [&](size_t at) { return (uint8_t(line[at]) & 0xc0) == 0x80; };  // of UTF-8

    size_t start = std::min(match, line.find_first_not_of(" \t"));
    bool cut_start = line.size() - start > kWidth && match > start + kBefore;
    if (cut_start) start = match - kBefore;
    size_t end = std::min(line.size(), start + kWidth);
    while (cut_start && start < end && inside_character(start)) start++;
    while (end < line.size() && end > start && inside_character(end)) end--;
    return {start, end, cut_start, end < line.size()};
}

// File contents can hold anything. Keep control characters away from the terminal.
void append_clean(std::string& out, std::string_view text) {
    for (unsigned char c : text) out += c == '\t' ? ' ' : c < 32 || c == 127 ? '?' : char(c);
}

void append_excerpt(std::string& out, std::string_view line, const Pattern& pattern, const Colors& colors) {
    std::optional<Pattern::Match> match = pattern.find(line, 0);
    auto [start, end, cut_start, cut_end] = excerpt_of(line, match ? match->start : 0);

    if (cut_start) out += "...";
    for (size_t at = start; at < end;) {
        size_t next = match ? std::min(match->start, end) : end;
        append_clean(out, line.substr(at, next - at));
        if (next == end) break;
        at = std::min(match->end, end);
        out += colors.match;
        append_clean(out, line.substr(next, at - next));
        out += colors.match_end;
        match = pattern.find(line, at);
    }
    if (cut_end) out += "...";
}

// The commit on one line, without the newline.
void append_header(std::string& out, const Index& index, CommitPlace place, const Colors& colors) {
    CommitInfo info = info_of(index, place);
    out += colors.hash;
    out += hash_of(index, place).substr(0, 12);
    out += colors.reset;
    out += ' ';
    append_clean(out, info.date);
    out += ' ';
    append_clean(out, info.subject);
    out += " (";
    append_clean(out, info.author);
    out += ')';
}

void append_line(std::string& out, const Index& index, const ShownLine& shown, const Pattern& pattern, const Colors& colors) {
    const Segment& segment = index.segment(shown.line.segment);
    const char* color = shown.added ? colors.added : colors.removed;

    out += "  ";
    out += color;
    out += shown.added ? "+ " : "- ";
    out += colors.reset;
    append_clean(out, segment.path(segment.change(shown.change).path));
    out += ": ";
    out += color;
    append_excerpt(out, text_of(index, shown.line), pattern, colors);
    out += colors.reset;
    out += '\n';
}

// 40 becomes "5 weeks".
std::string in_words(long days) {
    auto count = [](long number, const char* unit) { return std::to_string(number) + ' ' + unit + (number == 1 ? "" : "s"); };
    if (days < 14) return count(days, "day");
    if (days < 61) return count(days / 7, "week");
    if (days < 731) return count(days * 12 / 365, "month");
    return count(days * 4 / 1461, "year");
}

// How long ago a date like 2021-10-20 was. Empty for a date in the future, some commits have one.
std::string age_of(std::string_view date) {
    int year;
    unsigned month, day;
    if (sscanf(std::string(date).c_str(), "%d-%u-%u", &year, &month, &day) != 3) return "";
    auto day_number = [](int year, unsigned month, unsigned day) {
        using namespace std::chrono;
        return sys_days(std::chrono::year(year) / std::chrono::month(month) / std::chrono::day(day)).time_since_epoch().count();
    };
    time_t now = time(nullptr);
    tm today = *localtime(&now);
    long days = day_number(today.tm_year + 1900, today.tm_mon + 1, today.tm_mday) - day_number(year, month, day);

    if (days < 0) return "";
    if (days == 0) return "today";
    if (days == 1) return "yesterday";
    return in_words(days) + " ago";
}

void append_who_and_when(std::string& out, const CommitInfo& info) {
    append_clean(out, info.author);
    out += ", ";
    append_clean(out, info.date);
}

constexpr uint64_t kDay = 24 * 60 * 60;

// How long a removed line had been there, such as "stayed 5 years". Only for a line with an added_by.
std::string stayed(const Index& index, const Result& result, const ShownLine& line) {
    uint64_t days = lifetime_of(index, result, line).value() / kDay;
    if (days == 0) return "stayed less than a day";
    // What came with the first commit is often older than the repository.
    bool at_first_commit = index.segment(line.added_by->segment).parents(line.added_by->commit).empty();
    return std::string("stayed ") + (at_first_commit ? "at least " : "") + in_words(days);
}

// The length of the UTF-8 character that the text starts with, 0 if it starts with something else.
size_t character_length(std::string_view text) {
    uint8_t first = text[0];
    size_t length = first < 0x80 ? 1 : first >> 5 == 6 ? 2 : first >> 4 == 14 ? 3 : first >> 3 == 30 ? 4 : 0;
    if (length < 2) return length;
    if (length > text.size()) return 0;

    uint32_t value = first & (0x7f >> length);
    for (size_t i = 1; i < length; i++) {
        if ((uint8_t(text[i]) & 0xc0) != 0x80) return 0;
        value = value << 6 | (text[i] & 0x3f);
    }
    constexpr uint32_t kLowest[] = {0, 0, 0x80, 0x800, 0x10000};
    bool surrogate = value >= 0xd800 && value < 0xe000;
    return value < kLowest[length] || value > 0x10ffff || surrogate ? 0 : length;
}

// JSON can only hold UTF-8, so any other byte becomes U+FFFD, the replacement character.
void append_json(std::string& out, std::string_view text) {
    out += '"';
    while (!text.empty()) {
        size_t length = character_length(text);
        unsigned char c = text[0];
        if (length == 0) {
            out += "\\ufffd";
        } else if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (c < 32 || c == 127) {
            char code[8];
            snprintf(code, sizeof code, "\\u%04x", c);
            out += code;
        } else {
            out += text.substr(0, length);
        }
        text.remove_prefix(std::max<size_t>(length, 1));
    }
    out += '"';
}

// The fields of a commit, without the braces around them.
void append_json_commit(std::string& out, const Index& index, CommitPlace place) {
    CommitInfo info = info_of(index, place);
    out += "\"commit\":\"" + hash_of(index, place) + "\",\"date\":";
    append_json(out, info.date);
    out += ",\"author\":";
    append_json(out, info.author);
    out += ",\"subject\":";
    append_json(out, info.subject);
}

void append_json_line(std::string& out, const Index& index, const Result& result, const ShownLine& shown, const Pattern& pattern) {
    const Segment& segment = index.segment(shown.line.segment);
    Change change = segment.change(shown.change);
    out += shown.added ? "{\"type\":\"added\",\"path\":" : "{\"type\":\"removed\",\"path\":";
    append_json(out, segment.path(change.path));
    if (change.old_path != change.path) {
        out += ",\"old_path\":";
        append_json(out, segment.path(change.old_path));
    }

    std::string_view line = text_of(index, shown.line);
    std::optional<Pattern::Match> match = pattern.find(line, 0);
    Excerpt part = excerpt_of(line, match ? match->start : 0);
    out += ",\"text\":";
    append_json(out, line.substr(part.start, part.end - part.start));
    if (part.cut_start || part.cut_end) out += ",\"cut\":true";

    if (shown.added_by) {
        out += ",\"added_by\":{";
        append_json_commit(out, index, *shown.added_by);
        out += "},\"days\":" + std::to_string(lifetime_of(index, result, shown).value() / kDay);
    }
    out += '}';
}

}  // namespace

std::string as_text(const Index& index, const std::vector<Result>& results, const Pattern& pattern, bool color) {
    Colors colors = color ? kColors : Colors{};
    std::string out;
    for (const Result& result : results) {
        append_header(out, index, result.commit, colors);
        out += '\n';
        for (size_t i = 0; i < result.lines.size(); i++) {
            const ShownLine& line = result.lines[i];
            append_line(out, index, line, pattern, colors);
            // Lines that came in together are often removed together. Then say it once, under the last one.
            bool again = i + 1 < result.lines.size() && result.lines[i + 1].added_by == line.added_by;
            if (!line.added_by || again) continue;
            out += "    added in ";
            append_header(out, index, *line.added_by, colors);
            out += ", " + stayed(index, result, line) + '\n';
        }
        if (result.more_lines) out += "  ... " + std::to_string(result.more_lines) + " more lines\n";
    }
    return out;
}

std::string for_reading(const Index& index, const std::vector<Result>& results, const Pattern& pattern, bool color) {
    Colors colors = color ? kColors : Colors{};
    std::string out;
    for (const Result& result : results) {
        if (!out.empty()) out += '\n';
        CommitInfo info = info_of(index, result.commit);
        out += colors.hash + hash_of(index, result.commit).substr(0, 12) + colors.reset + "  " + colors.subject;
        append_clean(out, info.subject);
        out += std::string(colors.reset) + "\n  " + colors.detail;
        append_who_and_when(out, info);
        std::string age = age_of(info.date);
        if (!age.empty()) out += " (" + age + ")";
        out += std::string(colors.reset) + '\n';

        for (size_t i = 0; i < result.lines.size(); i++) {
            const ShownLine& line = result.lines[i];
            const Segment& segment = index.segment(line.line.segment);
            if (i == 0 || line.change != result.lines[i - 1].change) {
                out += "  ";
                append_clean(out, segment.path(segment.change(line.change).path));
                out += '\n';
            }
            out += std::string("  ") + (line.added ? colors.added : colors.removed) + (line.added ? "+ " : "- ");
            append_excerpt(out, text_of(index, line.line), pattern, colors);
            out += std::string(colors.reset) + '\n';

            bool again = i + 1 < result.lines.size() && result.lines[i + 1].added_by == line.added_by;
            if (!line.added_by || again) continue;
            out += std::string("    ") + colors.detail + "added by ";
            append_who_and_when(out, info_of(index, *line.added_by));
            out += std::string(" in ") + colors.reset + colors.hash + hash_of(index, *line.added_by).substr(0, 12) + colors.reset;
            out += ", " + stayed(index, result, line) + '\n';
        }
        if (result.more_lines)
            out += std::string("  ") + colors.detail + "... " + std::to_string(result.more_lines) + " more lines" + colors.reset + '\n';
    }
    return out;
}

std::string as_json(const Index& index, const std::vector<Result>& results, const Pattern& pattern) {
    std::string out;
    for (const Result& result : results) {
        out += '{';
        append_json_commit(out, index, result.commit);
        out += ",\"change\":" + std::to_string(result.change) + ",\"lines\":[";
        for (size_t i = 0; i < result.lines.size(); i++) {
            if (i > 0) out += ',';
            append_json_line(out, index, result, result.lines[i], pattern);
        }
        out += "],\"more_lines\":" + std::to_string(result.more_lines) + "}\n";
    }
    return out;
}
