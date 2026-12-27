#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "lines.h"
#include "util.h"

constexpr char kSegmentMagic[8] = "gitdig2";
constexpr char kDamaged[] = "the index is damaged, run git dig --rebuild";
constexpr uint64_t kBlockSize = 1 << 16;
constexpr uint64_t kGroupSize = 32;
constexpr uint64_t kTextPadding = 32;  // the search reads up to 31 bytes past the text

struct Section {
    uint64_t offset, size;  // in bytes
};

// Layout of a segment file: the index for one set of commits.
// Every section starts on a multiple of 8 bytes.
struct SegmentHeader {
    char magic[8];
    uint64_t line_count, change_count, commit_count, path_count;
    Section text;           // every unique line once, each ending in \n, then kTextPadding zero bytes
    Section block_lines;    // u32 per text block: the number of the line at its start
    Section groups;         // u64 per group of lines: where their postings start
    Section postings;       // per line: the changes that added or removed it
    Section changes;        // Change per changed or renamed file
    Section commits;        // 20 byte sha per commit
    Section times;          // u64 per commit: its committer date, git orders the log by it
    Section parent_starts;  // u32 per commit and one more: its first parent in `parents`
    Section parents;        // 20 byte sha per parent
    Section info_starts;    // u64 per commit and one more
    Section info;           // per commit: date \n author \n subject
    Section path_starts;    // u64 per path and one more
    Section paths;
};

struct Change {
    uint32_t commit;
    uint32_t path;
    uint32_t old_path;  // differs from path if the file was renamed
};

// Postings of one line: a varint count, then one varint per change: gap * 3 + kind.
// The gap is the distance to the previous change number.
enum PostingKind {
    kAddedOnce = 0,
    kRemovedOnce = 1,
    kOther = 2,  // a second varint follows: times * 2, plus 1 if removed
};

class PostingReader {
public:
    PostingReader(const uint8_t* begin, const uint8_t* end, uint64_t change_count)
        : in_(begin, end, kDamaged), change_count_(change_count) {}

    // Calls use(change, delta) for every change that touched the current line, then moves to the next line.
    template <class Use>
    void read_line(Use use) {
        uint64_t change = 0;
        for (uint64_t left = in_.varint(); left > 0; left--) {
            uint64_t value = in_.varint();
            uint64_t gap = value / 3;
            if (gap >= change_count_ - change) die(kDamaged);
            change += gap;
            int64_t delta = value % 3 == kAddedOnce ? 1 : -1;
            if (value % 3 == kOther) {
                uint64_t times = in_.varint();
                if (times >> 32) die(kDamaged);
                delta = times & 1 ? -int64_t(times >> 1) : int64_t(times >> 1);
            }
            use(uint32_t(change), int32_t(delta));
        }
    }

private:
    ByteReader in_;
    uint64_t change_count_;
};

class Segment {
public:
    bool open(const std::string& path);  // false if the file is not there, dies if it is damaged

    uint64_t file_size() const { return file_.size; }
    uint64_t line_count() const { return header().line_count; }
    uint64_t change_count() const { return header().change_count; }
    uint64_t commit_count() const { return header().commit_count; }
    uint64_t path_count() const { return header().path_count; }

    const uint8_t* text() const { return file_.data + header().text.offset; }
    uint64_t text_size() const { return header().text.size; }
    uint64_t block_count() const { return header().block_lines.size / 4; }
    uint32_t line_at_block(uint64_t block) const { return at<uint32_t>(header().block_lines)[block]; }
    PostingReader postings(uint32_t line) const;  // of this line and the lines after it

    Change change(uint64_t number) const;
    const Sha& sha(uint32_t commit) const { return at<Sha>(header().commits)[commit]; }
    uint64_t time(uint32_t commit) const { return at<uint64_t>(header().times)[commit]; }
    std::span<const Sha> parents(uint32_t commit) const;
    std::string_view info(uint32_t commit) const { return string(header().info_starts, header().info, commit); }
    std::string_view path(uint32_t path) const { return string(header().path_starts, header().paths, path); }

private:
    const SegmentHeader& header() const { return *reinterpret_cast<const SegmentHeader*>(file_.data); }
    void check(Section section, uint64_t item_size, uint64_t count) const;
    std::string_view string(Section starts, Section bytes, uint64_t number) const;

    template <class T>
    const T* at(Section section) const {
        return reinterpret_cast<const T*>(file_.data + section.offset);
    }

    MappedFile file_;
};

struct CommitRecord {
    Sha sha;
    uint64_t time = 0;
    std::vector<Sha> parents;
    std::string info;  // date \n author \n subject
};

// What goes into a new segment, next to the lines and their postings.
struct SegmentContents {
    std::vector<CommitRecord> commits;
    std::vector<Change> changes;
    std::vector<std::string> paths;
};

struct Posting {
    uint32_t line;  // the id that LineStore::add gave
    uint32_t change;
    int32_t delta;  // how many more times the line occurs after the change
};

// The postings may come in parts, for example one per thread that made them.
void write_segment(const std::string& path, const LineStore& lines, std::vector<std::vector<Posting>> postings,
                   const SegmentContents& contents, int threads);
