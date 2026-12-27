#include "segment.h"

#include <algorithm>
#include <cstdlib>

namespace {

uint64_t divide_up(uint64_t a, uint64_t b) { return a / b + (a % b != 0); }

void write_varint(std::string& out, uint64_t value) {
    for (; value > 127; value >>= 7) out.push_back(char(value | 128));
    out.push_back(char(value));
}

struct EncodedPart {
    std::string bytes;
    std::vector<uint64_t> group_starts;
};

// Sorts the postings by line and packs them. Every thread does a part of the lines.
std::vector<EncodedPart> encode_postings(std::vector<std::vector<Posting>> postings, const LineStore& lines, int threads) {
    uint64_t line_count = lines.line_count();
    struct Entry {
        uint32_t change;
        int32_t delta;
    };

    // Counting sort by line.
    std::vector<uint64_t> first(line_count + 1, 0);
    for (auto& part : postings)
        for (auto& p : part) first[lines.final_number(p.line) + 1]++;
    for (uint64_t i = 0; i < line_count; i++) first[i + 1] += first[i];

    std::vector<Entry> entries(first[line_count]);
    std::vector<uint64_t> next = first;
    for (auto& part : postings) {
        for (auto& p : part) entries[next[lines.final_number(p.line)]++] = {p.change, p.delta};
        std::vector<Posting>().swap(part);  // free it now, this is a lot of memory
    }

    uint64_t groups = divide_up(line_count, kGroupSize);
    std::vector<EncodedPart> parts(threads);
    run_parallel(threads, [&](int thread) {
        auto& [bytes, group_starts] = parts[thread];
        for (uint64_t group = groups * thread / threads; group < groups * (thread + 1) / threads; group++) {
            group_starts.push_back(bytes.size());
            uint64_t end = std::min(line_count, (group + 1) * kGroupSize);
            for (uint64_t line = group * kGroupSize; line < end; line++) {
                auto from = entries.begin() + first[line], to = entries.begin() + first[line + 1];
                std::sort(from, to, [](auto& a, auto& b) { return a.change < b.change; });
                write_varint(bytes, to - from);
                uint32_t previous = 0;
                for (auto e = from; e != to; ++e) {
                    uint64_t gap = e->change - previous;
                    previous = e->change;
                    if (e->delta == 1) {
                        write_varint(bytes, gap * 3 + kAddedOnce);
                    } else if (e->delta == -1) {
                        write_varint(bytes, gap * 3 + kRemovedOnce);
                    } else {
                        write_varint(bytes, gap * 3 + kOther);
                        write_varint(bytes, uint64_t(std::abs(e->delta)) * 2 + (e->delta < 0));
                    }
                }
            }
        }
    });
    return parts;
}

// For every text block: the number of the line that is at its start.
std::vector<uint32_t> number_blocks(const LineStore& lines, uint64_t text_size) {
    std::vector<uint32_t> result(divide_up(text_size, kBlockSize));
    uint64_t shard_start = 0;
    uint32_t line = 0;
    size_t block = 0;
    for (int shard = 0; shard < LineStore::kShards; shard++) {
        const std::string& text = lines.text(shard);
        for (size_t at = 0; at < text.size(); line++) {
            size_t newline = text.find('\n', at);
            for (; block * kBlockSize <= shard_start + newline; block++) result[block] = line;
            at = newline + 1;
        }
        shard_start += text.size();
    }
    return result;
}

struct StringTable {
    std::vector<uint64_t> starts = {0};
    std::string bytes;

    void add(std::string_view text) {
        bytes += text;
        starts.push_back(bytes.size());
    }
};

// Gives every section its place in the file.
class Layout {
public:
    Section place(uint64_t size, uint64_t padding = 0) {
        Section section{end_, size};
        end_ = (end_ + size + padding + 7) & ~uint64_t(7);
        return section;
    }

    uint64_t end() const { return end_; }

private:
    uint64_t end_ = sizeof(SegmentHeader);
};

template <class Items>
uint64_t byte_size(const Items& items) {
    return items.size() * sizeof(items[0]);
}

template <class Items>
void put(FileWriter& out, Section section, const Items& items) {
    out.pad_to(section.offset);
    out.write(items.data(), section.size);
}

}  // namespace

bool Segment::open(const std::string& path) {
    if (!file_.open(path)) return false;
    if (file_.size < sizeof(SegmentHeader) || memcmp(file_.data, kSegmentMagic, sizeof kSegmentMagic) != 0) die(kDamaged);

    const SegmentHeader& h = header();
    uint64_t most = UINT32_MAX;
    if (h.line_count > most || h.change_count > most || h.commit_count > most || h.path_count > most) die(kDamaged);

    check(h.text, 1, h.text.size);
    check({h.text.offset + h.text.size, kTextPadding}, 1, kTextPadding);
    check(h.block_lines, 4, divide_up(h.text.size, kBlockSize));
    check(h.groups, 8, divide_up(h.line_count, kGroupSize));
    check(h.postings, 1, h.postings.size);
    check(h.changes, sizeof(Change), h.change_count);
    check(h.commits, sizeof(Sha), h.commit_count);
    check(h.times, 8, h.commit_count);
    check(h.parent_starts, 4, h.commit_count + 1);
    check(h.parents, sizeof(Sha), h.parents.size / sizeof(Sha));
    check(h.info_starts, 8, h.commit_count + 1);
    check(h.info, 1, h.info.size);
    check(h.path_starts, 8, h.path_count + 1);
    check(h.paths, 1, h.paths.size);

    // Every line ends in a newline, so looking for the end of a line always succeeds.
    if (h.text.size > 0 && text()[h.text.size - 1] != '\n') die(kDamaged);
    return true;
}

