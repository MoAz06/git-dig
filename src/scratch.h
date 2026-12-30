#pragma once

#include <cstdint>
#include <mutex>
#include <string>

// A file for what does not have to stay in memory while an index is built. It is made at the first
// use, so a small update never has one, and it is gone when the program stops.
class ScratchFile {
public:
    struct Piece {
        uint64_t offset;
        uint64_t size;
    };

    explicit ScratchFile(std::string path) : path_(std::move(path)) {}
    ~ScratchFile();
    ScratchFile(const ScratchFile&) = delete;
    ScratchFile& operator=(const ScratchFile&) = delete;

    Piece put(const void* data, uint64_t size);  // any thread can call this
    void get(Piece piece, void* data) const;

private:
    std::string path_;
    std::mutex mutex_;
    int fd_ = -1;
    uint64_t end_ = 0;
};
