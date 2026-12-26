#include "live.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include "git.h"

extern char** environ;

namespace {

constexpr size_t kContext = 3;  // lines to show before and after a line with the pattern
constexpr int kOldestFzf = 25;  // fzf 0.25 has --disabled, which keeps fzf from filtering the list itself

// The file this program was started from.
std::string own_path() {
    std::error_code error;
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);  // only says how long the path is
    std::string path(size, '\0');
    _NSGetExecutablePath(path.data(), &size);
    path = std::filesystem::canonical(path.c_str(), error).string();
#else
    std::string path = std::filesystem::read_symlink("/proc/self/exe", error).string();
#endif
    if (error) die("cannot find out where git-dig itself is");
    return path;
}

// Says that there is no fzf, and how to get it on this system.
std::string no_fzf() {
    std::string advice = "see https://github.com/junegunn/fzf";
#if defined(__APPLE__)
    advice = "install it with: brew install fzf";
#else
    constexpr const char* kInstallers[][2] = {{"/usr/bin/apt", "sudo apt install fzf"},
                                              {"/usr/bin/dnf", "sudo dnf install fzf"},
                                              {"/usr/bin/pacman", "sudo pacman -S fzf"}};
    for (const auto& [program, command] : kInstallers)
        if (access(program, X_OK) == 0) advice = std::string("install it with: ") + command;
#endif
    return "the live search needs fzf, " + advice;
}

// For use in a shell command.
std::string quoted(const std::string& text) {
    std::string result = "'";
    for (char c : text) {
        if (c == '\'') {
            result += "'\\''";
        } else {
            result += c;
        }
    }
    return result + "'";
}

// Git colors its output with escape codes. This is the length of the one that `text` starts
// with, 0 if it starts with something else.
size_t color_code(std::string_view text) {
    if (!text.starts_with("\033[")) return 0;
    size_t end = text.find_first_not_of("0123456789;", 2);
    return end != text.npos && text[end] == 'm' ? end + 1 : 0;
}

std::string without_colors(std::string_view text) {
    std::string plain;
    while (!text.empty()) {
        size_t code = color_code(text);
        if (code == 0) plain += text[0];
        text.remove_prefix(std::max<size_t>(code, 1));
    }
    return plain;
}

// The next match in a line of a diff, from this place in its text on. The positions are those in
// the whole line, so with the plus or minus in front.
std::optional<Pattern::Match> next_match(const Pattern& pattern, std::string_view line, size_t from) {
    if (line.empty()) return {};
    std::optional<Pattern::Match> match = pattern.find(line.substr(1), from);
    if (match) match = {match->start + 1, match->end + 1};
    return match;
}

// Prints a line of git's output. The colors stay, but a file can hold anything, so other control
// characters are kept away from the terminal. With `marked` every match is shown in reverse video.
// The first character is that of the diff: a plus, a minus or a space.
void print_line(std::string_view text, const Pattern* marked = nullptr) {
    constexpr char kReverse[] = "\033[7m", kNormal[] = "\033[27m";
    std::string out, plain = marked ? without_colors(text) : "";
    std::string_view line = std::string_view(plain).substr(0, plain.find_last_not_of('\n') + 1);
    std::optional<Pattern::Match> match = marked ? next_match(*marked, line, 0) : std::nullopt;

    for (size_t at = 0; !text.empty();) {  // `at` is the place in the line without colors
        if (size_t code = color_code(text)) {
            out += text.substr(0, code);
            text.remove_prefix(code);
            if (match && at > match->start) out += kReverse;  // the code may have switched it off
            continue;
        }
        if (match && at == match->start) out += kReverse;
        unsigned char c = text[0];
        // The \r is that of a Windows line ending.
        if (c != '\r') out += c == '\t' || c == '\n' || (c >= 32 && c != 127) ? char(c) : '?';
        text.remove_prefix(1);
        at++;
        if (match && at == match->end) {
            out += kNormal;
            match = next_match(*marked, line, at - 1);
        }
    }
    fwrite(out.data(), 1, out.size(), stdout);
}

}  // namespace

std::string problem_with_fzf() {
    char version[64] = "";
    FILE* fzf = popen("fzf --version 2> /dev/null", "r");
    if (!fzf || !fgets(version, sizeof version, fzf)) version[0] = '\0';
    int status = fzf ? pclose(fzf) : -1;
    // 127 is what the shell says when it cannot find a command.
    if (!fzf || !WIFEXITED(status) || WEXITSTATUS(status) == 127) return no_fzf();

    // It prints something like "0.67.0 (debian)". If it ever prints something else, just try.
    int major = 0, minor = 0;
    if (sscanf(version, "%d.%d", &major, &minor) != 2 || major > 0 || minor >= kOldestFzf) return "";
    version[strcspn(version, " \n")] = '\0';
    return "the live search needs fzf 0." + std::to_string(kOldestFzf) + " or newer, this is fzf " + version;
}

