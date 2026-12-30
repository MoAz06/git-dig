#include "build.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <span>
#include <unordered_map>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "pack.h"
#include "system.h"

namespace {

constexpr char kBadLog[] = "unexpected output from git log";
constexpr char kPartialClone[] =
    "this is a partial clone and some of its files are still at the remote. git dig needs all of them: "
    "run 'git backfill --no-sparse' (git 2.49 or newer) and then git dig again";
constexpr uint32_t kNoFile = UINT32_MAX;

enum FileKind : uint8_t { kAbsent, kBlob, kSubmodule };

// One version of a file. For a submodule the sha is the commit it points to.
struct FileVersion {
    Sha sha;
    FileKind kind;

    bool operator==(const FileVersion&) const = default;
};

struct FileVersionHash {
    size_t operator()(const FileVersion& version) const { return ShaHash()(version.sha) ^ version.kind; }
};

struct LoggedChange {
    FileVersion before, after;
    uint32_t commit, path, old_path;
};

// What one git log process printed.
struct Log {
    std::vector<CommitRecord> commits;
    std::vector<LoggedChange> changes;
    std::vector<std::string> paths;
    std::unordered_map<std::string, uint32_t> path_numbers;

    uint32_t path_number(std::string_view path) {
        auto [found, is_new] = path_numbers.try_emplace(std::string(path), paths.size());
        if (is_new) paths.emplace_back(path);
        return found->second;
    }
};

// Reads the fields that `git log -z` separates with a zero byte.
class FieldReader {
public:
    // `cut_short` is what to say when the output stops in the middle of a commit.
    FieldReader(FILE* in, const char* cut_short) : in_(in), cut_short_(cut_short) {}
    ~FieldReader() { free(field_); }

    // The field is valid until the next call.
    bool next(std::string_view& field) {
        ssize_t length = read_until('\0', &field_, &capacity_, in_);
        if (length <= 0) return false;
        if (field_[length - 1] == '\0') length--;
        field = {field_, size_t(length)};
        return true;
    }

