#include <algorithm>
#include <cerrno>
#include <clocale>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <thread>
#include <unistd.h>

#include "git.h"
#include "index.h"
#include "live.h"
#include "pattern.h"
#include "search.h"
#include "system.h"

namespace {

constexpr char kVersion[] = "0.7.0";

// For somebody who types git dig to see what it does, and does not have fzf.
constexpr char kExamples[] =
    "git dig finds the commits that added or removed a string.\n"
    "\n"
    "  git dig 'parse_config('             all of them, newest first\n"
    "  git dig --first 'parse_config('     only the one it came in with\n"
    "  git dig --removed 'parse_config('   who removed it, and who had added it\n"
    "  git dig                             search while you type, needs fzf\n"
    "\n"
    "The other options are in git dig -h.\n";

constexpr char kUsage[] =
    "usage: git dig [options] <string> [-- <path>...]\n"
    "       git dig [--live] [<string>] [-- <path>...]\n"
    "\n"
    "Shows the commits that added or removed <string>, like git log -S<string>.\n"
    "Without a string it searches while you type. The answer comes from an index\n"
    "that is built on the first run and brought up to date by itself after new commits.\n"
    "Put quotes around a string with characters such as ( * $ in it.\n"
    "\n"
    "what to look for\n"
    "  -i, --ignore-case\n"
    "  -E, --regex    <string> is an extended regular expression, as in grep -E\n"
    "  -e <string>    the string to look for, if it starts with a dash\n"
    "  --all          search all branches and tags, not only the current branch\n"
    "  --removed      only commits that removed it, and who had added those lines\n"
    "  --longest      like --removed, but what had been there the longest comes first\n"
    "  --added        only commits that added it\n"
    "\n"
    "what to show\n"
    "  --live         search while you type, needs fzf\n"
    "  -n <count>     show at most this many commits\n"
    "  --first        only the oldest one, where the string first appeared\n"
    "  --reverse      oldest first\n"
    "  --oneline      one line per commit, without the matching lines\n"
    "  --hashes       print only the commit hashes\n"
    "  --json         one JSON object per commit, for scripts and editors\n"
    "  --show <hash>  show where this commit added or removed <string>\n"
    "  --color        colors, also when the output is not a terminal\n"
    "  --no-color\n"
    "  --quiet        no progress and no notes, only results and errors\n"
    "\n"
    "the index\n"
    "  --update       bring the index up to date without searching\n"
    "  --rebuild      throw the index away and build it again\n"
    "  --force        build the index even if it looks too big for the memory that is free\n"
    "\n"
    "other\n"
    "  -C <dir>       run as if started in this directory\n"
    "  -j <threads>   number of threads to use\n"
    "  -h, --help\n"
    "  --version\n";

struct Options {
    SearchOptions search;
    std::string directory;
    std::string show;  // the commit for --show
    std::vector<std::string> words;  // the string, if it was typed without -e
    bool all = false;
    bool has_pattern = false;
    bool first = false;
    bool live = false;
    bool nothing_asked = false;  // just git dig, on a terminal
    bool update = false;
    bool rebuild = false;
    bool force = false;
};

long parse_number(const std::string& text, long lowest, long highest, const char* option) {
    char* end;
    errno = 0;
    long value = strtol(text.c_str(), &end, 10);
    if (text.empty() || *end || errno || value < lowest || value > highest)
        die("'" + text + "' is not a valid value for " + option);
    return value;
}

bool color_by_default() {
    const char* no_color = getenv("NO_COLOR");  // see no-color.org
    if (no_color && *no_color) return false;
    return is_terminal(stdout);
}

Options parse_arguments(int argc, char** argv) {
    Options options;
    options.search.color = color_by_default();
    options.search.terminal = is_terminal(stdout);
    options.search.threads = std::clamp<long>(std::thread::hardware_concurrency(), 1, 16);

    int i = 1;
    auto value = [&]() -> std::string {
        if (i + 1 >= argc) die(std::string(argv[i]) + " needs a value");
        return argv[++i];
    };

    for (; i < argc; i++) {
        std::string argument = argv[i];
        if (argument == "--") {
            options.search.paths.assign(argv + i + 1, argv + argc);
            break;
        } else if (argument == "-n") {
            options.search.max_count = parse_number(value(), 0, 1000000000, "-n");
        } else if (argument == "-j") {
            options.search.threads = parse_number(value(), 1, 256, "-j");
        } else if (argument == "-e") {
            if (options.has_pattern) die("-e was given more than once");
            options.search.pattern = value();
            options.has_pattern = true;
        } else if (argument == "-C") {
            options.directory = value();
        } else if (argument == "-i" || argument == "--ignore-case") {
            options.search.ignore_case = true;
        } else if (argument == "-E" || argument == "--regex") {
            options.search.regex = true;
        } else if (argument == "-iE" || argument == "-Ei") {
            options.search.ignore_case = options.search.regex = true;
        } else if (argument == "--all") {
            options.all = true;
        } else if (argument == "--added") {
            options.search.only = SearchOptions::kAdded;
        } else if (argument == "--removed") {
            options.search.only = SearchOptions::kRemoved;
        } else if (argument == "--longest") {
            options.search.longest = true;
        } else if (argument == "--first") {
            options.first = true;
        } else if (argument == "--reverse") {
            options.search.reverse = true;
        } else if (argument == "--hashes") {
            options.search.format = SearchOptions::kHashes;
        } else if (argument == "--oneline") {
            options.search.format = SearchOptions::kOneline;
        } else if (argument == "--json") {
            options.search.format = SearchOptions::kJson;
        } else if (argument == "--live") {
            options.live = true;
        } else if (argument == "--show") {
            options.show = value();
            if (options.show.empty()) die("--show needs a commit");
        } else if (argument == "--color") {
            options.search.color = true;
        } else if (argument == "--no-color") {
            options.search.color = false;
        } else if (argument == "--update") {
            options.update = true;
        } else if (argument == "--rebuild") {
            options.rebuild = true;
        } else if (argument == "--force") {
            options.force = true;
        } else if (argument == "--quiet") {
            quiet = true;
        } else if (argument == "--help" || argument == "-h") {
            fputs(kUsage, stdout);
            exit(0);
        } else if (argument == "--version") {
            printf("git-dig %s\n", kVersion);
            exit(0);
        } else if (argument.size() > 1 && argument[0] == '-') {
            die("unknown option " + argument + ", see git dig -h");
        } else {
            options.words.push_back(argument);
        }
    }

    if (options.has_pattern && !options.words.empty()) die("more than one search string, put paths after --");
    // Several words are one string, so that simple ones do not need quotes.
    for (const std::string& word : options.words) {
        if (options.has_pattern) options.search.pattern += ' ';
        options.search.pattern += word;
        options.has_pattern = true;
    }
    if (options.search.longest) {
        if (options.search.only == SearchOptions::kAdded) die("--longest is about lines that were removed, so leave out --added");
        if (options.first || options.search.reverse)
            die(std::string("--longest has an order of its own, so leave out ") + (options.first ? "--first" : "--reverse"));
        options.search.only = SearchOptions::kRemoved;
    }
    if (options.first) {
        options.search.reverse = true;
        if (options.search.max_count < 0) options.search.max_count = 1;
    }

    if (!options.show.empty() && !options.has_pattern) die("--show needs a search string as well");
    if (!options.has_pattern && !options.update && !options.rebuild && !options.live) {
        if (!options.search.terminal || !is_terminal(stdin)) {
            fputs(kUsage, stderr);
            exit(2);
        }
        options.live = options.nothing_asked = true;
    }
    if (options.has_pattern && options.search.pattern.empty()) die("the search string is empty");
    // The index knows lines, so it cannot say anything about a string that spans two of them.
    if (options.search.pattern.find('\n') != std::string::npos) die("the search string cannot contain a newline");
    return options;
}

#if defined(__APPLE__)
// Does this regex use \w, \b, \< or another escape that GNU has added? On a Mac those match nothing.
bool has_gnu_escapes(std::string_view regex) {
    for (size_t at = 0; at + 1 < regex.size(); at++) {
        if (regex[at] != '\\') continue;
        if (std::string_view("wWsSbB<>").find(regex[++at]) != std::string_view::npos) return true;
    }
    return false;
}
#endif

// Turns a path as typed into one from the top of the repository.
std::string path_in_repository(const std::string& prefix, const std::string& typed) {
    bool absolute = typed.starts_with('/');
#if defined(_WIN32)
    absolute |= typed.starts_with('\\') || (typed.size() > 1 && typed[1] == ':');
#endif
    if (absolute) die("give paths relative to the current directory: " + typed);

    std::vector<std::string> parts;
    std::string path = prefix + typed + '/';
#if defined(_WIN32)
    std::replace(path.begin(), path.end(), '\\', '/');
#endif
    for (size_t start = 0, slash; (slash = path.find('/', start)) != std::string::npos; start = slash + 1) {
        std::string part = path.substr(start, slash - start);
        if (part.empty() || part == ".") continue;
        if (part != "..") {
            parts.push_back(part);
        } else if (parts.empty()) {
            die("this path is outside the repository: " + typed);
        } else {
            parts.pop_back();
        }
    }

    std::string result;
    for (const std::string& part : parts) result += (result.empty() ? "" : "/") + part;
    return result;
}

// What to say on a terminal when there are no results.
std::string nothing_found(const Options& options, size_t other_commits) {
    if (other_commits > 0) {  // so it does occur, only not in the way that was asked for
        bool removed = options.search.only == SearchOptions::kRemoved;
        std::string count = other_commits == 1 ? "commit" : std::to_string(other_commits) + " commits";
        const char* option = options.search.longest ? "--longest" : removed ? "--removed" : "--added";
        return std::string("no commit") + (options.all ? "" : " on this branch") + (removed ? " removed '" : " added '") +
               options.search.pattern + "'" + (options.search.paths.empty() ? "" : " in these files") + ". Leave out " +
               option + " to see the " + count + " that " + (removed ? "added" : "removed") + " or moved it";
    }

    std::string text = "nothing found for '" + options.search.pattern + "'";
    for (size_t i = 1; i < options.words.size(); i++)
        if (access(options.words[i].c_str(), F_OK) == 0) return text + ". To search only in " + options.words[i] + ", put -- before it";
    if (!options.all) text += " on this branch";
    if (!options.search.paths.empty()) text += " in these files";
    if (options.search.ignore_case && options.all) return text;
    text += ". Try ";
    if (!options.search.ignore_case) text += "-i to ignore upper and lower case";
    if (!options.search.ignore_case && !options.all) text += ", or ";
    if (!options.all) text += "--all to search every branch";
    return text;
}

int run(int argc, char** argv) {
    double started = seconds_now();
    Options options = parse_arguments(argc, argv);
    if (!options.directory.empty() && chdir(options.directory.c_str()) != 0) die("cannot go to " + options.directory);

#if !defined(_WIN32)
    // The locale tells the regex functions which bytes make up a letter, as it does for git. Not on
    // Windows: there it depends on the machine whether half of an é is a letter.
    if (options.search.regex || options.search.ignore_case) setlocale(LC_CTYPE, "");
#endif
    // A mistake in a regex has to come out now, not after an index was built for nothing. In the
    // live search it may be half finished.
    std::optional<Pattern> pattern;
    if (options.has_pattern && !options.live)
        pattern.emplace(options.search.pattern, options.search.regex, options.search.ignore_case);
#if defined(__APPLE__)
    if (options.search.regex && has_gnu_escapes(options.search.pattern))
        note("\\w, \\s and \\b do not work in git on a Mac, so not here either. Use [[:alnum:]_] or [[:space:]]");
#endif
    if (!options.show.empty()) return show_commit(options.show, *pattern, options.search);

    if (options.live) {  // for the same reason
        std::string problem = problem_with_fzf();
        if (options.nothing_asked && !problem.empty()) {
            fputs(kExamples, stderr);
            note(problem);
            return 2;
        }
        if (!problem.empty()) die(problem);
    }

    Repository repo = find_repository(options.all);
    const SearchOptions as_typed = options.search;
    for (std::string& path : options.search.paths) path = path_in_repository(repo.prefix, path);

    Index index(repo, options.all);
    // How long the index took has been said by then.
    if (index.refresh(options.search.threads, options.rebuild, options.force)) started = seconds_now();
    if (options.live) return live_search(as_typed, options.all, !index.shallow_commits().empty());
    if (!pattern) return 0;
    options.search.started = started;
    CommitCount count = search(index, *pattern, options.search);
    if (count.printed > 0) return 0;
    if (options.search.terminal && options.search.max_count != 0) note(nothing_found(options, count.changed));
    return 1;
}

}  // namespace

int main(int argc, char** argv) try {
    set_up_terminal();
    set_variable("GIT_FLUSH", "0");  // or git writes every commit to the pipe on its own, which takes a third of a build
    if (argc == 3 && std::string(argv[1]) == "-c" && is_shell_of_fzf()) return run_for_fzf(argv[2], run);
    return run(argc, argv);
} catch (const std::bad_alloc&) {
    die("out of memory");
} catch (const std::exception& e) {
    die(e.what());
}
