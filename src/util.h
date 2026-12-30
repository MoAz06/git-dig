#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

[[noreturn]] void die(const std::string& message);

// A remark on stderr that is not an error. With --quiet these are left out.
extern bool quiet;
void note(const std::string& message);

// The free memory in bytes, 0 if unknown. The tests pretend that there is less than there is.
uint64_t memory_left();

using Sha = std::array<uint8_t, 20>;

bool parse_sha(std::string_view hex, Sha& sha);  // false unless it is 40 hex digits
std::string to_hex(const Sha& sha);

struct ShaHash {
    size_t operator()(const Sha& sha) const {
        size_t hash;
        memcpy(&hash, sha.data(), sizeof hash);  // a sha is random enough as it is
        return hash;
    }
};

bool read_file(const std::string& path, std::string& contents);  // false if it cannot be read

// A read-only file in memory.
struct MappedFile {
    MappedFile() = default;
    MappedFile(MappedFile&& other) noexcept : data(std::exchange(other.data, nullptr)), size(std::exchange(other.size, 0)) {}
    MappedFile& operator=(MappedFile&& other) noexcept {
        std::swap(data, other.data);
        std::swap(size, other.size);
        return *this;
    }
    ~MappedFile() { close(); }

    bool open(const std::string& path);  // false if the file cannot be opened
    void close();

    const uint8_t* data = nullptr;
    size_t size = 0;
};

// Writes a file under a temporary name and gives it its real name once it is complete,
// so nobody ever sees half a file.
class FileWriter {
public:
    explicit FileWriter(const std::string& path);

    void write(const void* data, size_t size);
    void pad_to(uint64_t position);  // with zero bytes
    void write_at_start(const void* data, size_t size);  // over what is there, only as the last write
    void finish();

private:
    [[noreturn]] void fail();

    std::string path_;
    std::string temporary_;
    FILE* file_ = nullptr;
    uint64_t position_ = 0;
};

// Reads bytes and varints, and stops the program instead of running past the end.
class ByteReader {
public:
    ByteReader(const uint8_t* begin, const uint8_t* end, const char* error) : p_(begin), end_(end), error_(error) {}

    bool done() const { return p_ == end_; }
    const uint8_t* position() const { return p_; }

    const uint8_t* take(size_t n) {
        if (n > size_t(end_ - p_)) die(error_);
        p_ += n;
        return p_ - n;
    }

    uint8_t byte() { return *take(1); }

    template <class T>
    T read() {
        T value;
        memcpy(&value, take(sizeof value), sizeof value);
        return value;
    }

    uint64_t varint() {
        uint64_t value = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            uint8_t next = byte();
            value |= uint64_t(next & 127) << shift;
            if (next < 128) return value;
        }
        die(error_);
    }

private:
    const uint8_t* p_;
    const uint8_t* end_;
    const char* error_;
};

inline double seconds_now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// Calls work(0) .. work(threads - 1), each on its own thread.
template <class Work>
void run_parallel(int threads, Work work) {
    auto guarded = [&](int i) {
        try {
            work(i);
        } catch (const std::bad_alloc&) {
            die("out of memory");
        } catch (const std::exception& e) {
            die(e.what());
        }
    };
    std::vector<std::thread> pool;
    for (int i = 1; i < threads; i++) pool.emplace_back(guarded, i);
    guarded(0);
    for (auto& t : pool) t.join();
}