    std::string_view need() {
        std::string_view field;
        if (!next(field)) die(cut_short_);
        return field;
    }

private:
    FILE* in_;
    const char* cut_short_;
    char* field_ = nullptr;
    size_t capacity_ = 0;
};

CommitRecord read_commit(std::string_view first, FieldReader& fields) {
    CommitRecord commit;
    if (!parse_sha(first.substr(1), commit.sha)) die(kBadLog);

    for (std::string_view parents = fields.need(); !parents.empty();) {
        Sha parent;
        if (!parse_sha(parents.substr(0, 40), parent)) die(kBadLog);
        commit.parents.push_back(parent);
        parents.remove_prefix(std::min<size_t>(41, parents.size()));
    }
    commit.time = strtoull(std::string(fields.need()).c_str(), nullptr, 10);
    commit.info = fields.need();  // date
    commit.info += '\n';
    commit.info += fields.need();  // author
    commit.info += '\n';
    commit.info += fields.need();  // subject
    return commit;
}

FileVersion parse_version(std::string_view mode, std::string_view hex) {
    FileVersion version{};
    if (!parse_sha(hex, version.sha)) die(kBadLog);
    if (hex.find_first_not_of('0') != std::string_view::npos) version.kind = mode == "160000" ? kSubmodule : kBlob;
    return version;
}

LoggedChange read_change(std::string_view entry, FieldReader& fields, Log& log) {
    // :100644 100644 <sha before> <sha after> M
    bool valid = entry.size() >= 98 && entry[7] == ' ' && entry[14] == ' ' && entry[55] == ' ' && entry[96] == ' ';
    if (!valid) die(kBadLog);

    LoggedChange change;
    change.before = parse_version(entry.substr(1, 6), entry.substr(15, 40));
    change.after = parse_version(entry.substr(8, 6), entry.substr(56, 40));
    change.commit = log.commits.size() - 1;
    bool renamed = entry[97] == 'R' || entry[97] == 'C';

    change.old_path = change.path = log.path_number(fields.need());
    if (renamed) change.path = log.path_number(fields.need());
    return change;
}

// `commits` holds one sha per line.
Log read_log(const std::string& commits, bool partial) {
    // The -c options switch off settings that would change what git log prints. Only the first one is there to save
    // memory: every process has a cache of 96 MB if we leave it alone, and a small one is not slower. In a partial
    // clone git stops at the first file that is not here, and then our message says more than its own.
    Git git({"-c", "core.deltaBaseCacheLimit=16m", "-c", "log.diffMerges=off", "-c", "log.showSignature=false",
             "-c", "log.showRoot=true", "log", "--no-walk=unsorted", "--stdin", "--raw", "-z", "--no-abbrev", "--no-color",
             "--date=short", "--format=C%H%x00%P%x00%ct%x00%ad%x00%an%x00%s"},
            commits, Git::kNoFetch | (partial ? Git::kQuiet : 0));

    Log log;
    FieldReader fields(git.out(), partial ? kPartialClone : kBadLog);
    for (std::string_view field; fields.next(field);) {
        if (!field.empty() && field[0] == '\n') field.remove_prefix(1);  // git puts one before the first change
        if (field.empty()) continue;

        if (field[0] == 'C') {
            log.commits.push_back(read_commit(field, fields));
        } else if (field[0] == ':' && !log.commits.empty()) {
            LoggedChange change = read_change(field, fields, log);
            // Also a file that only got another name. What is left out is a change of its mode.
            if (change.before != change.after || change.path != change.old_path) log.changes.push_back(change);
        } else {
            die(kBadLog);
        }
    }
    if (git.wait() != 0) die(partial ? kPartialClone : "git log failed");
    return log;
}

// What has to be indexed, with every file version listed once.
struct NewHistory {
    SegmentContents contents;
    std::vector<FileVersion> files;
    std::vector<std::pair<uint32_t, uint32_t>> versions;  // per change: the file before and after
};

NewHistory read_history(const std::vector<Sha>& commits, int threads, bool partial) {
    // Git is the slow part here, so let several of them work side by side.
    constexpr size_t kCommitsPerProcess = 64;
    int processes = std::clamp<size_t>(commits.size() / kCommitsPerProcess, 1, threads);
    std::vector<std::string> inputs(processes);
    for (size_t i = 0; i < commits.size(); i++) inputs[i % processes] += to_hex(commits[i]) + '\n';

    std::vector<Log> logs(processes);
    run_parallel(processes, [&](int i) { logs[i] = read_log(inputs[i], partial); });

    NewHistory history;
    std::unordered_map<std::string, uint32_t> path_numbers;
    std::unordered_map<FileVersion, uint32_t, FileVersionHash> file_numbers;
    auto file_number = [&](const FileVersion& version) -> uint32_t {
        if (version.kind == kAbsent) return kNoFile;
        auto [found, is_new] = file_numbers.try_emplace(version, history.files.size());
        if (is_new) history.files.push_back(version);
        return found->second;
    };

    SegmentContents& contents = history.contents;
    for (Log& log : logs) {
        std::vector<uint32_t> path_number;
        for (auto& path : log.paths) {
            auto [found, is_new] = path_numbers.try_emplace(path, contents.paths.size());
            if (is_new) contents.paths.push_back(path);
            path_number.push_back(found->second);
        }

        uint32_t first_commit = contents.commits.size();
        for (auto& commit : log.commits) contents.commits.push_back(std::move(commit));
        for (auto& change : log.changes) {
            contents.changes.push_back({first_commit + change.commit, path_number[change.path], path_number[change.old_path]});
            bool same = change.before == change.after;  // then there is no need to read it
            history.versions.push_back(same ? std::pair(kNoFile, kNoFile)
                                            : std::pair(file_number(change.before), file_number(change.after)));
        }
        log = {};
    }
    if (contents.commits.size() != commits.size()) die("git log did not show every commit");
    return history;
}

std::vector<std::string> find_packs(const std::string& objects_dir) {
    std::vector<std::string> idx_files;
    std::error_code error;
    for (auto& entry : std::filesystem::directory_iterator(objects_dir + "/pack", error))
        if (entry.path().extension() == ".idx") idx_files.push_back(entry.path().string());
    return idx_files;
}

// A partial clone was made with --filter and leaves files at its remote until git needs them.
// It marks the packs that came from there with a .promisor file.
bool is_partial_clone(const std::string& objects_dir) {
    std::error_code error;
    for (auto& entry : std::filesystem::directory_iterator(objects_dir + "/pack", error))
        if (entry.path().extension() == ".promisor") return true;
    return false;
}

// Compares two versions of a file as bags of lines, so moved lines cancel out.
class FileDiffer {
public:
    using Ids = std::span<const uint32_t>;

