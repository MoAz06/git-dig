#if defined(_WIN32)

// The manifest in git-dig.rc makes the code page of this program UTF-8, so the A functions take UTF-8.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "system.h"

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <string_view>
#include <sys/stat.h>

#include "util.h"

// The shell of Windows leaves a * alone. Without this the C library would put file names in its place.
extern "C" {
int _dowildcard = 0;
}

namespace {

// Another program can hold on to a file for a moment, a virus scanner for example.
constexpr int kTries = 200;
constexpr int kMillisecondsBetweenTries = 10;

// Windows reads and writes less than 4 GB in one call.
constexpr size_t kMostAtOnce = 1 << 30;

HANDLE handle_of(int fd) { return reinterpret_cast<HANDLE>(_get_osfhandle(fd)); }

OVERLAPPED place_in_file(uint64_t offset) {
    OVERLAPPED place{};
    place.Offset = DWORD(offset);
    place.OffsetHigh = DWORD(offset >> 32);
    return place;
}

// Finds a program on the PATH. CreateProcess would try the current folder first, and
// that may be a repository with a git.exe of somebody else in it.
std::string find_program(const std::string& name) {
    if (name.find_first_of("\\/") != name.npos) return name;
    const char* path = getenv("PATH");
    for (std::string_view rest = path ? path : ""; !rest.empty();) {
        size_t length = std::min(rest.find(';'), rest.size());
        std::string folder(rest.substr(0, length));
        rest.remove_prefix(std::min(length + 1, rest.size()));
        std::erase(folder, '"');
        bool absolute = folder.size() > 2 && (folder[1] == ':' || folder.starts_with("\\\\"));
        if (!absolute) continue;
        std::string program = folder + '\\' + name + ".exe";
        DWORD attributes = GetFileAttributesA(program.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY)) return program;
    }
    return "";
}

// Windows gives a program one string, that it splits by these rules: a quote needs a backslash,
// and so does every backslash right before a quote.
void append_argument(std::string& line, const std::string& argument) {
    line += line.empty() ? "\"" : " \"";
    size_t backslashes = 0;
    for (char c : argument) {
        if (c == '"') line.append(backslashes + 1, '\\');
        backslashes = c == '\\' ? backslashes + 1 : 0;
        line += c;
    }
    line.append(backslashes, '\\');
    line += '"';
}

// In Git Bash the terminal is a pipe with a name like \msys-1888ae32e00d56aa-pty0-to-master.
bool is_git_bash(HANDLE handle) {
    if (GetFileType(handle) != FILE_TYPE_PIPE) return false;
    alignas(FILE_NAME_INFO) char buffer[sizeof(FILE_NAME_INFO) + MAX_PATH * sizeof(wchar_t)] = {};
    if (!GetFileInformationByHandleEx(handle, FileNameInfo, buffer, sizeof buffer)) return false;
    auto info = reinterpret_cast<const FILE_NAME_INFO*>(buffer);
    std::wstring_view name(info->FileName, info->FileNameLength / sizeof(wchar_t));
    return (name.starts_with(L"\\msys-") || name.starts_with(L"\\cygwin-")) && name.find(L"-pty") != name.npos;
}

struct Terminal {
    UINT code_page = 0;  // 0 if we did not change it
    HANDLE screen = nullptr;
    DWORD mode = 0;
} terminal_before;

}  // namespace

void open_pipe(int (&ends)[2]) {
    if (_pipe(ends, 1 << 16, _O_BINARY | _O_NOINHERIT) != 0) die("cannot create a pipe");
}

void write_all(int fd, const std::string& data) {
    for (size_t done = 0; done < data.size();) {
        int n = _write(fd, data.data() + done, std::min<size_t>(data.size() - done, 1 << 16));
        if (n <= 0) break;
        done += n;
    }
    _close(fd);
}

