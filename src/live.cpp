#include "live.h"

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <unistd.h>

#include "git.h"
#include "system.h"

namespace {

constexpr size_t kContext = 3;  // lines to show before and after a line with the pattern

// fzf runs every command with $SHELL -c, and at the next keystroke it ends that shell. On Windows a sh that
// ends while it starts git-dig leaves it behind, waiting forever. It also takes \\ for one backslash. So
// there git-dig is the shell itself.
#if defined(_WIN32)
constexpr bool kIsShellOfFzf = true;
constexpr int kOldestFzf = 51;  // older ones think it is cmd.exe if it is in a folder like Git\cmd
#else
constexpr bool kIsShellOfFzf = false;
constexpr int kOldestFzf = 25;  // fzf 0.25 has --disabled, which keeps fzf from filtering the list itself
#endif

std::string no_fzf() { return "the live search needs fzf, " + how_to_install_fzf(); }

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

// The words of a command in which only single quotes and backslashes are special, as in what quoted() makes.
std::vector<std::string> split(const std::string& command) {
    std::vector<std::string> words;
    bool in_word = false, in_quotes = false;
    for (size_t i = 0; i < command.size(); i++) {
        char c = command[i];
        if (c == ' ' && !in_quotes) {
            in_word = false;
            continue;
        }
        if (!in_word) words.emplace_back();
        in_word = true;
        if (c == '\'') {
            in_quotes = !in_quotes;
        } else {
            if (c == '\\' && !in_quotes && i + 1 < command.size()) c = command[++i];
            words.back() += c;
        }
    }
    return words;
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
    int ends[2];
    open_pipe(ends);
    pid_t fzf = start_program({"fzf", "--version"}, -1, ends[1], true);
    close(ends[1]);
    FILE* out = fdopen(ends[0], "rb");
    char version[64] = "";
    if (!fgets(version, sizeof version, out)) version[0] = '\0';
    fclose(out);
    if (fzf == -1) return no_fzf();
    wait_for(fzf);

    // It prints something like "0.67.0 (debian)". If it ever prints something else, just try.
    int major = 0, minor = 0;
    if (sscanf(version, "%d.%d", &major, &minor) != 2 || major > 0 || minor >= kOldestFzf) return "";
    version[strcspn(version, " \r\n")] = '\0';
    return "the live search needs fzf 0." + std::to_string(kOldestFzf) + " or newer, this is fzf " + version;
}

int live_search(const SearchOptions& options, bool all, bool shallow) {
    const std::string program = own_path(), shell = find_shell();
    if (program.empty()) die("cannot find out where git-dig itself is");
    if (shell.empty()) die("the live search needs the sh that comes with Git for Windows");
    std::string git_dig = kIsShellOfFzf ? "git-dig" : quoted(program);

    // What to look for has to be the same in the list, below it and in the pager.
    std::string matching = std::string(options.ignore_case ? " -i" : "") + (options.regex ? " -E" : "");
    std::string matching_in_git = std::string(options.ignore_case ? " -i" : "") + (options.regex ? " --pickaxe-regex" : "");
    std::string limits;
    if (all) limits += " --all";
    if (options.only == SearchOptions::kAdded) limits += " --added";
    if (options.only == SearchOptions::kRemoved) limits += options.longest ? " --longest" : " --removed";
    if (!options.paths.empty()) limits += " --";
    for (const std::string& path : options.paths) limits += ' ' + quoted(path);

    // fzf puts what was typed in place of {q} and the commit of the current line in place of {1},
    // both between quotes. An error message ends up in the list, where it can be read. A note
    // would end up there too, hence --quiet.
    auto search = [&](const std::string& typed) {
        std::string command = git_dig + " --quiet --oneline --color" + matching + " -e " + typed + limits;
        return kIsShellOfFzf ? command : "[ -z " + typed + " ] || " + command + " 2>&1 || true";
    };
    std::string header = "enter opens the commit, esc quits";
    if (shallow) header += "\nshallow clone: its oldest commits seem to add everything older";
    std::string with_a_commit = "[ -z {1} ] || [ -z {q} ] || ";
    std::string preview = git_dig + " --color" + matching + " --show {1} -e {q}";

    set_variable("FZF_DEFAULT_COMMAND", search(quoted(options.pattern)));  // fills the list at the start
    set_variable("SHELL", kIsShellOfFzf ? program : shell);
    std::vector<std::string> arguments = {
        "fzf", "--ansi", "--disabled", "--layout=reverse",
        "--prompt", "history> ",
        "--header", header,
        "--query", options.pattern,
        "--bind", "change:reload:" + search("{q}"),
        "--bind", "enter:execute:" + with_a_commit + "git show --color=always" + matching_in_git + " -S{q} {1} -- | less -R",
        "--preview", kIsShellOfFzf ? preview : with_a_commit + preview,
        "--preview-window", "down:60%:wrap",
    };
    pid_t fzf = start_program(arguments);
    leave_signals_to_program();  // Ctrl-C in the pager must not end us while fzf still owns the terminal
    if (fzf == -1) die(no_fzf());
    int code = wait_for(fzf);
    // fzf says 1 when nothing was chosen and 130 when you leave with esc. Neither is a failure here.
    return code == 1 || code == 130 ? 0 : code;
}

bool is_shell_of_fzf() {
    const char* shell = getenv("SHELL");
    return kIsShellOfFzf && shell && shell == own_path();
}

int run_for_fzf(const std::string& command, const std::function<int(int, char**)>& run) {
    std::vector<std::string> words = split(command);
    if (words.empty()) return 0;
    if (words[0] != "git-dig") {  // the pager after enter, which is for a real shell
        set_variable("SHELL", find_shell());
        pid_t shell = start_in_shell(command, -1);
        leave_signals_to_program();
        return shell == -1 ? 127 : wait_for(shell);
    }
    // Nothing was typed or there is no commit to show.
    auto paths = std::find(words.begin(), words.end(), "--");
    if (std::find(words.begin(), paths, "") != paths) return 0;
    dup2(STDOUT_FILENO, STDERR_FILENO);
    std::vector<char*> arguments;
    for (std::string& word : words) arguments.push_back(word.data());
    run(arguments.size(), arguments.data());
    return 0;  // not finding anything is not a mistake for fzf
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
    for (ssize_t length; (length = read_until('\n', &line, &capacity, git.out())) > 0;) {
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
