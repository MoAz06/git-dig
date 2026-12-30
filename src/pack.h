#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "util.h"

struct libdeflate_decompressor;

// An object the caller wants out of a pack.
struct WantedObject {
    uint32_t position;  // in the sorted list of shas, see Pack::find
    uint32_t tag;       // handed back together with the contents
};

// What has to be unpacked to get the wanted objects. A delta can only be unpacked after the
// object it builds on, so the objects form trees with the ones that are stored whole as roots.
struct UnpackPlan {
    static constexpr uint32_t kNone = UINT32_MAX;

    struct Node {
        uint64_t offset;       // where the object starts in the pack
        uint32_t header_size;  // bytes before the zlib stream
        uint32_t size;         // unpacked size, for a delta the size of the delta
        uint32_t base;         // kNone if the object is stored whole
        uint32_t tag;          // kNone if it is only needed to unpack other objects
    };

    std::vector<Node> nodes;
    std::vector<uint32_t> roots;  // most work first
    // The deltas on top of node i are children[first_child[i] .. first_child[i + 1]], most work last.
    std::vector<uint32_t> first_child;
    std::vector<uint32_t> children;
};

// A git packfile. Only the parts that are asked for get read.
class Pack {
public:
    static constexpr uint32_t kNone = UINT32_MAX;

    // Null if the pack cannot be opened or has a format we do not read.
    static std::unique_ptr<Pack> open(const std::string& idx_file);

    uint32_t find(const Sha& sha) const;  // kNone if it is not in this pack
    UnpackPlan plan(const std::vector<WantedObject>& wanted) const;
    void will_jump_around() const;  // call this before the objects of a plan are unpacked

private:
    friend class DeltaWalker;

    Pack() = default;
    uint64_t offset_of(uint32_t position) const;
    UnpackPlan::Node read_header(uint64_t offset, uint64_t& base_offset) const;

    MappedFile idx_;
    MappedFile pack_;
    uint32_t count_ = 0;
    const uint8_t* shas_ = nullptr;
};

// Growable buffer that skips the zero fill of std::vector.
struct Buffer {
    std::unique_ptr<uint8_t[]> data;
    size_t size = 0;
    size_t capacity = 0;

    void resize(size_t n);  // does not keep the old contents
};

// Unpacks a tree of the plan depth first, so every object is unpacked exactly once. An object is kept
// until its last child is there. That child has most of the tree below it, so there are never many.
class DeltaWalker {
public:
    using Visit = std::function<void(uint32_t tag, const uint8_t* data, size_t size)>;

    DeltaWalker(const Pack& pack, const UnpackPlan& plan);
    ~DeltaWalker();
    DeltaWalker(const DeltaWalker&) = delete;
    DeltaWalker& operator=(const DeltaWalker&) = delete;

    // Calls visit for every wanted object in the tree below this root.
    void walk(uint32_t root, const Visit& visit);

private:
    struct Level {
        uint32_t node = 0;
        uint32_t next_child = 0;
        Buffer content;
    };

    Level& enter(size_t depth, uint32_t node);
    void release(Buffer& content);
    void inflate(uint32_t node, Buffer& out);
    void apply_delta(const Buffer& base, Buffer& out);

    const Pack& pack_;
    const UnpackPlan& plan_;
    libdeflate_decompressor* decompressor_;
    Buffer delta_;
    std::deque<Level> levels_;  // deque, because growing it keeps references valid
    std::vector<Buffer> spare_;  // released, to use again
};