    // Calls use(line, delta) for every line that occurs more or less often after the change.
    template <class Use>
    void diff(Ids before, Ids after, Use use) {
        size_t shortest = std::min(before.size(), after.size());
        size_t head = 0;
        while (head < shortest && before[head] == after[head]) head++;
        size_t tail = 0;
        while (tail < shortest - head && before[before.size() - 1 - tail] == after[after.size() - 1 - tail]) tail++;

        old_.assign(before.begin() + head, before.end() - tail);
        new_.assign(after.begin() + head, after.end() - tail);
        std::sort(old_.begin(), old_.end());
        std::sort(new_.begin(), new_.end());

        auto o = old_.begin(), n = new_.begin();
        while (o != old_.end() || n != new_.end()) {
            uint32_t id = o == old_.end() ? *n : n == new_.end() ? *o : std::min(*o, *n);
            int32_t delta = 0;
            for (; o != old_.end() && *o == id; ++o) delta--;
            for (; n != new_.end() && *n == id; ++n) delta++;
            if (delta) use(id, delta);
        }
    }

private:
    std::vector<uint32_t> old_, new_;
};

// Takes the file versions in any order. It compares the two versions of a change as soon as both are
// there, and forgets a version once all changes with it are done. In a packfile the versions of a file
// are close together, so it never has many at a time. All of them would take gigabytes.
class ChangeComparer {
public:
    ChangeComparer(const NewHistory& history, PostingStore& postings, int threads)
        : versions_(history.versions), postings_(postings), files_(history.files.size()), sides_left_(versions_.size()),
          differs_(threads) {
        for (uint32_t change = 0; change < versions_.size(); change++) {
            for (uint32_t file : {versions_[change].first, versions_[change].second}) {
                if (file == kNoFile) continue;
                files_[file].changes_left++;
                sides_left_[change]++;
            }
        }
        first_change_.assign(files_.size() + 1, 0);
        for (size_t i = 0; i < files_.size(); i++) first_change_[i + 1] = first_change_[i] + files_[i].changes_left;
        changes_.resize(first_change_.back());
        std::vector<uint32_t> next(first_change_.begin(), first_change_.end() - 1);
        for (uint32_t change = 0; change < versions_.size(); change++)
            for (uint32_t file : {versions_[change].first, versions_[change].second})
                if (file != kNoFile) changes_[next[file]++] = change;
    }

    void add(uint32_t file, const std::vector<uint32_t>& ids, int thread) {
        files_[file].ids.reset(new uint32_t[ids.size()]);
        files_[file].count = ids.size();
        std::copy(ids.begin(), ids.end(), files_[file].ids.get());
        // The thread that brings the second version does the work.
        for (uint32_t i = first_change_[file]; i < first_change_[file + 1]; i++)
            if (sides_left_[changes_[i]].fetch_sub(1, std::memory_order_acq_rel) == 1) compare(changes_[i], thread);
    }

private:
    struct File {
        std::unique_ptr<uint32_t[]> ids;
        uint32_t count = 0;
        std::atomic<uint32_t> changes_left = 0;
    };

    FileDiffer::Ids ids_of(uint32_t file) const {
        return file == kNoFile ? FileDiffer::Ids() : FileDiffer::Ids(files_[file].ids.get(), files_[file].count);
    }

