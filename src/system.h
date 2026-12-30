#pragma once

// What works differently on Windows. Linux and macOS are in system_posix.cpp, Windows is in system_windows.cpp.

#include <cstdint>
#include <cstdio>
#include <string>
#include <sys/types.h>
#include <vector>

// A pipe that the programs we start do not inherit.
void open_pipe(int (&ends)[2]);

// Writes to a pipe and closes it. The program that reads it may stop early, that is not a mistake.
void write_all(int fd, const std::string& data);

// Starts a program that is on the PATH. It gets these files as its input and output, or ours for -1.
// `variable` is one like NAME=value that is only for this program. Returns -1 if it cannot be started.
pid_t start_program(const std::vector<std::string>& command, int in = -1, int out = -1, bool quiet = false,
                    const char* variable = nullptr);

// The exit status of a program, or 128 if it was killed.
int wait_for(pid_t pid);

// From now on Ctrl-C is for the program that we started, and it may stop reading before we have written everything.
void leave_signals_to_program();

// A read-only file in memory. Returns false if it cannot be opened, dies if it cannot be mapped.
bool map_file(const std::string& path, const uint8_t*& data, size_t& size);
void unmap_file(const uint8_t* data, size_t size);

// Says that we jump around in this file. Otherwise the system also reads what comes after every jump, up to
// 8 MB on WSL.
void do_not_read_ahead(const uint8_t* data, size_t size);

// A file that is gone as soon as it is closed or the program stops. -1 if it cannot be made. Several threads
// can use it at the same time, each at an offset of its own.
int open_scratch_file(const std::string& path);
bool write_at(int fd, const void* data, size_t size, uint64_t offset);
bool read_at(int fd, void* data, size_t size, uint64_t offset);
void close_scratch_file(int fd);

bool flush_to_disk(FILE* file);
bool replace_file(const std::string& from, const std::string& to);

// Waits until no other process holds the lock. Closing the file gives it back. -1 if it cannot be locked.
int lock_file(const std::string& path);
void unlock_file(int fd);

// The memory that programs can still get, in bytes. 0 if the system does not say.
uint64_t free_memory();

// The file this program was started from, empty if the system does not say.
std::string own_path();

// The sh that runs commands for the pager and for fzf, empty if there is none.
std::string find_shell();

// Lets it run this command, with a file as its input. Returns the same as start_program.
pid_t start_in_shell(const std::string& command, int in);

// How to get fzf on this system.
std::string how_to_install_fzf();

// Call this once at the start, and the other one before leaving without exit().
void set_up_terminal();
void restore_terminal();

bool is_terminal(FILE* file);
int terminal_rows();  // 0 if there is no screen to scroll off

// Does the path match a pattern such as *.c? A star also stands for slashes.
bool matches_glob(const std::string& pattern, const std::string& path);

[[noreturn]] void sleep_forever();

// These two are getdelim and setenv, which Windows does not have.
ssize_t read_until(char delimiter, char** line, size_t* capacity, FILE* in);
void set_variable(const char* name, const std::string& value, bool overwrite = true);
