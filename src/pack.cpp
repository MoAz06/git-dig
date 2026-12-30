#include "pack.h"

#include <libdeflate.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <unordered_map>

#include "system.h"

namespace {

// Object types as git stores them in the pack.
enum { kOffsetDelta = 6, kRefDelta = 7 };

constexpr uint32_t kIdxMagic = 0xff744f63;
constexpr size_t kIdxFanout = 8;
constexpr size_t kIdxShas = kIdxFanout + 256 * 4;
constexpr size_t kIdxTrailer = 40;
constexpr size_t kPackHeader = 12;
constexpr size_t kPackTrailer = 20;
constexpr uint64_t kCostPerObject = 200;  // rough fixed cost of unpacking an object, in bytes
constexpr char kBadHeader[] = "corrupt object header in pack";

uint32_t read_be32(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

uint64_t read_be64(const uint8_t* p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return __builtin_bswap64(v);
}

}  // namespace

std::unique_ptr<Pack> Pack::open(const std::string& idx_file) {
    std::unique_ptr<Pack> pack(new Pack);
    std::string pack_file = std::filesystem::path(idx_file).replace_extension(".pack").string();
    if (!pack->idx_.open(idx_file) || !pack->pack_.open(pack_file)) return nullptr;

    const MappedFile& idx = pack->idx_;
    const MappedFile& data = pack->pack_;
    if (idx.size < kIdxShas || data.size < kPackHeader + kPackTrailer) return nullptr;
    if (read_be32(idx.data) != kIdxMagic || read_be32(idx.data + 4) != 2) return nullptr;
    uint32_t version = read_be32(data.data + 4);
    if (memcmp(data.data, "PACK", 4) != 0 || (version != 2 && version != 3)) return nullptr;

    pack->count_ = read_be32(idx.data + kIdxShas - 4);
    if (idx.size < kIdxShas + 28ull * pack->count_) return nullptr;  // 20 bytes sha, 4 crc, 4 offset
    pack->shas_ = idx.data + kIdxShas;
    return pack;
}

uint32_t Pack::find(const Sha& sha) const {
    // The fanout table tells where the shas with this first byte are.
    const uint8_t* fanout = idx_.data + kIdxFanout;
    uint32_t high = std::min(read_be32(fanout + 4 * sha[0]), count_);
    uint32_t low = sha[0] ? std::min(read_be32(fanout + 4 * (sha[0] - 1)), high) : 0;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        int order = memcmp(shas_ + 20ull * middle, sha.data(), 20);
        if (order == 0) return middle;
        if (order < 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return kNone;
}

uint64_t Pack::offset_of(uint32_t position) const {
    const uint8_t* offsets = shas_ + 24ull * count_;
    uint64_t offset = read_be32(offsets + 4ull * position);
    // The high bit means the real offset is in the table of 64-bit offsets that follows.
    if (offset >> 31) {
        const uint8_t* large_offsets = offsets + 4ull * count_;
        uint64_t rest = idx_.data + idx_.size - large_offsets;
        uint64_t large = offset & 0x7fffffff;
        if (rest < kIdxTrailer || large >= (rest - kIdxTrailer) / 8) die("corrupt pack index");
        offset = read_be64(large_offsets + 8 * large);
    }
    if (offset < kPackHeader || offset >= pack_.size - kPackTrailer) die("corrupt pack index");
    return offset;
}

// Sets base_offset if the object is a delta.
UnpackPlan::Node Pack::read_header(uint64_t offset, uint64_t& base_offset) const {
    const uint8_t* start = pack_.data + offset;
    ByteReader in(start, pack_.data + pack_.size - kPackTrailer, kBadHeader);

    uint8_t byte = in.byte();
    int type = (byte >> 4) & 7;
    uint64_t size = byte & 15;
    for (int shift = 4; byte & 128; shift += 7) {
        if (shift > 32) die("objects over 4 GB are not supported");
        byte = in.byte();
        size |= uint64_t(byte & 127) << shift;
    }
    if (size >> 32) die("objects over 4 GB are not supported");

    if (type == kOffsetDelta) {
        byte = in.byte();
        uint64_t distance = byte & 127;
        while (byte & 128) {
            if (distance >> 48) die(kBadHeader);
            byte = in.byte();
            distance = ((distance + 1) << 7) | (byte & 127);
        }
        if (distance == 0 || distance > offset - kPackHeader) die(kBadHeader);
        base_offset = offset - distance;
    } else if (type == kRefDelta) {
        Sha sha;
        memcpy(sha.data(), in.take(20), 20);
        uint32_t position = find(sha);
        if (position == kNone) die("delta base is missing from the pack");
        base_offset = offset_of(position);
    }
    return {offset, uint32_t(in.position() - start), uint32_t(size), UnpackPlan::kNone, UnpackPlan::kNone};
}

void Pack::will_jump_around() const {
    // A build needs memory of its own too. If the pack does not fit next to that, most of what the system
    // reads ahead is thrown away before it is used.
    uint64_t available = memory_left();
    if (available > 0 && pack_.size > available / 2) do_not_read_ahead(pack_.data, pack_.size);
}

UnpackPlan Pack::plan(const std::vector<WantedObject>& wanted) const {
    UnpackPlan plan;
    auto& nodes = plan.nodes;
    std::unordered_map<uint64_t, uint32_t> node_at;  // by offset in the pack

    // In the order of the pack, because that is the fastest way to read a large file.
    std::vector<std::pair<uint64_t, uint32_t>> places;  // offset and tag
    places.reserve(wanted.size());
    for (const WantedObject& object : wanted) places.emplace_back(offset_of(object.position), object.tag);
    std::sort(places.begin(), places.end());

    for (auto [offset, tag] : places) {
        // Follow the deltas down to an object that is stored whole, or to one that is in the plan already.
        uint32_t child = kNone;
        while (offset) {
            auto [found, is_new] = node_at.try_emplace(offset, nodes.size());
            uint32_t node = found->second;
            offset = 0;
            if (is_new) nodes.push_back(read_header(found->first, offset));
            if (child == kNone) {
                nodes[node].tag = tag;
            } else {
                nodes[child].base = node;
            }
            child = node;
        }
    }

    plan.first_child.assign(nodes.size() + 1, 0);
    for (auto& node : nodes)
        if (node.base != kNone) plan.first_child[node.base + 1]++;
    for (size_t i = 0; i < nodes.size(); i++) plan.first_child[i + 1] += plan.first_child[i];

    plan.children.resize(plan.first_child[nodes.size()]);
    std::vector<uint32_t> next(plan.first_child.begin(), plan.first_child.end() - 1);
    for (uint32_t i = 0; i < nodes.size(); i++)
        if (nodes[i].base != kNone) plan.children[next[nodes[i].base]++] = i;

    for (uint32_t i = 0; i < nodes.size(); i++)
        if (nodes[i].base == kNone) plan.roots.push_back(i);

    // The work for a node and everything on top of it. In `order` a node comes after its base.
    std::vector<uint32_t> order = plan.roots;
    order.reserve(nodes.size());
    for (size_t i = 0; i < order.size(); i++)
        order.insert(order.end(), plan.children.begin() + plan.first_child[order[i]],
                     plan.children.begin() + plan.first_child[order[i] + 1]);
    std::vector<uint64_t> work(nodes.size());
    for (size_t i = order.size(); i-- > 0;) {
        const UnpackPlan::Node& node = nodes[order[i]];
        work[order[i]] += node.size + kCostPerObject;
        if (node.base != kNone) work[node.base] += work[order[i]];
    }

    // Start the largest trees first, so the threads finish at about the same time.
    std::sort(plan.roots.begin(), plan.roots.end(), [&](uint32_t a, uint32_t b) { return work[a] > work[b]; });
    for (size_t i = 0; i < nodes.size(); i++)
        std::sort(plan.children.begin() + plan.first_child[i], plan.children.begin() + plan.first_child[i + 1],
                  [&](uint32_t a, uint32_t b) { return work[a] < work[b]; });
    return plan;
}

void Buffer::resize(size_t n) {
    if (n > capacity) {
        capacity = n + n / 4;
        data.reset(new uint8_t[capacity]);
    }
    size = n;
}

DeltaWalker::DeltaWalker(const Pack& pack, const UnpackPlan& plan)
    : pack_(pack), plan_(plan), decompressor_(libdeflate_alloc_decompressor()) {}

DeltaWalker::~DeltaWalker() { libdeflate_free_decompressor(decompressor_); }

void DeltaWalker::walk(uint32_t root, const Visit& visit) {
    auto show = [&](const Level& level) {
        uint32_t tag = plan_.nodes[level.node].tag;
        if (tag != UnpackPlan::kNone) visit(tag, level.content.data.get(), level.content.size);
    };

    Level& first = enter(0, root);
    inflate(root, first.content);
    show(first);

    size_t depth = 0;
    while (true) {
        Level& parent = levels_[depth];
        uint32_t end = plan_.first_child[parent.node + 1];
        if (parent.next_child == end) {
            release(parent.content);  // has been done already if there were children
            if (depth == 0) return;
            depth--;
            continue;
        }
        uint32_t child = plan_.children[parent.next_child++];
        Level& level = enter(++depth, child);
        inflate(child, delta_);
        apply_delta(parent.content, level.content);
        if (parent.next_child == end) release(parent.content);
        show(level);
    }
}

DeltaWalker::Level& DeltaWalker::enter(size_t depth, uint32_t node) {
    if (depth == levels_.size()) levels_.emplace_back();
    Level& level = levels_[depth];
    level.node = node;
    level.next_child = plan_.first_child[node];
    if (!spare_.empty()) {
        std::swap(level.content, spare_.back());
        spare_.pop_back();
    }
    return level;
}

void DeltaWalker::release(Buffer& content) {
    if (content.data) std::swap(content, spare_.emplace_back());
}

void DeltaWalker::inflate(uint32_t node, Buffer& out) {
    const UnpackPlan::Node& n = plan_.nodes[node];
    const uint8_t* in = pack_.pack_.data + n.offset + n.header_size;
    const uint8_t* pack_end = pack_.pack_.data + pack_.pack_.size - kPackTrailer;
    out.resize(n.size);

    size_t used, written;
    auto status = libdeflate_zlib_decompress_ex(decompressor_, in, pack_end - in, out.data.get(), out.size, &used, &written);
    if (status != LIBDEFLATE_SUCCESS || written != out.size) die("corrupt object in pack");
}

// Format: https://git-scm.com/docs/pack-format#_deltified_representation
void DeltaWalker::apply_delta(const Buffer& base, Buffer& out) {
    ByteReader in(delta_.data.get(), delta_.data.get() + delta_.size, "corrupt delta");
    if (in.varint() != base.size) die("delta does not fit its base");
    uint64_t result_size = in.varint();
    if (result_size >> 32) die("objects over 4 GB are not supported");
    out.resize(result_size);

    size_t written = 0;
    while (!in.done()) {
        uint8_t op = in.byte();
        const uint8_t* from;
        size_t length = 0;
        if (op & 128) {
            size_t offset = 0;
            for (int i = 0; i < 4; i++)
                if (op & (1 << i)) offset |= size_t(in.byte()) << (8 * i);
            for (int i = 0; i < 3; i++)
                if (op & (16 << i)) length |= size_t(in.byte()) << (8 * i);
            if (length == 0) length = 0x10000;
            if (offset + length > base.size) die("corrupt delta");
            from = base.data.get() + offset;
        } else {
            length = op;
            from = in.take(length);
        }
        if (length == 0 || written + length > out.size) die("corrupt delta");
        memcpy(out.data.get() + written, from, length);
        written += length;
    }
    if (written != out.size) die("corrupt delta");
}
