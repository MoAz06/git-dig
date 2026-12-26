#include "pager.h"

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "git.h"

namespace {

bool fits_on_screen(const std::string& text) {
    winsize size{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) != 0 || size.ws_row == 0) return true;
    int last_lines = 3;  // the summary and the next prompt
    return std::count(text.begin(), text.end(), '\n') + last_lines <= size.ws_row;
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
        setenv("LESS", "FRX", 0);  // the same defaults as git: colors, and no clearing of the screen
        setenv("LV", "-c", 0);
        FILE* pager = popen(command.c_str(), "w");
        signal(SIGPIPE, SIG_IGN);  // it may be closed before it has read everything
        signal(SIGINT, SIG_IGN);   // Ctrl-C is for the pager
        if (pager) fwrite(text.data(), 1, text.size(), pager);
        int status = pager ? pclose(pager) : -1;
        if (pager && !(WIFEXITED(status) && WEXITSTATUS(status) == 127)) return;  // 127: there is no such program
    }
    fwrite(text.data(), 1, text.size(), stdout);
}