void Segment::check(Section section, uint64_t item_size, uint64_t count) const {
    bool aligned = item_size == 1 || section.offset % 8 == 0;
    bool inside = section.offset <= file_.size && section.size <= file_.size - section.offset;
    if (!aligned || !inside || section.size != count * item_size) die(kDamaged);
}

PostingReader Segment::postings(uint32_t line) const {
    const SegmentHeader& h = header();
    if (line >= h.line_count) die(kDamaged);
    uint64_t start = at<uint64_t>(h.groups)[line / kGroupSize];
    if (start > h.postings.size) die(kDamaged);

    const uint8_t* postings = file_.data + h.postings.offset;
    PostingReader reader(postings + start, postings + h.postings.size, h.change_count);
    for (uint32_t skip = line % kGroupSize; skip > 0; skip--) reader.read_line([](uint32_t, int32_t) {});
    return reader;
}

Change Segment::change(uint64_t number) const {
    Change change = at<Change>(header().changes)[number];
    bool valid = change.commit < commit_count() && change.path < path_count() && change.old_path < path_count();
    if (!valid) die(kDamaged);
    return change;
}

std::span<const Sha> Segment::parents(uint32_t commit) const {
    const uint32_t* starts = at<uint32_t>(header().parent_starts);
    uint64_t total = header().parents.size / sizeof(Sha);
    if (starts[commit] > starts[commit + 1] || starts[commit + 1] > total) die(kDamaged);
    return {at<Sha>(header().parents) + starts[commit], starts[commit + 1] - starts[commit]};
}

std::string_view Segment::string(Section starts, Section bytes, uint64_t number) const {
    const uint64_t* start = at<uint64_t>(starts);
    if (start[number] > start[number + 1] || start[number + 1] > bytes.size) die(kDamaged);
    return {reinterpret_cast<const char*>(file_.data + bytes.offset + start[number]), start[number + 1] - start[number]};
}

void write_segment(const std::string& path, const LineStore& lines, std::vector<std::vector<Posting>> postings,
                   const SegmentContents& contents, int threads) {
    if (contents.changes.size() >= UINT32_MAX || contents.commits.size() >= UINT32_MAX) die("too many changes for one index");
    std::vector<EncodedPart> parts = encode_postings(std::move(postings), lines, threads);

    uint64_t text_size = 0;
    for (int i = 0; i < LineStore::kShards; i++) text_size += lines.text(i).size();
    std::vector<uint32_t> block_lines = number_blocks(lines, text_size);

    std::vector<uint64_t> groups;
    uint64_t postings_size = 0;
    for (auto& part : parts) {
        for (uint64_t start : part.group_starts) groups.push_back(postings_size + start);
        postings_size += part.bytes.size();
    }

    std::vector<Sha> shas, parents;
    std::vector<uint64_t> times;
    std::vector<uint32_t> parent_starts = {0};
    StringTable info, paths;
    for (auto& commit : contents.commits) {
        shas.push_back(commit.sha);
        times.push_back(commit.time);
        parents.insert(parents.end(), commit.parents.begin(), commit.parents.end());
        parent_starts.push_back(parents.size());
        info.add(commit.info);
    }
    for (auto& name : contents.paths) paths.add(name);

    SegmentHeader header{};
    memcpy(header.magic, kSegmentMagic, sizeof header.magic);
    header.line_count = lines.line_count();
    header.change_count = contents.changes.size();
    header.commit_count = contents.commits.size();
    header.path_count = contents.paths.size();

    Layout layout;
    header.text = layout.place(text_size, kTextPadding);
    header.block_lines = layout.place(byte_size(block_lines));
    header.groups = layout.place(byte_size(groups));
    header.postings = layout.place(postings_size);
    header.changes = layout.place(byte_size(contents.changes));
    header.commits = layout.place(byte_size(shas));
    header.times = layout.place(byte_size(times));
    header.parent_starts = layout.place(byte_size(parent_starts));
    header.parents = layout.place(byte_size(parents));
    header.info_starts = layout.place(byte_size(info.starts));
    header.info = layout.place(info.bytes.size());
    header.path_starts = layout.place(byte_size(paths.starts));
    header.paths = layout.place(paths.bytes.size());

    FileWriter out(path);
    out.write(&header, sizeof header);
    out.pad_to(header.text.offset);
    for (int i = 0; i < LineStore::kShards; i++) out.write(lines.text(i).data(), lines.text(i).size());
    put(out, header.block_lines, block_lines);
    put(out, header.groups, groups);
    out.pad_to(header.postings.offset);
    for (auto& part : parts) out.write(part.bytes.data(), part.bytes.size());
    put(out, header.changes, contents.changes);
    put(out, header.commits, shas);
    put(out, header.times, times);
    put(out, header.parent_starts, parent_starts);
    put(out, header.parents, parents);
    put(out, header.info_starts, info.starts);
    put(out, header.info, info.bytes);
    put(out, header.path_starts, paths.starts);
    put(out, header.paths, paths.bytes);
    out.pad_to(layout.end());
    out.finish();
}
