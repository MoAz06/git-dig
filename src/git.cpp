#include "git.h"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace {

// A pipe that the programs we start do not inherit.
void open_pipe(int (&ends)[2]) {
    if (pipe(ends) != 0) die("cannot create a pipe");
    for (int end : ends) fcntl(end, F_SETFD, FD_CLOEXEC);
}

void write_all(int fd, const std::string& data) {
    // Git may stop before it has read everything. That should not kill us with SIGPIPE.
#if defined(F_SETNOSIGPIPE)
    fcntl(fd, F_SETNOSIGPIPE, 1);  // macOS sends the signal to the process, not to this thread
#endif
    sigset_t pipe_signal;
    sigemptyset(&pipe_signal);
    sigaddset(&pipe_signal, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_signal, nullptr);

    for (size_t done = 0; done < data.size();) {
        ssize_t n = write(fd, data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) break;
        done += n;
    }
    close(fd);
}

std::vector<std::string> read_lines(FILE* in) {
    std::vector<std::string> lines;
    char* line = nullptr;
    size_t capacity = 0;
    for (ssize_t length; (length = getline(&line, &capacity, in)) > 0;) {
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

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, to_git[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, from_git[1], STDOUT_FILENO);
    if (flags & kQuiet) posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    std::vector<char*> argv = {const_cast<char*>("git")};
    for (auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);

    // Ours goes first, so it wins from a value that is set already.
    char no_fetch[] = "GIT_NO_LAZY_FETCH=1";
    std::vector<char*> variables;
    if (flags & kNoFetch) variables.push_back(no_fetch);
    for (char** variable = environ; *variable; variable++) variables.push_back(*variable);
    variables.push_back(nullptr);

    if (posix_spawnp(&pid_, "git", &actions, nullptr, argv.data(), variables.data()) != 0)
        die("cannot run git, is it installed?");
    lock.unlock();
    posix_spawn_file_actions_destroy(&actions);

    close(to_git[0]);
    close(from_git[1]);
    out_ = fdopen(from_git[0], "r");

    // Writing happens on its own thread, so a full pipe in one direction cannot block the other.
    if (input.empty()) {
        close(to_git[1]);
    } else {
        writer_ = std::thread(write_all, to_git[1], std::move(input));
    }
}

Git::~Git() { wait(); }

int Git::wait() {
    if (pid_ < 0) return 0;
    fclose(out_);
    if (writer_.joinable()) writer_.join();

    int status = 0;
    while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
    pid_ = -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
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