    void compare(uint32_t change, int thread) {
        auto [before, after] = versions_[change];
        differs_[thread].diff(ids_of(before), ids_of(after), [&](uint32_t line, int32_t delta) {
            postings_.add(thread, {line, change, delta});
        });
        for (uint32_t file : {before, after})
            if (file != kNoFile && files_[file].changes_left.fetch_sub(1, std::memory_order_acq_rel) == 1) files_[file].ids.reset();
    }

    const std::vector<std::pair<uint32_t, uint32_t>>& versions_;
    PostingStore& postings_;
    std::vector<File> files_;
    std::vector<uint32_t> first_change_, changes_;  // of file i: changes_[first_change_[i] .. first_change_[i + 1]]
    std::vector<std::atomic<uint8_t>> sides_left_;  // per change: how many of its versions are not there yet
    std::vector<FileDiffer> differs_;               // one per thread
};

// Unpacks every file version, splits it in lines and hands those to the comparer.
class FileReader {
public:
    FileReader(const std::vector<FileVersion>& files, LineStore& lines, ChangeComparer& comparer, int threads, bool partial)
        : files_(files), comparer_(comparer), partial_(partial), done_(files.size(), 0) {
        splitters_.reserve(threads);
        for (int i = 0; i < threads; i++) splitters_.emplace_back(lines);
    }

    void read(const Repository& repo) {
        for (uint32_t file = 0; file < files_.size(); file++) {
            if (files_[file].kind != kSubmodule) continue;
            // Git searches a submodule as if it were a file with this one line.
            std::string text = "Subproject commit " + to_hex(files_[file].sha);
            keep(file, 0, reinterpret_cast<const uint8_t*>(text.data()), text.size());
        }
        for (const std::string& idx_file : find_packs(repo.objects_dir)) read_pack(idx_file);
        read_through_git();
    }

private:
    std::vector<uint32_t> files_left() const {
        std::vector<uint32_t> left;
        for (uint32_t file = 0; file < files_.size(); file++)
            if (!done_[file]) left.push_back(file);
        return left;
    }

    void keep(uint32_t file, int thread, const uint8_t* data, size_t size) {
        comparer_.add(file, splitters_[thread].split(data, size), thread);
        done_[file] = 1;
    }

    void read_pack(const std::string& idx_file) {
        std::unique_ptr<Pack> pack = Pack::open(idx_file);
        if (!pack) return;

        std::vector<WantedObject> wanted;
        for (uint32_t file : files_left()) {
            uint32_t position = pack->find(files_[file].sha);
            if (position != Pack::kNone) wanted.push_back({position, file});
        }
        if (wanted.empty()) return;

        UnpackPlan plan = pack->plan(wanted);
        pack->will_jump_around();
        std::atomic<size_t> next{0};
        run_parallel(splitters_.size(), [&](int thread) {
            DeltaWalker walker(*pack, plan);
            for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < plan.roots.size();) {
                walker.walk(plan.roots[i], [&](uint32_t file, const uint8_t* data, size_t size) {
                    keep(file, thread, data, size);
                });
            }
        });
    }

    // For whatever the packs did not give: loose objects and packs in a format we do not read.
    void read_through_git() {
        std::vector<uint32_t> left = files_left();
        if (left.empty()) return;

        std::string request;
        for (uint32_t file : left) request += to_hex(files_[file].sha) + '\n';
        // Git must not go and download them: in a partial clone that happens one file at a time.
        Git git({"cat-file", "--batch", "--buffer"}, std::move(request), Git::kNoFetch | (partial_ ? Git::kQuiet : 0));

        char* header = nullptr;
        size_t capacity = 0;
        Buffer content;
        for (uint32_t file : left) {
            // <sha> blob <size>
            ssize_t length = read_until('\n', &header, &capacity, git.out());
            const char* type = length > 41 ? header + 41 : "";
            if (strncmp(type, "blob ", 5) != 0)
                die(partial_ ? std::string(kPartialClone) : "git cannot read file " + to_hex(files_[file].sha));

            content.resize(strtoull(type + 5, nullptr, 10));
            size_t got = fread(content.data.get(), 1, content.size, git.out());
            if (got != content.size || fgetc(git.out()) != '\n') die("unexpected output from git cat-file");
            keep(file, 0, content.data.get(), content.size);
        }
        free(header);
        if (git.wait() != 0) die("git cat-file failed");
    }

