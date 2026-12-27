#include "index.h"

#include <algorithm>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <queue>
#include <sys/file.h>
#include <unistd.h>
#include <unordered_set>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#include "build.h"
#include "commit_table.h"

namespace {

constexpr char kStateMagic[8] = "dstate2";
constexpr size_t kMaxTips = 8;
constexpr size_t kMaxSegments = 64;
constexpr size_t kManyCommits = 1000;
constexpr uint64_t kMemoryPerPackByte = 3;   // for a build
constexpr uint64_t kMemoryPerIndexByte = 6;  // for merging segments, measured on CPython

// The state file starts with this. Then come the tips, the starts of both histories and for every
// segment its id and its number of commits (u64 each). Last, for each history of which the positions
// are known, the position of every commit of every segment (u32).
struct StateHeader {
    char magic[8];
    uint64_t shallow;
    uint64_t next_id;
    uint64_t segment_count;
    uint64_t tip_count;
    uint64_t start_count[2];
    uint64_t has_positions[2];
};

// Held while the index changes, so two processes never do that at the same time.
class Lock {
public:
    explicit Lock(const std::string& path) : fd_(open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0666)) {
        if (fd_ < 0 || flock(fd_, LOCK_EX) != 0) die("cannot lock " + path);
    }
    ~Lock() { close(fd_); }

private:
    int fd_;
};

template <class T>
void append(std::string& out, const T& value) {
    out.append(reinterpret_cast<const char*>(&value), sizeof value);
}

uint64_t size_of_packs(const std::string& objects_dir) {
    uint64_t bytes = 0;
    std::error_code error;
    for (auto& file : std::filesystem::directory_iterator(objects_dir + "/pack", error)) {
        if (file.path().extension() != ".pack") continue;
        uint64_t size = file.file_size(error);
        if (!error) bytes += size;
    }
    return bytes;
}

// The memory that programs can still get, in bytes. 0 if the system does not say.
uint64_t free_memory() {
    // The tests pretend that there is less.
    if (const char* pretended = getenv("GIT_DIG_TEST_FREE_MEMORY")) return strtoull(pretended, nullptr, 10);

#if defined(__APPLE__)
    vm_statistics64 pages;
    mach_msg_type_number_t size = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, host_info64_t(&pages), &size) != KERN_SUCCESS) return 0;
    return (uint64_t(pages.free_count) + pages.inactive_count) * vm_kernel_page_size;
#else
    std::string info;
    if (!read_file("/proc/meminfo", info)) return 0;
    size_t line = info.find("MemAvailable:");
    return line == info.npos ? 0 : strtoull(info.c_str() + line + strlen("MemAvailable:"), nullptr, 10) * 1024;
#endif
}

std::string gigabytes(uint64_t bytes) {
    char text[32];
    snprintf(text, sizeof text, "%.1f GB", bytes / 1e9);
    return text;
}

// In fresh clones of redis, git and CPython a build took a bit over twice the size of the packfiles, and
// that includes the packfiles themselves. It takes more if those are packed very tightly. Running out
// halfway takes minutes and can freeze the machine, so it is better to say no at the start.
// `part` is the part of all commits that is new.
void check_memory(const std::string& objects_dir, double part) {
    uint64_t needed = part * kMemoryPerPackByte * size_of_packs(objects_dir), available = free_memory();
    if (available == 0 || needed <= available) return;
    die("this may need " + gigabytes(needed) + " of memory and only " + gigabytes(available) +
        " is free. Add --force to try anyway");
}

}  // namespace

Index::Index(const Repository& repo, bool all) : repo_(repo), all_(all), directory_(repo.common_dir + "/dig") {
    std::string shallow;
    if (!read_file(repo.shallow_file, shallow) || shallow.empty()) return;
    shallow_now_ = hash_line(reinterpret_cast<const uint8_t*>(shallow.data()), shallow.size());

    // The file has one commit per line.
    for (std::string_view rest = shallow; !rest.empty();) {
        size_t length = std::min(rest.find('\n'), rest.size());
        Sha sha;
        if (parse_sha(rest.substr(0, length), sha)) shallow_commits_.push_back(sha);
        rest.remove_prefix(std::min(length + 1, rest.size()));
    }
    std::sort(shallow_commits_.begin(), shallow_commits_.end());
}

bool Index::refresh(int threads, bool rebuild, bool force) {
    if (!rebuild && load() && is_current()) return false;

    std::error_code error;
    std::filesystem::create_directories(directory_, error);
    if (error) die("cannot create " + directory_);
    Lock lock(directory_ + "/lock");

    // A rebuild does not look at what is there, because that may be what is wrong.
    if (rebuild) {
        forget();
    } else {
        // Load again: another process may have done the work while we waited for the lock.
        bool usable = load();
        if (usable && is_current()) return false;
        // If the shallow file changed, history is cut off at other commits and old results are wrong.
        if (!usable || shallow_ != shallow_now_) forget();
    }
    update(threads, force);
    return mentioned_;
}

