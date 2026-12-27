#include "git.h"

#include <cstdlib>
#include <mutex>
#include <unistd.h>

#include "system.h"

namespace {

std::vector<std::string> read_lines(FILE* in) {
    std::vector<std::string> lines;
    char* line = nullptr;
    size_t capacity = 0;
    for (ssize_t length; (length = read_until('\n', &line, &capacity, in)) > 0;) {
        if (line[length - 1] == '\n') length--;
        lines.emplace_back(line, length);
    }
    free(line);
    return lines;
}

std::vector<Sha> read_commits(FILE* in) {
    std::vector<Sha> commits;
    for (const std::string& line : read_lines(in)) {
        Sha sha;
        if (!parse_sha(line, sha)) die("unexpected output from git rev-list");
        commits.push_back(sha);
    }
    return commits;
}

}  // namespace

Git::Git(const std::vector<std::string>& arguments, std::string input, int flags) {
    // One at a time. Otherwise a git that another thread starts can inherit a pipe that is not marked yet,
    // and as long as that one runs, this one never sees the end of its input.
    static std::mutex starting;
    std::unique_lock lock(starting);
    int to_git[2], from_git[2];
    open_pipe(to_git);
    open_pipe(from_git);

    std::vector<std::string> command = {"git"};
    command.insert(command.end(), arguments.begin(), arguments.end());
    pid_ = start_program(command, to_git[0], from_git[1], flags & kQuiet, flags & kNoFetch ? "GIT_NO_LAZY_FETCH=1" : nullptr);
    if (pid_ == -1) die("cannot run git, is it installed?");
    lock.unlock();

    close(to_git[0]);
    close(from_git[1]);
    out_ = fdopen(from_git[0], "rb");

    // Writing happens on its own thread, so a full pipe in one direction cannot block the other.
    if (input.empty()) {
        close(to_git[1]);
    } else {
        writer_ = std::thread(write_all, to_git[1], std::move(input));
    }
}

Git::~Git() { wait(); }

int Git::wait() {
    if (pid_ == -1) return 0;
    fclose(out_);
    if (writer_.joinable()) writer_.join();
    return wait_for(std::exchange(pid_, -1));
}

Repository find_repository(bool all) {
    Git git({"rev-parse", "--git-common-dir", "--git-path", "objects", "--git-path", "shallow", "--show-prefix", "HEAD"},
            {}, Git::kQuiet);
    std::vector<std::string> lines = read_lines(git.out());
    bool ok = git.wait() == 0;

    // Without commits git still prints the first four lines, outside a repository nothing.
    if (lines.size() < 5) die("git finds no repository here, try git status");
    Repository repo{lines[0], lines[1], lines[2], lines[3], {}};
    if (ok && lines[4].size() == 64) die("SHA-256 repositories are not supported yet");
    Sha head;
    if (!ok || !parse_sha(lines[4], head)) die("this repository has no commits yet");
    repo.starts = {head};
    if (all) {
        // In the order in which git log --all starts with them. That matters for commits with the same date.
        Git refs({"rev-list", "--all", "--no-walk=unsorted"});
        repo.starts = read_commits(refs.out());
        if (refs.wait() != 0 || repo.starts.empty()) die("git cannot list the branches");
    }
    return repo;
}

std::vector<Sha> list_commits(const std::vector<Sha>& starts, const std::vector<Sha>& known) {
    std::string request;
    for (const Sha& sha : starts) request += to_hex(sha) + '\n';
    for (const Sha& sha : known) request += '^' + to_hex(sha) + '\n';

    // A known commit can be gone, for example after a rebase and a git gc. Git may skip that one.
    Git git({"rev-list", "--ignore-missing", "--stdin"}, request);
    std::vector<Sha> commits = read_commits(git.out());
    if (git.wait() != 0) die("git rev-list failed");
    return commits;
}
