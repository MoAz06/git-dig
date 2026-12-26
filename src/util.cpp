#include "util.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

void die(const std::string& message) {
    // Threads can fail at the same moment, all for the same reason. The first one gets to say it.
    static std::atomic_flag failed;
    if (failed.test_and_set()) for (;;) pause();

    fprintf(stderr, "git-dig: %s\n", message.c_str());
    _Exit(2);  // not exit(), other threads may still be running
}

bool quiet = false;

void note(const std::string& message) {
    if (!quiet) fprintf(stderr, "git-dig: %s\n", message.c_str());
}

bool parse_sha(std::string_view hex, Sha& sha) {
    if (hex.size() != 40) return false;
    for (int i = 0; i < 40; i++) {
        char c = hex[i];
        int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (digit < 0) return false;
        sha[i / 2] = i % 2 ? sha[i / 2] | digit : digit << 4;
    }
    return true;
}

std::string to_hex(const Sha& sha) {
    static const char digits[] = "0123456789abcdef";
    std::string hex;
    for (uint8_t byte : sha) {
        hex += digits[byte >> 4];
        hex += digits[byte & 15];
    }
    return hex;
}

bool read_file(const std::string& path, std::string& contents) {
    FILE* file = fopen(path.c_str(), "rb");
    if (!file) return false;

    contents.clear();
    char buffer[1 << 16];
    for (size_t n; (n = fread(buffer, 1, sizeof buffer, file)) > 0;) contents.append(buffer, n);
    bool ok = !ferror(file);
    fclose(file);
    return ok;
}

bool MappedFile::open(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        close(fd);
        return false;
    }
    size = info.st_size;
    if (size > 0) {  // an empty file cannot be mapped
        void* p = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) die("cannot map " + path);
        data = static_cast<const uint8_t*>(p);
    }
    close(fd);
    return true;
}

FileWriter::FileWriter(const std::string& path) : path_(path), temporary_(path + ".tmp") {
    file_ = fopen(temporary_.c_str(), "wb");
    if (!file_) die("cannot write " + temporary_);
}

void FileWriter::write(const void* data, size_t size) {
    if (size && fwrite(data, 1, size, file_) != size) fail();
    position_ += size;
}

void FileWriter::pad_to(uint64_t position) {
    static const char zeros[64] = {};
    while (position_ < position) write(zeros, std::min<uint64_t>(position - position_, sizeof zeros));
}

void FileWriter::finish() {
    // Without the fsync a power cut could leave a file that has its name but not its contents.
    bool ok = fflush(file_) == 0 && fsync(fileno(file_)) == 0;
    ok = fclose(file_) == 0 && ok;
    if (!ok || rename(temporary_.c_str(), path_.c_str()) != 0) fail();
}

void FileWriter::fail() {
    remove(temporary_.c_str());
    die("cannot write " + path_ + ", is the disk full?");
}