bool Index::load() {
    std::string bytes;
    if (!read_file(directory_ + "/state", bytes) || bytes.size() < sizeof(StateHeader)) return false;
    StateHeader header;
    memcpy(&header, bytes.data(), sizeof header);
    if (memcmp(header.magic, kStateMagic, sizeof header.magic) != 0) return false;  // made by another version
    if (header.segment_count > kMaxSegments) die(kDamaged);

    auto begin = reinterpret_cast<const uint8_t*>(bytes.data());
    ByteReader in(begin + sizeof header, begin + bytes.size(), kDamaged);
    auto read_shas = [&](uint64_t count) {
        if (count > bytes.size() / sizeof(Sha)) die(kDamaged);
        std::vector<Sha> shas(count);
        for (Sha& sha : shas) sha = in.read<Sha>();
        return shas;
    };
    std::vector<Sha> tips = read_shas(header.tip_count);
    History histories[2];
    for (int i = 0; i < 2; i++) histories[i].starts = read_shas(header.start_count[i]);

    std::vector<Entry> entries(header.segment_count);
    for (Entry& entry : entries) {
        entry.id = in.read<uint64_t>();
        uint64_t commits = in.read<uint64_t>();
        // A segment can be gone because another process just merged it into a new one.
        if (!entry.segment.open(segment_file(entry.id))) return false;
        if (entry.segment.commit_count() != commits) die(kDamaged);
    }
    for (int i = 0; i < 2; i++) {
        if (!header.has_positions[i]) continue;
        for (const Entry& entry : entries) {
            std::vector<uint32_t>& positions = histories[i].positions.emplace_back(entry.segment.commit_count());
            size_t size = positions.size() * sizeof(uint32_t);
            memcpy(positions.data(), in.take(size), size);
        }
    }

    shallow_ = header.shallow;
    next_id_ = header.next_id;
    tips_ = std::move(tips);
    for (int i = 0; i < 2; i++) histories_[i] = std::move(histories[i]);
    entries_ = std::move(entries);
    return true;
}

void Index::save() const {
    StateHeader header{};
    memcpy(header.magic, kStateMagic, sizeof header.magic);
    header.shallow = shallow_;
    header.next_id = next_id_;
    header.segment_count = entries_.size();
    header.tip_count = tips_.size();
    for (int i = 0; i < 2; i++) {
        header.start_count[i] = histories_[i].starts.size();
        header.has_positions[i] = !histories_[i].positions.empty();
    }

    std::string bytes;
    append(bytes, header);
    for (const Sha& tip : tips_) append(bytes, tip);
    for (const History& history : histories_)
        for (const Sha& start : history.starts) append(bytes, start);
    for (const Entry& entry : entries_) {
        append(bytes, entry.id);
        append(bytes, entry.segment.commit_count());
    }
    for (const History& history : histories_)
        for (const std::vector<uint32_t>& positions : history.positions)
            bytes.append(reinterpret_cast<const char*>(positions.data()), positions.size() * sizeof(uint32_t));

    FileWriter out(directory_ + "/state");
    out.write(bytes.data(), bytes.size());
    out.finish();
}

void Index::forget() {
    entries_.clear();
    tips_.clear();
    for (History& history : histories_) history = {};

    // A new segment must not get the name of an old one, which another process may still be reading.
    std::error_code error;
    for (auto& file : std::filesystem::directory_iterator(directory_, error)) {
        std::string name = file.path().filename().string();
        if (name.starts_with("segment-")) next_id_ = std::max<uint64_t>(next_id_, strtoull(name.c_str() + 8, nullptr, 10) + 1);
    }
}

size_t Index::commit_count() const {
    size_t count = 0;
    for (const Entry& entry : entries_) count += entry.segment.commit_count();
    return count;
}

size_t Index::history_size() const {
    size_t count = 0;
    for (const std::vector<uint32_t>& positions : history().positions)
        count += positions.size() - std::count(positions.begin(), positions.end(), kNotInHistory);
    return count;
}

void Index::update(int threads, bool force) {
    add_new_commits(threads, force);
    if (!order_commits()) {
        // A commit that should be in the index is not. Go through the whole history this time.
        tips_.clear();
        for (History& history : histories_) history = {};
        add_new_commits(threads, force);
        if (!order_commits()) die("cannot find every commit of this history");
    }

    shallow_ = shallow_now_;
    history().starts = repo_.starts;
    if (!all_) {
        const Sha& head = repo_.starts[0];
        tips_.erase(std::remove(tips_.begin(), tips_.end(), head), tips_.end());
        tips_.insert(tips_.begin(), head);
        if (tips_.size() > kMaxTips) tips_.resize(kMaxTips);
    }

    save();
    remove_unused_files();
}