int live_search(const SearchOptions& options, bool all, bool shallow) {
    std::string git_dig = quoted(own_path());

    // What to look for has to be the same in the list, below it and in the pager.
    std::string matching = std::string(options.ignore_case ? " -i" : "") + (options.regex ? " -E" : "");
    std::string matching_in_git = std::string(options.ignore_case ? " -i" : "") + (options.regex ? " --pickaxe-regex" : "");
    std::string limits;
    if (all) limits += " --all";
    if (options.only == SearchOptions::kAdded) limits += " --added";
    if (options.only == SearchOptions::kRemoved) limits += " --removed";
    if (!options.paths.empty()) limits += " --";
    for (const std::string& path : options.paths) limits += ' ' + quoted(path);

    // fzf puts what was typed in place of {q} and the commit of the current line in place of {1},
    // both between quotes. An error message ends up in the list, where it can be read. A note
    // would end up there too, hence --quiet.
    auto search = [&](const std::string& typed) {
        return "[ -z " + typed + " ] || " + git_dig + " --quiet --oneline --color" + matching + " -e " + typed + limits +
               " 2>&1 || true";
    };
    std::string header = "enter opens the commit, esc quits";
    if (shallow) header += "\nshallow clone: its oldest commits seem to add everything older";
    std::string with_a_commit = "[ -z {1} ] || [ -z {q} ] || ";

    setenv("FZF_DEFAULT_COMMAND", search(quoted(options.pattern)).c_str(), 1);  // fills the list at the start
    setenv("SHELL", "/bin/sh", 1);  // fzf runs these commands with $SHELL, and they are written for sh
    std::vector<std::string> arguments = {
        "fzf", "--ansi", "--disabled", "--layout=reverse",
        "--prompt", "history> ",
        "--header", header,
        "--query", options.pattern,
        "--bind", "change:reload:" + search("{q}"),
        "--bind", "enter:execute:" + with_a_commit + "git show --color=always" + matching_in_git + " -S{q} {1} -- | less -R",
        "--preview", with_a_commit + git_dig + " --color" + matching + " --show {1} -e {q}",
        "--preview-window", "down:60%:wrap",
    };
    std::vector<char*> argv;
    for (std::string& argument : arguments) argv.push_back(argument.data());
    argv.push_back(nullptr);

    pid_t pid;
    bool started = posix_spawnp(&pid, "fzf", nullptr, nullptr, argv.data(), environ) == 0;
    // Ctrl-C in the pager must not end us while fzf still owns the terminal.
    signal(SIGINT, SIG_IGN);
    int status = 0;
    while (started && waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    int code = !started ? 127 : WIFEXITED(status) ? WEXITSTATUS(status) : 2;
    if (code == 127) die(no_fzf());
    // fzf says 1 when nothing was chosen and 130 when you leave with esc. Neither is a failure here.
    return code == 1 || code == 130 ? 0 : code;
}

int show_commit(const std::string& commit, const Pattern& pattern, const SearchOptions& options) {
    if (commit.empty() || commit[0] == '-') die("'" + commit + "' is not a commit");
    bool color = options.color;
    // Git leaves out the files in which the number of matches stays the same, as git log -S does.
    std::vector<std::string> arguments = {
        "show", color ? "--color=always" : "--color=never", "--no-show-signature", "--no-ext-diff", "--no-textconv",
        "--abbrev=12", "--date=short", "--format=%C(yellow)%h%C(reset) %ad %s (%an)", "-S" + options.pattern};
    if (options.ignore_case) arguments.push_back("-i");
    if (options.regex) arguments.push_back("--pickaxe-regex");
    arguments.push_back(commit + "^{commit}");
    arguments.push_back("--");
    Git git(arguments);

    struct HunkLine {
        std::string text;
        bool hit;  // adds or removes the pattern
    };
    std::vector<HunkLine> hunk;  // starts with its @@ line
    std::string old_name, name;  // the --- line of the current file, and the line to print above its hunks
    bool in_diff = false;

    // Of a hunk only the lines around the pattern are shown, and nothing if the pattern is not in it.
    auto end_hunk = [&] {
        std::vector<bool> shown(hunk.size());
        bool wanted = false;
        for (size_t i = 0; i < hunk.size(); i++) {
            if (!hunk[i].hit) continue;
            wanted = true;
            size_t first = std::max(i, kContext) - kContext, last = std::min(hunk.size() - 1, i + kContext);
            std::fill(shown.begin() + first, shown.begin() + last + 1, true);
        }
        if (wanted) {
            shown[0] = true;
            print_line(name);
            name.clear();
        }
        for (size_t i = 0, end; wanted && i < hunk.size(); i = end) {
            for (end = i; end < hunk.size() && shown[end] == shown[i];) end++;
            // Leaving out a line or two would only put a line of dots in their place.
            bool left_out = !shown[i] && end - i >= kContext;
            if (left_out) print_line(color ? "\033[36m...\033[m\n" : "...\n");
            for (size_t j = i; j < end && !left_out; j++) {
                print_line(hunk[j].text, j > 0 && color ? &pattern : nullptr);
            }
        }
        hunk.clear();
    };

    char* line = nullptr;
    size_t capacity = 0;
    bool found = false;  // git prints nothing at all for a commit that leaves the pattern alone
    for (ssize_t length; (length = getline(&line, &capacity, git.out())) > 0;) {
        found = true;
        std::string_view text(line, length);
        std::string plain = without_colors(text);
        if (plain.starts_with("diff --")) {
            end_hunk();
            in_diff = true;
            old_name.clear();
            name.clear();
        } else if (in_diff && plain.starts_with("@@")) {
            end_hunk();
            hunk.push_back({std::string(text), false});
        } else if (!hunk.empty()) {
            bool changed = plain[0] == '+' || plain[0] == '-';
            if (plain.back() == '\n') plain.pop_back();
            hunk.push_back({std::string(text), changed && next_match(pattern, plain, 0)});
        } else if (!in_diff || plain.starts_with("Binary files ")) {
            print_line(text);
        } else if (plain.starts_with("--- ")) {
            old_name = text;
        } else if (plain.starts_with("+++ ")) {
            name = plain.starts_with("+++ /dev/null") ? old_name : std::string(text);
        }
    }
    end_hunk();
    free(line);
    if (git.wait() != 0) return 2;
    return found ? 0 : 1;
}
