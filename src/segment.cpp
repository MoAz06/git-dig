#include "segment.h"

#include <algorithm>
#include <cstdlib>

namespace {

uint64_t divide_up(uint64_t a, uint64_t b) { return a / b + (a % b != 0); }

void write_varint(std::string& out, uint64_t value) {
    for (; value > 127; value >>= 7) out.push_back(char(value | 128));
    out.push_back(char(value));
}

// The packed postings of the lines in one shard. Lines without postings are left out: those are in the
// files that changed, but did not change themselves.
struct EncodedShard {
    std::string bytes;
    std::vector<uint64_t> line_starts;
    std::vector<bool> used;  // per line of the shard: whether it has postings
};

EncodedShard encode_postings(const PostingStore& store, const LineStore& lines, int shard) {
    std::vector<Posting> postings = store.of_shard(shard);
    uint32_t line_count = lines.count(shard);
    struct Entry {
        uint32_t change;
        int32_t delta;
    };

    // Counting sort by line.
    std::vector<uint32_t> first(line_count + 1, 0);
    for (const Posting& p : postings) first[LineStore::number_in_shard(p.line) + 1]++;
    for (uint32_t i = 0; i < line_count; i++) first[i + 1] += first[i];
    std::vector<Entry> entries(postings.size());
    std::vector<uint32_t> next = first;
    for (const Posting& p : postings) entries[next[LineStore::number_in_shard(p.line)]++] = {p.change, p.delta};

    EncodedShard result;
    std::string& bytes = result.bytes;
    result.used.resize(line_count);
    for (uint32_t line = 0; line < line_count; line++) {
        if (first[line] == first[line + 1]) continue;
        result.used[line] = true;
        result.line_starts.push_back(bytes.size());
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
    return result;
}

struct WrittenText {
    uint64_t size = 0;
    std::vector<uint32_t> block_lines;  // per block of the text: the number of the line at its start
};

// Writes the text of the lines that are used.
WrittenText write_text(FileWriter& out, const LineStore& lines, const std::vector<std::vector<bool>>& used) {
    WrittenText result;
    uint32_t line = 0;
    std::string kept;
    for (int shard = 0; shard < LineStore::kShards; shard++) {
        uint32_t number = 0;
        lines.read_text(shard, [&](const char* text, size_t size) {
            kept.clear();
            for (const char *end = text + size, *next; text < end; text = next) {
                next = static_cast<const char*>(memchr(text, '\n', end - text)) + 1;
                if (!used[shard][number++]) continue;
                kept.append(text, next);
                while (result.block_lines.size() * kBlockSize < result.size + kept.size()) result.block_lines.push_back(line);
                line++;
            }
            out.write(kept.data(), kept.size());
            result.size += kept.size();
        });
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

void write_segment(const std::string& path, const LineStore& lines, const PostingStore& postings,
                   const SegmentContents& contents, int threads) {
    if (contents.changes.size() >= UINT32_MAX || contents.commits.size() >= UINT32_MAX) die("too many changes for one index");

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
    header.change_count = contents.changes.size();
    header.commit_count = contents.commits.size();
    header.path_count = contents.paths.size();

    // How big the postings and the text get shows while they are written, so they go first and the header goes last.
    Layout layout;
    FileWriter out(path);
    out.pad_to(layout.end());
    std::vector<std::vector<bool>> used;
    std::vector<uint64_t> groups;
    uint64_t postings_size = 0;
    for (int first = 0; first < LineStore::kShards; first += threads) {
        std::vector<EncodedShard> shards(std::min(threads, LineStore::kShards - first));
        run_parallel(shards.size(), [&](int i) { shards[i] = encode_postings(postings, lines, first + i); });
        for (EncodedShard& shard : shards) {
            for (uint64_t start : shard.line_starts)
                if (header.line_count++ % kGroupSize == 0) groups.push_back(postings_size + start);
            out.write(shard.bytes.data(), shard.bytes.size());
            postings_size += shard.bytes.size();
            used.push_back(std::move(shard.used));
        }
    }
    header.postings = layout.place(postings_size);

    out.pad_to(layout.end());
    WrittenText text = write_text(out, lines, used);
    header.text = layout.place(text.size, kTextPadding);

    header.groups = layout.place(byte_size(groups));
    header.block_lines = layout.place(byte_size(text.block_lines));
    header.changes = layout.place(byte_size(contents.changes));
    header.commits = layout.place(byte_size(shas));
    header.times = layout.place(byte_size(times));
    header.parent_starts = layout.place(byte_size(parent_starts));
    header.parents = layout.place(byte_size(parents));
    header.info_starts = layout.place(byte_size(info.starts));
    header.info = layout.place(info.bytes.size());
    header.path_starts = layout.place(byte_size(paths.starts));
    header.paths = layout.place(paths.bytes.size());

    put(out, header.groups, groups);
    put(out, header.block_lines, text.block_lines);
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
    out.write_at_start(&header, sizeof header);
    out.finish();
}