void Index::add_new_commits(int threads, bool force) {
    // Of these commits the whole history is indexed, so git does not have to list it again.
    std::vector<Sha> known = tips_;
    for (const History& history : histories_) known.insert(known.end(), history.starts.begin(), history.starts.end());
    std::vector<Sha> commits = list_commits(repo_.starts, known);
    if (commits.empty()) return;

    // That only saves git work. What counts is which commits are in the index already.
    CommitTable indexed(commit_count());
    for (const Entry& entry : entries_)
        for (uint32_t i = 0; i < entry.segment.commit_count(); i++) indexed.add(entry.segment.sha(i), i);
    std::erase_if(commits, [&](const Sha& sha) { return indexed.find(sha) != CommitTable::kNone; });
    if (commits.empty()) return;

    // A few new commits always fit.
    bool many = commits.size() >= kManyCommits;
    if (!force && (many || entries_.empty()))
        check_memory(repo_.objects_dir, double(commits.size()) / (commits.size() + commit_count()));

    double start = seconds_now();
    bool mention = many && !quiet;
    if (mention) fprintf(stderr, "git-dig: indexing %zu commits\n", commits.size());
    mentioned_ |= mention;

    for (History& history : histories_) history.positions.clear();  // the segments change
    Entry entry{next_id_++, {}};
    build_segment(repo_, commits, segment_file(entry.id), threads);
    if (!entry.segment.open(segment_file(entry.id))) die("cannot open " + segment_file(entry.id));
    entries_.push_back(std::move(entry));
    merge_small_segments(threads);

    if (mention) fprintf(stderr, "git-dig: done in %.1f s\n", seconds_now() - start);
}

// Keeps every segment at least twice as large as the next one. That way there are never
// many segments, and a large one is rarely written again. It only makes searches faster, so what
// does not fit in memory is not merged.
void Index::merge_small_segments(int threads) {
    size_t first = entries_.size() - 1;
    uint64_t size = entries_[first].segment.file_size(), available = free_memory();
    while (first > 0) {
        uint64_t previous = entries_[first - 1].segment.file_size();
        if (previous >= 2 * size || (available > 0 && kMemoryPerIndexByte * (previous + size) > available)) break;
        size += previous;
        first--;
    }
    if (first == entries_.size() - 1) return;

    std::vector<const Segment*> parts;
    for (size_t i = first; i < entries_.size(); i++) parts.push_back(&entries_[i].segment);
    Entry merged{next_id_++, {}};
    merge_segments(parts, segment_file(merged.id), threads);
    if (!merged.segment.open(segment_file(merged.id))) die("cannot open " + segment_file(merged.id));

    entries_.erase(entries_.begin() + first, entries_.end());
    entries_.push_back(std::move(merged));
}

// Gives every commit its place in the output of git log. Git begins with the commits where the
// history starts and keeps showing the newest one it has come across but not shown yet. With equal
// dates the first of them wins. False if a commit turns out to be missing from the index.
bool Index::order_commits() {
    struct Place {
        uint32_t segment, commit;
    };
    std::vector<Place> places;
    CommitTable numbers(commit_count());
    std::vector<std::vector<uint32_t>>& positions = history().positions;
    positions.clear();
    for (uint32_t s = 0; s < entries_.size(); s++) {
        uint32_t count = entries_[s].segment.commit_count();
        positions.emplace_back(count, kNotInHistory);
        for (uint32_t i = 0; i < count; i++) {
            numbers.add(entries_[s].segment.sha(i), places.size());
            places.push_back({s, i});
        }
    }

    struct Waiting {
        uint64_t time;
        uint32_t turn;
        uint32_t number;
    };
    auto later = [](const Waiting& a, const Waiting& b) { return a.time != b.time ? a.time < b.time : a.turn > b.turn; };
    std::priority_queue<Waiting, std::vector<Waiting>, decltype(later)> queue(later);
    std::vector<bool> seen(places.size());
    uint32_t turn = 0;

    auto add = [&](const Sha& sha) {
        uint32_t number = numbers.find(sha);
        if (number == CommitTable::kNone) return false;
        if (seen[number]) return true;
        seen[number] = true;
        Place place = places[number];
        queue.push({entries_[place.segment].segment.time(place.commit), turn++, number});
        return true;
    };

    for (const Sha& start : repo_.starts)
        if (!add(start)) return false;
    for (uint32_t position = 0; !queue.empty(); position++) {
        Place place = places[queue.top().number];
        queue.pop();
        positions[place.segment][place.commit] = position;
        for (const Sha& parent : entries_[place.segment].segment.parents(place.commit))
            if (!add(parent)) return false;
    }
    return true;
}

void Index::remove_unused_files() const {
    std::unordered_set<std::string> used = {"state", "lock"};
    for (const Entry& entry : entries_) used.insert("segment-" + std::to_string(entry.id));

    std::error_code error;
    for (auto& file : std::filesystem::directory_iterator(directory_, error))
        if (!used.contains(file.path().filename().string())) std::filesystem::remove(file.path(), error);
}

std::string Index::segment_file(uint64_t id) const { return directory_ + "/segment-" + std::to_string(id); }
