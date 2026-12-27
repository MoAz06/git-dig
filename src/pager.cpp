#include "pager.h"

#include <algorithm>
#include <unistd.h>

#include "git.h"
#include "system.h"

namespace {

bool fits_on_screen(const std::string& text) {
    int rows = terminal_rows();
    int last_lines = 3;  // the summary and the next prompt
    return rows == 0 || std::count(text.begin(), text.end(), '\n') + last_lines <= rows;
}

std::string pager_of_git() {
    Git git({"var", "GIT_PAGER"}, {}, Git::kQuiet);
    std::string pager;
    for (int c; (c = fgetc(git.out())) != EOF && c != '\n';) pager += char(c);
    return git.wait() == 0 && pager != "cat" ? pager : "";
}

}  // namespace

void print_in_pager(const std::string& text) {
    std::string command = fits_on_screen(text) ? "" : pager_of_git();
    if (!command.empty()) {
        set_variable("LESS", "FRX", false);  // the same defaults as git: colors, and no clearing of the screen
        set_variable("LV", "-c", false);
        int ends[2];
        open_pipe(ends);
        pid_t pager = start_in_shell(command, ends[0]);
        leave_signals_to_program();
        close(ends[0]);
        write_all(ends[1], text);
        if (pager != -1 && wait_for(pager) != 127) return;  // 127: there is no such program
    }
    fwrite(text.data(), 1, text.size(), stdout);
}