pid_t start_program(const std::vector<std::string>& command, int in, int out, bool quiet, const char* variable) {
    std::string program = find_program(command[0]), line;
    if (program.empty()) return -1;
    for (const std::string& argument : command) append_argument(line, argument);

    SECURITY_ATTRIBUTES inherited{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE nowhere = INVALID_HANDLE_VALUE;
    if (quiet) nowhere = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherited, OPEN_EXISTING, 0, nullptr);
    for (int fd : {in, out})
        if (fd >= 0) SetHandleInformation(handle_of(fd), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

    STARTUPINFOA start{};
    start.cb = sizeof start;
    start.dwFlags = STARTF_USESTDHANDLES;
    start.hStdInput = in >= 0 ? handle_of(in) : GetStdHandle(STD_INPUT_HANDLE);
    start.hStdOutput = out >= 0 ? handle_of(out) : GetStdHandle(STD_OUTPUT_HANDLE);
    start.hStdError = quiet ? nowhere : GetStdHandle(STD_ERROR_HANDLE);

    // The program gets our variables. So this one is there for a moment, and then it is as it was.
    std::string name(variable ? variable : "");
    name.resize(name.find('=') == name.npos ? 0 : name.find('='));
    const char* old_value = getenv(name.c_str());
    if (variable) SetEnvironmentVariableA(name.c_str(), variable + name.size() + 1);
    PROCESS_INFORMATION process{};
    bool started = CreateProcessA(program.c_str(), line.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &start, &process);
    if (variable) SetEnvironmentVariableA(name.c_str(), old_value);

    for (int fd : {in, out})
        if (fd >= 0) SetHandleInformation(handle_of(fd), HANDLE_FLAG_INHERIT, 0);
    if (quiet) CloseHandle(nowhere);
    if (!started) return -1;
    CloseHandle(process.hThread);
    return reinterpret_cast<pid_t>(process.hProcess);
}

int wait_for(pid_t pid) {
    HANDLE process = reinterpret_cast<HANDLE>(pid);
    DWORD status = 128;
    WaitForSingleObject(process, INFINITE);
    GetExitCodeProcess(process, &status);
    CloseHandle(process);
    return status > 255 ? 128 : int(status);  // a crash gives a number like 0xc0000005
}

void leave_signals_to_program() { signal(SIGINT, SIG_IGN); }

bool map_file(const std::string& path, const uint8_t*& data, size_t& size) {
    HANDLE file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER length;
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileSizeEx(file, &length)) {
        CloseHandle(file);
        return false;
    }
    data = nullptr;
    size = length.QuadPart;
    if (size > 0) {  // an empty file cannot be mapped
        HANDLE mapping = CreateFileMappingA(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (mapping) data = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
        if (!data) die("cannot map " + path);
        CloseHandle(mapping);
    }
    CloseHandle(file);
    return true;
}

void unmap_file(const uint8_t* data, size_t) { UnmapViewOfFile(data); }

void do_not_read_ahead(const uint8_t*, size_t) {}  // Windows reads little ahead in a mapped file

int open_scratch_file(const std::string& path) {
    HANDLE file = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    return file == INVALID_HANDLE_VALUE ? -1 : _open_osfhandle(reinterpret_cast<intptr_t>(file), _O_RDWR | _O_BINARY);
}

bool write_at(int fd, const void* data, size_t size, uint64_t offset) {
    auto bytes = static_cast<const char*>(data);
    for (size_t done = 0; done < size;) {
        OVERLAPPED place = place_in_file(offset + done);
        DWORD n = 0;
        if (!WriteFile(handle_of(fd), bytes + done, DWORD(std::min(size - done, kMostAtOnce)), &n, &place) || n == 0) return false;
        done += n;
    }
    return true;
}

bool read_at(int fd, void* data, size_t size, uint64_t offset) {
    auto bytes = static_cast<char*>(data);
    for (size_t done = 0; done < size;) {
        OVERLAPPED place = place_in_file(offset + done);
        DWORD n = 0;
        if (!ReadFile(handle_of(fd), bytes + done, DWORD(std::min(size - done, kMostAtOnce)), &n, &place) || n == 0) return false;
        done += n;
    }
    return true;
}

void close_scratch_file(int fd) { _close(fd); }

bool flush_to_disk(FILE* file) { return fflush(file) == 0 && _commit(_fileno(file)) == 0; }

bool replace_file(const std::string& from, const std::string& to) {
    // This fails as long as somebody has the old file open.
    for (int i = 0; i < kTries; i++) {
        if (MoveFileExA(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
        DWORD error = GetLastError();
        if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION) return false;
        Sleep(kMillisecondsBetweenTries);
    }
    return false;
}

int lock_file(const std::string& path) {
    int fd = _sopen(path.c_str(), _O_CREAT | _O_RDWR | _O_BINARY | _O_NOINHERIT, _SH_DENYNO, _S_IREAD | _S_IWRITE);
    if (fd < 0) return -1;
    OVERLAPPED whole_file{};
    return LockFileEx(handle_of(fd), LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &whole_file) ? fd : -1;
}

void unlock_file(int fd) {
    OVERLAPPED whole_file{};
    UnlockFileEx(handle_of(fd), 0, 1, 0, &whole_file);
    _close(fd);
}

uint64_t free_memory() {
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof memory;
    return GlobalMemoryStatusEx(&memory) ? memory.ullAvailPhys : 0;
}

std::string own_path() {
    std::string path(32768, '\0');
    path.resize(GetModuleFileNameA(nullptr, path.data(), path.size()));
    return path;
}

std::string find_shell() {
    // Git for Windows brings its own, in the folder usr\bin next to mingw64\libexec\git-core.
    int ends[2];
    open_pipe(ends);
    pid_t git = start_program({"git", "--exec-path"}, -1, ends[1], true);
    _close(ends[1]);
    char line[4096] = "";
    int length = 0;
    for (int n; (n = _read(ends[0], line + length, sizeof line - 1 - length)) > 0;) length += n;
    _close(ends[0]);
    if (git == -1 || wait_for(git) != 0) return "";

    std::string folder(line, strcspn(line, "\r\n"));
    folder += "/../../../usr/bin";
    char full[MAX_PATH * 4];
    if (!GetFullPathNameA(folder.c_str(), sizeof full, full, nullptr)) return "";
    std::string shell = std::string(full) + "\\sh.exe";
    if (GetFileAttributesA(shell.c_str()) == INVALID_FILE_ATTRIBUTES) return "";

    // What git sets for the programs it starts. The pager is in the same folder as the shell.
    // fzf empties TERM if it is cygwin, and then less does not start.
    const char* terminal = getenv("TERM");
    if (!terminal || !*terminal) set_variable("TERM", "xterm-256color");
    set_variable("MSYS2_ARG_CONV_EXCL", "*");  // or the shell makes a path in C:\ of a string like /api
    const char* path = getenv("PATH");
    set_variable("PATH", std::string(full) + ';' + (path ? path : ""));
    return shell;
}

pid_t start_in_shell(const std::string& command, int in) {
    // Unlike other programs this shell takes every \\ for one backslash.
    std::string escaped;
    for (char c : command) escaped.append(c == '\\' ? 2 : 1, c);
    std::string shell = find_shell();
    return shell.empty() ? -1 : start_program({shell, "-c", escaped}, in);
}

std::string how_to_install_fzf() { return "install it with: winget install fzf"; }

void set_up_terminal() {
    // A \n stays a \n, as it does in what git prints.
    for (FILE* file : {stdout, stderr}) _setmode(_fileno(file), _O_BINARY);

    HANDLE screen = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;
    if (!GetConsoleMode(screen, &mode)) {
        screen = GetStdHandle(STD_ERROR_HANDLE);
        if (!GetConsoleMode(screen, &mode)) return;
    }
    // Older terminals need to hear that there will be escape codes for colors, and that the text is UTF-8.
    terminal_before = {GetConsoleOutputCP(), screen, mode};
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleMode(screen, mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    atexit(restore_terminal);
    // Also after Ctrl-C.
    SetConsoleCtrlHandler([](DWORD) -> BOOL { restore_terminal(); return FALSE; }, TRUE);
}

void restore_terminal() {
    if (terminal_before.code_page == 0) return;
    SetConsoleOutputCP(terminal_before.code_page);
    SetConsoleMode(terminal_before.screen, terminal_before.mode);
}

bool is_terminal(FILE* file) {
    // Not _isatty, which also says yes to NUL.
    HANDLE handle = handle_of(_fileno(file));
    DWORD mode;
    return GetConsoleMode(handle, &mode) || is_git_bash(handle);
}

int terminal_rows() {
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) return info.srWindow.Bottom - info.srWindow.Top + 1;
    return 1;  // Git Bash does not tell us, so let the pager find out
}

// Knows *, ?, [a-z] and [!a-z]. A backslash is never there, in a path it became a slash.
bool matches_glob(const std::string& pattern, const std::string& path) {
    // The position after the set that starts at `at`, 0 if it is not closed. Sets `match` if c is in it.
    auto match_set = [&](size_t at, char c, bool& match) -> size_t {
        bool inverted = ++at < pattern.size() && (pattern[at] == '!' || pattern[at] == '^');
        if (inverted) at++;
        bool found = false;
        for (size_t first = at; at < pattern.size() && (pattern[at] != ']' || at == first); at++) {
            uint8_t low = pattern[at], high = low;
            if (at + 2 < pattern.size() && pattern[at + 1] == '-' && pattern[at + 2] != ']') high = pattern[at += 2];
            found |= low <= uint8_t(c) && uint8_t(c) <= high;
        }
        match = found != inverted;
        return at < pattern.size() ? at + 1 : 0;
    };

    // After a mismatch the last star takes one character more.
    size_t at = 0, star = pattern.npos, star_end = 0;
    for (size_t i = 0; i < path.size();) {
        size_t next = 0;
        if (at < pattern.size() && pattern[at] == '*') {
            star = at++;
            star_end = i;
            continue;
        }
        if (at < pattern.size()) {
            char c = pattern[at];
            bool match = false;
            if (c == '[' && (next = match_set(at, path[i], match)) != 0) {
                if (!match) next = 0;
            } else if (c == '?' || c == path[i]) {
                next = at + 1;
            }
        }
        if (next) {
            at = next;
            i++;
        } else if (star != pattern.npos) {
            at = star + 1;
            i = ++star_end;
        } else {
            return false;
        }
    }
    while (at < pattern.size() && pattern[at] == '*') at++;
    return at == pattern.size();
}

void sleep_forever() {
    for (;;) Sleep(INFINITE);
}

ssize_t read_until(char delimiter, char** line, size_t* capacity, FILE* in) {
    size_t length = 0;
    for (int c; (c = _getc_nolock(in)) != EOF;) {
        if (length + 2 > *capacity) {
            *capacity = std::max<size_t>(*capacity * 2, 256);
            void* larger = realloc(*line, *capacity);
            if (!larger) die("out of memory");
            *line = static_cast<char*>(larger);
        }
        (*line)[length++] = char(c);
        if (char(c) == delimiter) break;
    }
    if (length == 0) return -1;
    (*line)[length] = '\0';
    return length;
}

void set_variable(const char* name, const std::string& value, bool overwrite) {
    if (overwrite || !getenv(name)) _putenv_s(name, value.c_str());
}

#endif