    const std::vector<FileVersion>& files_;
    ChangeComparer& comparer_;
    bool partial_;  // a partial clone, where a file can be missing
    std::vector<LineSplitter> splitters_;
    std::vector<uint8_t> done_;  // a byte each, so threads can set them side by side
};

// glibc keeps memory that was freed. This gives it back, and later larger pieces go back at once.
void give_memory_back() {
#ifdef __GLIBC__
    malloc_trim(0);
    mallopt(M_MMAP_THRESHOLD, 128 * 1024);
#endif
}

}  // namespace

void build_segment(const Repository& repo, const std::vector<Sha>& commits, const std::string& path, int threads) {
    bool partial = is_partial_clone(repo.objects_dir);
    NewHistory history = read_history(commits, threads, partial);
    // For a handful of files, starting threads takes longer than the work itself.
    threads = std::clamp<size_t>(history.files.size() / 32, 1, threads);

    ScratchFile scratch(path + ".scratch");
    LineStore lines(scratch);
    PostingStore postings(scratch, threads);
    {
        ChangeComparer comparer(history, postings, threads);
        give_memory_back();
        FileReader(history.files, lines, comparer, threads, partial).read(repo);
    }
    lines.finish();
    write_segment(path, lines, postings, history.contents, threads);
}

void merge_segments(const std::vector<const Segment*>& segments, const std::string& path, int threads) {
    // First all lines, so the memory for finding them is free again before the postings come.
    ScratchFile scratch(path + ".scratch");
    LineStore lines(scratch);
    std::vector<std::vector<uint32_t>> ids(segments.size());
    for (size_t s = 0; s < segments.size(); s++) {
        const uint8_t* text = segments[s]->text();
        const uint8_t* end = text + segments[s]->text_size();
        while (text < end) {
            size_t length = static_cast<const uint8_t*>(memchr(text, '\n', end - text)) - text;
            ids[s].push_back(lines.add(hash_line(text, length), text, length));
            text += length + 1;
        }
        if (ids[s].size() != segments[s]->line_count()) die(kDamaged);
    }
    lines.finish();

    SegmentContents contents;
    PostingStore postings(scratch, 1);
    std::unordered_map<std::string, uint32_t> path_numbers;
    auto path_number = [&](std::string_view name) {
        auto [found, is_new] = path_numbers.try_emplace(std::string(name), contents.paths.size());
        if (is_new) contents.paths.emplace_back(name);
        return found->second;
    };

    for (size_t s = 0; s < segments.size(); s++) {
        const Segment& segment = *segments[s];
        uint32_t first_change = contents.changes.size();
        uint32_t first_commit = contents.commits.size();

        if (segment.line_count() > 0) {
            PostingReader reader = segment.postings(0);
            for (uint32_t line = 0; line < segment.line_count(); line++) {
                uint32_t id = ids[s][line];
                reader.read_line([&](uint32_t change, int32_t delta) {
                    postings.add(0, {id, first_change + change, delta});
                });
            }
        }
        for (uint64_t i = 0; i < segment.change_count(); i++) {
            Change change = segment.change(i);
            contents.changes.push_back({first_commit + change.commit, path_number(segment.path(change.path)),
                                        path_number(segment.path(change.old_path))});
        }
        for (uint32_t i = 0; i < segment.commit_count(); i++) {
            std::span<const Sha> parents = segment.parents(i);
            contents.commits.push_back({segment.sha(i), segment.time(i), {parents.begin(), parents.end()},
                                        std::string(segment.info(i))});
        }
    }

    write_segment(path, lines, postings, contents, threads);
}
