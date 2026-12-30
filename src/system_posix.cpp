#if !defined(_WIN32)

#include "system.h"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fnmatch.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach/mach.h>
#endif

#include "util.h"

extern char** environ;

void open_pipe(int (&ends)[2]) {
    if (pipe(ends) != 0) die("cannot create a pipe");
    for (int end : ends) fcntl(end, F_SETFD, FD_CLOEXEC);
}

void write_all(int fd, const std::string& data) {
    // Without this SIGPIPE would kill us when the program stops reading.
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

pid_t start_program(const std::vector<std::string>& command, int in, int out, bool quiet, const char* variable) {
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    if (in >= 0) posix_spawn_file_actions_adddup2(&actions, in, STDIN_FILENO);
    if (out >= 0) posix_spawn_file_actions_adddup2(&actions, out, STDOUT_FILENO);
    if (quiet) posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    std::vector<char*> argv;
    for (const std::string& argument : command) argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);

    // Ours goes first, so it wins from a value that is set already.
    std::vector<char*> variables;
    if (variable) variables.push_back(const_cast<char*>(variable));
    for (char** old = environ; *old; old++) variables.push_back(*old);
    variables.push_back(nullptr);

    pid_t pid = -1;
    bool started = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), variables.data()) == 0;
    posix_spawn_file_actions_destroy(&actions);
    return started ? pid : -1;
}

int wait_for(pid_t pid) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}

void leave_signals_to_program() {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, SIG_IGN);
}

bool map_file(const std::string& path, const uint8_t*& data, size_t& size) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        close(fd);
        return false;
    }
    data = nullptr;
    size = info.st_size;
    if (size > 0) {  // an empty file cannot be mapped
        void* p = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) die("cannot map " + path);
        data = static_cast<const uint8_t*>(p);
    }
    close(fd);
    return true;
}

void unmap_file(const uint8_t* data, size_t size) { munmap(const_cast<uint8_t*>(data), size); }

void do_not_read_ahead(const uint8_t* data, size_t size) { madvise(const_cast<uint8_t*>(data), size, MADV_RANDOM); }

int open_scratch_file(const std::string& path) {
    int fd = open(path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    if (fd >= 0) unlink(path.c_str());  // it stays until it is closed
    return fd;
}

bool write_at(int fd, const void* data, size_t size, uint64_t offset) {
    auto bytes = static_cast<const char*>(data);
    for (size_t done = 0; done < size;) {
        ssize_t n = pwrite(fd, bytes + done, size - done, offset + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        done += n;
    }
    return true;
}

bool read_at(int fd, void* data, size_t size, uint64_t offset) {
    auto bytes = static_cast<char*>(data);
    for (size_t done = 0; done < size;) {
        ssize_t n = pread(fd, bytes + done, size - done, offset + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        done += n;
    }
    return true;
}

void close_scratch_file(int fd) { close(fd); }

bool flush_to_disk(FILE* file) { return fflush(file) == 0 && fsync(fileno(file)) == 0; }

bool replace_file(const std::string& from, const std::string& to) { return rename(from.c_str(), to.c_str()) == 0; }

int lock_file(const std::string& path) {
    int fd = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0666);
    return fd >= 0 && flock(fd, LOCK_EX) == 0 ? fd : -1;
}

void unlock_file(int fd) { close(fd); }

uint64_t free_memory() {
#if defined(__APPLE__)
    vm_statistics64 pages;
    mach_msg_type_number_t size = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, host_info64_t(&pages), &size) != KERN_SUCCESS) return 0;
    return (uint64_t(pages.free_count) + pages.inactive_count) * vm_kernel_page_size;
#else
    std::string info;
    if (!read_file("/proc/meminfo", info)) return 0;
    size_t line = info.find("MemAvailable:");
    return line == info.npos ? 0 : strtoull(info.c_str() + line + strlen("MemAvailable:"), nullptr, 10) * 1024;
#endif
}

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
    return error ? "" : path;
}

std::string find_shell() { return "/bin/sh"; }

pid_t start_in_shell(const std::string& command, int in) { return start_program({find_shell(), "-c", command}, in); }

std::string how_to_install_fzf() {
#if defined(__APPLE__)
    return "install it with: brew install fzf";
#else
    constexpr const char* kInstallers[][2] = {{"/usr/bin/pacman", "sudo pacman -S fzf"},
                                              {"/usr/bin/dnf", "sudo dnf install fzf"},
                                              {"/usr/bin/apt", "sudo apt install fzf"}};
    for (const auto& [program, command] : kInstallers)
        if (access(program, X_OK) == 0) return std::string("install it with: ") + command;
    return "see https://github.com/junegunn/fzf";
#endif
}

void set_up_terminal() {}
void restore_terminal() {}

bool is_terminal(FILE* file) { return isatty(fileno(file)); }

int terminal_rows() {
    winsize size{};
    return ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 ? size.ws_row : 0;
}

bool matches_glob(const std::string& pattern, const std::string& path) { return fnmatch(pattern.c_str(), path.c_str(), 0) == 0; }

void sleep_forever() {
    for (;;) pause();
}

ssize_t read_until(char delimiter, char** line, size_t* capacity, FILE* in) { return getdelim(line, capacity, delimiter, in); }

void set_variable(const char* name, const std::string& value, bool overwrite) { setenv(name, value.c_str(), overwrite); }

#endif
