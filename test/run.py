"""Tests git-dig against git on small repositories full of odd cases, then on damaged files.

usage: test/run.py <git-dig> [damaged files per kind]
"""
import datetime
import fnmatch
import json
import os
import pathlib
import posixpath
import queue
import random
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

import terminal

WINDOWS = sys.platform == "win32"

GIT_DIG = os.path.abspath(sys.argv[1])
ROUNDS = int(sys.argv[2]) if len(sys.argv) > 2 else 300
SEED = int(os.environ.get("SEED", 1))

ENV = dict(
    os.environ,
    GIT_CONFIG_GLOBAL="/dev/null",
    GIT_CONFIG_SYSTEM="/dev/null",
    GIT_AUTHOR_NAME="test",
    GIT_AUTHOR_EMAIL="test@example.com",
    GIT_COMMITTER_NAME="test",
    GIT_COMMITTER_EMAIL="test@example.com",
    ASAN_OPTIONS="exitcode=99:hard_rss_limit_mb=1500",
    UBSAN_OPTIONS="exitcode=99",
    TSAN_OPTIONS="exitcode=99",
)
ENV.pop("NO_COLOR", None)
if WINDOWS:
    ENV["LC_ALL"] = "C"  # otherwise git takes the letters from the settings of the machine

work = os.path.realpath(tempfile.mkdtemp(prefix="git-dig-test-")).replace(os.sep, "/")
# The live search and the pager need sh. Git for Windows has its own.
SHELL = subprocess.check_output(["git", "--exec-path"]).decode().strip() + "/../../../usr/bin/sh.exe" if WINDOWS else "/bin/sh"
GIT_VERSION = tuple(int(n) for n in re.findall(r"\d+", subprocess.check_output(["git", "--version"]).decode())[:2])


def git(repo, *args, stdin=None, **env):
    run = subprocess.run(["git", "-C", repo, *args], env=dict(ENV, **env), input=stdin, check=True, capture_output=True)
    return run.stdout


def dig(repo, *args, **env):
    return subprocess.run([GIT_DIG, "-C", repo, *args], env=dict(ENV, **env), capture_output=True)


def on_terminal(repo, *args, rows=1000, **env):
    """Runs git-dig on a terminal with this many lines. Gives its exit status and what appeared there."""
    status, seen = terminal.run([GIT_DIG, "-C", repo, *args], dict(ENV, **env), rows)
    return status, seen.decode(errors="replace")


def remove(path):
    """Git makes its files read-only, and then Windows does not remove them."""
    os.chmod(path, 0o666)
    os.remove(path)


def remove_folder(path):
    shutil.rmtree(path, onerror=lambda _, name, error: remove(name))


def fail(message):
    print("FAILED " + message)
    print("files are kept in", work, flush=True)
    os._exit(1)


def ok(message):
    print(f"ok: {message}\n", end="", flush=True)  # in one piece, because several parts print at the same time


def expect(name, run, code, message=b""):
    if run.returncode != code or message not in run.stdout + run.stderr:
        fail(f"{name}: exit {run.returncode}\n{run.stderr.decode(errors='replace')[-2000:]}")


def url_of(repo):
    """Given a path git clone would copy everything."""
    return pathlib.Path(repo).as_uri()


def in_parallel(work, items):
    with ThreadPoolExecutor(8) as pool:
        return list(pool.map(work, items))


def found(repo, string, *options, paths=(), **env):
    """The commits git-dig finds, as a list of hashes."""
    run = dig(repo, "--hashes", *options, "-e", string, "--", *paths, **env)
    hashes = run.stdout.decode().split()
    expect(f"search for {string[:20]!r}", run, 0 if hashes else 1)
    return hashes


# What git calls the options of git-dig.
IN_GIT = {"-i": "-i", "-E": "--pickaxe-regex", "--all": "--all"}


def same_as_git(repo, strings, what, *options, **env):
    def compare(string):
        wanted = git(repo, "log", *[IN_GIT[option] for option in options], "-S" + string, "--format=%H", **env).decode().split()
        for threads in "1", "4":
            got = found(repo, string, "-j", threads, *options, **env)
            if got != wanted:
                fail(f"{what}, {' '.join(options)} {string[:30]!r}: git finds {len(wanted)} commits, "
                     f"git-dig {len(got)} or in another order")
    in_parallel(compare, strings)


def commit(repo, files, message="change", **env):
    for name, content in files.items():
        path = os.path.join(repo, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(content)
    git(repo, "add", "-A")
    git(repo, "commit", "-q", "--allow-empty", "-m", message, **env)


STRINGS = ["needle", "last needle", "aa", "a", "abc", "cab", "z", "zneedle", "yneedle", "needle3", "item 19",
           "Subproject commit", "1212", "\r", "side", "nothing here", "-n", "--help",
           "x" * (30000 if WINDOWS else 100000)]  # Windows has a limit for all arguments together
# With -i git itself takes minutes to look for a string as long as that one.
OTHER_CASE = [string.upper() for string in STRINGS if len(string) < 1000] + ["Needle", "aB", "SubProject"]


def odd_cases(repo):
    """Makes the repository in steps, so the index has to follow along."""
    os.mkdir(repo)
    git(repo, "init", "-q", "-b", "main")
    commit(repo, {"a.txt": b"one needle\ntwo\n", "empty": b"", "crlf": b"needle\r\nx\r\n", "noeol": b"last needle"})
    yield "the first commit"
    commit(repo, {"noeol": b"last needle\n"}, "only adds a newline")
    commit(repo, {"a.txt": b"two\none needle\n"}, "only moves a line")
    commit(repo, {"binary": b"\0\1needle\0\xff\xfe\n\0", "options": b"-n --help\n"})
    yield "three small commits"
    # Lines longer than a 64 KB block, with matches on every block border.
    commit(repo, {"long": b"a" * 150001, "min.js": b"abc" * 70000 + b"\n"})
    commit(repo, {"long": b"a" * 150000}, "same number of non-overlapping aa")
    commit(repo, {"min.js": b"abc" * 70001 + b"\n"})
    commit(repo, {"late.js": b"z" * 200000 + b"needle" + b"y" * 200000 + b"needle\n"})
    commit(repo, {"late.js": b"z" * 200000 + b"needle" + b"y" * 200000 + b"\n"})
    yield "long lines"
    git(repo, "mv", "a.txt", "renamed.txt")
    commit(repo, {}, "rename")
    git(repo, "update-index", "--add", "--cacheinfo", "160000," + "12" * 20 + ",sub")
    git(repo, "commit", "-q", "-m", "submodule")
    git(repo, "checkout", "-q", "-b", "side")
    commit(repo, {"side.txt": b"needle on a side branch\n"})
    git(repo, "checkout", "-q", "main")
    commit(repo, {"many": b"needle\n" * 300, "dir/deep/file.c": b"int needle;\n"})
    git(repo, "merge", "-q", "side", "-m", "merge")
    yield "a rename, a submodule and a merge"
    for i in range(200):
        commit(repo, {"list": b"".join(b"item %d needle%d\n" % (j, j % 7) for j in range(i))})
        if i % 80 == 79:
            yield "a growing list"
    os.remove(os.path.join(repo, "crlf"))
    commit(repo, {}, "delete a file")
    git(repo, "gc", "-q")
    yield "git gc"


# A regex sees one line at a time, so \\s and \\W are only tried where they cannot match a newline.
REGEXES = ["needle$", "^last", "^a+$", "(abc)+", "n.{4}e", "needle[0-6]", "item 1?9 ", "\\bneedle\\b", "needle|item 7",
           "z(needle)?y", "-+help", "\\w needle", "[[:digit:]]{3} n", "item (.)\\1 ", "[^a-z ]needle", "lat?st n*eedle", "x*nothing"]


def updated_in_steps(repo):
    for step in odd_cases(repo):
        same_as_git(repo, STRINGS, "after " + step)
    same_as_git(repo, OTHER_CASE, "without regard to case", "-i")
    same_as_git(repo, REGEXES, "a regex", "-E")
    same_as_git(repo, [regex.replace("needle", "NeeDLE") for regex in REGEXES], "a regex without regard to case", "-E", "-i")

    # Updating in steps must lead to the same index as building it in one go.
    in_steps = [dig(repo, "-e", string).stdout for string in STRINGS]
    expect("rebuild", dig(repo, "--rebuild"), 0)
    if in_steps != [dig(repo, "-e", string).stdout for string in STRINGS]:
        fail("an index that was updated in steps prints something else than a fresh one")
    same_as_git(repo, STRINGS, "after a rebuild")


def letters(repo):
    """What counts as the same letter depends on the locale. git-dig has to agree with git about that."""
    os.mkdir(repo)
    git(repo, "init", "-q", "-b", "main")
    lines = ["caf\u00e9", "CAF\u00c9", "ma\u017ft", "MAST", "\u0131n", "stra\u00dfe", "\u212aelvin", "kelvin", "\u00e9\u00e9n",
             "\u0391\u03b2\u03b3", "\u03b1\u0392\u0393", "a+b", "A+B (c)", "\u00e9*"]
    for i, line in enumerate(lines):
        commit(repo, {"f%d" % i: line.encode() + b"\n"})
    commit(repo, {"latin": "caf\u00e9 \u00c9\n".encode("latin-1"), "half": b"caf\xc3\nmast\xe2\x84\n"})
    strings = ["caf\u00e9", "CAF\u00c9", "mast", "MA\u017fT", "in", "kelvin", "\u212a", "\u00c9\u00c9n", "stra\u00dfe", "\u03b1\u03b2\u03b3", "a+B",
               "B (", "\u00c9*"]
    regexes = ["caf.$", "^caf..?$", "\u00e9+n", "[\u00e9]", "m.st", "s", "i", "k.*n", "\u00e9*n", "[[:alpha:]]{4}", "\\w\u00e9", "\u03b1|\u0392", "a\\+b"]
    # An old git that was built without translations, such as 2.34, does not look at the locale.
    in_c, in_utf8 = [git(repo, "log", "-i", "-SCAF\u00c9", LC_ALL=name) for name in ("C", "C.UTF-8")]
    for name in ["C"] if in_c == in_utf8 else ["C", "C.UTF-8"]:
        for options in [], ["-i"]:
            same_as_git(repo, strings, "letters with LC_ALL=" + name, *options, LC_ALL=name)
            same_as_git(repo, regexes, "letters with LC_ALL=" + name, "-E", *options, LC_ALL=name)


def moving_head(repo):
    """The history can become shorter or change, not only grow."""
    for place in "main~5", "side", "main~150", "main":
        git(repo, "checkout", "-q", place)
        same_as_git(repo, STRINGS, "at " + place)

    commit(repo, {"new.txt": b"needle before the amend\n"})
    same_as_git(repo, STRINGS, "after a commit")
    commit(repo, {"new.txt": b"amended, the needle is gone\n"})
    git(repo, "reset", "-q", "--soft", "HEAD~2")
    git(repo, "commit", "-q", "-m", "two commits made into one")
    same_as_git(repo, STRINGS, "after rewriting two commits")
    git(repo, "reset", "-q", "--hard", "HEAD~3")
    same_as_git(repo, STRINGS, "after a reset")

    # The index remembers commits that git now throws away for good.
    git(repo, "reflog", "expire", "--expire=now", "--all")
    git(repo, "gc", "-q", "--prune=now")
    commit(repo, {"new.txt": b"a needle after the old commits are gone\n"})
    same_as_git(repo, STRINGS, "after git removed old commits")


def other_layouts(repo):
    commit(repo, {"packed.txt": b"needle in a second pack\n"})
    git(repo, "repack", "-q")
    commit(repo, {"loose.txt": b"needle in a loose object\n"})
    expect("rebuild", dig(repo, "--rebuild"), 0)
    same_as_git(repo, STRINGS, "with two packs and loose objects")

    git(repo, "worktree", "add", "-q", work + "/linked", "side")
    same_as_git(work + "/linked", STRINGS, "in a linked worktree")
    same_as_git(repo + "/dir/deep", STRINGS[:3], "in a subdirectory")

    git(work, "clone", "-q", "--bare", repo, "bare.git")
    same_as_git(work + "/bare.git", STRINGS, "in a bare clone")
    git(work, "clone", "-q", "--depth", "3", url_of(repo), "shallow")
    same_as_git(work + "/shallow", STRINGS, "in a shallow clone")
    shallow_note(work + "/shallow", repo)
    git(work + "/shallow", "fetch", "-q", "--deepen", "4")
    same_as_git(work + "/shallow", STRINGS, "after deepening a shallow clone")


def all_branches(repo):
    """--all takes every ref, like git log --all does, and can be mixed with searches from HEAD."""
    git(repo, "tag", "light", "side")
    git(repo, "tag", "-a", "-m", "a tag", "heavy", "main~40")
    git(repo, "tag", "no-commit", git(repo, "rev-parse", "HEAD:renamed.txt").decode().strip())
    same_as_git(repo, STRINGS, "with tags", "--all")

    git(repo, "checkout", "-q", "--orphan", "island")
    commit(repo, {"island.txt": b"a needle with a history of its own\n"})
    git(repo, "checkout", "-q", "main")
    commit(repo, {"stashed.txt": b"no\n"})
    with open(repo + "/stashed.txt", "wb") as f:
        f.write(b"a needle in the stash\n")
    git(repo, "stash", "-q")
    for options in ["--all"], [], ["--all"]:
        same_as_git(repo, STRINGS, "after a new branch and a stash", *options)
    same_as_git(repo, OTHER_CASE, "in all branches without regard to case", "--all", "-i")

    git(repo, "checkout", "-q", "--detach", "main~3")
    commit(repo, {"detached.txt": b"a needle on no branch\n"})
    same_as_git(repo, STRINGS, "with a detached HEAD", "--all")
    git(repo, "checkout", "-q", "main")
    git(repo, "branch", "-q", "-D", "island")
    git(repo, "stash", "drop", "-q")
    for options in ["--all"], []:
        same_as_git(repo, STRINGS, "after a branch is gone", *options)
    expect("rebuild", dig(repo, "--rebuild", "--all"), 0)
    for options in ["--all"], []:
        same_as_git(repo, STRINGS, "after a rebuild with all branches", *options)


def shallow_note(shallow, full):
    """The commit at which a shallow clone starts seems to add all that is older, and git-dig says so."""
    start = git(shallow, "rev-list", "--max-parents=0", "HEAD").decode().split()
    run = dig(shallow, "needle")
    if len(start) != 1 or start[0][:12].encode() not in run.stdout:
        fail("expected one commit at the start of the shallow clone, and that it holds a needle")
    wanted = ("git-dig: this is a shallow clone. Its history starts at " + start[0][:12] +
              ", so that commit seems to add everything older\n")
    if run.stderr.decode() != wanted:
        fail(f"in a shallow clone git-dig says:\n{run.stderr.decode()}\ninstead of:\n{wanted}")
    silent = {"with --quiet": dig(shallow, "--quiet", "needle"),
              "for a commit that is not at the start": dig(shallow, "needle in a loose object"),
              "in a full clone": dig(full, "needle")}
    for where, run in silent.items():
        if run.returncode != 0 or run.stderr:
            fail(f"a note or an error {where}:\n{run.stderr.decode()}")


def partial_clones(repo):
    """Clones that leave file contents at the remote. Git would fetch those one at a time, so git-dig stops."""
    git(repo, "config", "uploadpack.allowFilter", "true")
    git(repo, "config", "uploadpack.allowAnySHA1InWant", "true")
    for kind in "blob:none", "tree:0":
        clone = work + "/partial-" + kind[:4]
        git(work, "clone", "-q", "--filter=" + kind, url_of(repo), clone)

        def missing():
            objects = git(clone, "rev-list", "--objects", "--missing=print", "HEAD", GIT_NO_LAZY_FETCH="1")
            return sum(line.startswith(b"?") for line in objects.splitlines())

        before = missing()
        run = dig(clone, "needle")
        stopped = run.returncode == 2 and b"run 'git backfill --no-sparse'" in run.stderr and missing() == before
        # Git learned in 2.45 that it can be told not to download. An older one fetches what it misses.
        if before == 0 or (not stopped and (GIT_VERSION >= (2, 45) or run.returncode != 0)):
            fail(f"a search in a clone made with --filter={kind} that misses {before} objects: exit {run.returncode}, "
                 f"{before - missing()} objects downloaded\n{run.stderr.decode(errors='replace')[-2000:]}")
        # Git runs a few times side by side there, and every one of them fails.
        if stopped and run.stderr.count(b"\n") != 1:
            fail(f"more than one message in a clone made with --filter={kind}:\n{run.stderr.decode()}")

        if GIT_VERSION >= (2, 49):
            git(clone, "backfill", "--no-sparse")
        elif stopped:
            continue  # this git has no command that fetches the rest in one go
        same_as_git(clone, STRINGS, "with all files there, in a clone made with --filter=" + kind)


WORDS = ["w%d" % i for i in range(30)]
PATHS = ["%s/f%d.%s" % (folder, i, kind) for folder in ("d0", "d1", "d1/deep") for i in range(3) for kind in ("c", "txt")]


def random_history(repo, commits=400, names=("main", "left", "right")):
    """Random edits on branches that merge now and then, made with git fast-import."""
    rng = random.Random(SEED)
    branches = {name: {} for name in names}
    tips = {}
    stream = []
    time = 1700000000

    def line():
        return " ".join(rng.choice(WORDS) for _ in range(rng.randint(1, 3)))

    def edit(files, path=None):
        lines = files.setdefault(path or rng.choice(PATHS), [])
        for _ in range(rng.randint(1, 4)):
            action = rng.random()
            if action < 0.5 or not lines:
                lines.insert(rng.randint(0, len(lines)), line())
            elif action < 0.8:
                del lines[rng.randrange(len(lines))]
            else:
                lines[rng.randrange(len(lines))] = line()

    for mark in range(1, commits + 1):
        name = rng.choice(list(branches))
        files = branches[name]
        parents = [tips.get(name, tips.get("main"))]
        if name not in tips:
            files.update({path: list(lines) for path, lines in branches["main"].items()})

        other = rng.choice(list(tips)) if tips else name
        action = rng.random()
        if action < 0.1 and other != name and name in tips:
            parents.append(tips[other])
            files.update({path: list(lines) for path, lines in branches[other].items() if path not in files})
        elif action < 0.15 and files:
            del files[rng.choice(sorted(files))]
        elif action < 0.25 and files:
            # Git will see most of these as a rename, also when a line changes along the way.
            path = rng.choice(PATHS)
            files[path] = files.pop(rng.choice(sorted(files)))
            if rng.random() < 0.5:
                edit(files, path)
        else:
            for _ in range(rng.randint(1, 3)):
                edit(files)

        # Equal times and clocks that run backwards, because git orders the log by time.
        time += rng.choice([0, 0, 1, 7, -3])
        stream.append("commit refs/heads/%s\nmark :%d\ncommitter test <test@example.com> %d +0000\ndata 6\nchange\n"
                      % (name, mark, time))
        if parents[0]:
            stream.append("from :%d\n" % parents[0])
        stream += ["merge :%d\n" % parent for parent in parents[1:]]
        stream.append("deleteall\n")
        for path, lines in sorted(files.items()):
            content = "".join(text + "\n" for text in lines)
            if lines and mark % 5 == 0:
                content = content[:-1]  # no newline at the end of the file
            stream.append("M 100644 inline %s\ndata %d\n%s\n" % (path, len(content), content))
        tips[name] = mark

    os.mkdir(repo)
    git(repo, "init", "-q", "-b", "main")
    git(repo, "fast-import", "--quiet", stdin="".join(stream).encode())


def random_strings():
    rng = random.Random(SEED + 1)
    pairs = [rng.choice(WORDS) + " " + rng.choice(WORDS) for _ in range(15)]
    return WORDS + pairs + ["w", "1", " ", "2 w", "w1 w1", "9 w2"]


RANDOM_REGEXES = ["w1 w[0-9]+", "^w2", "w3$", "(w1|w2) w5", "w1|w25", "w(1|2){2}", "[^w]w9", "w.? w", "\\bw7\\b", "w1.*w2",
                  "(w[0-9]) \\1", "w1?2", "9+ w[^1]", "[0-9]", "w2+", "^w1$|^w2$", "\\<w1", "w1\\>", "(w[0-9]+ ?){3}"]


def follows_random_history(repo):
    random_history(repo)
    strings = random_strings()
    depth = int(git(repo, "rev-list", "--count", "--first-parent", "main"))
    git(repo, "symbolic-ref", "HEAD", "refs/heads/step")
    for back in depth * 2 // 3, depth // 3, 5, 1, 0:
        git(repo, "update-ref", "refs/heads/step", "main~%d" % back)
        same_as_git(repo, strings if back == 0 else strings[::3], "random history, %d commits before the end" % back)
    for branch in "left", "right", "main":
        git(repo, "symbolic-ref", "HEAD", "refs/heads/" + branch)
        same_as_git(repo, strings[::3], "random history, on " + branch)
        same_as_git(repo, strings[::3], "random history, on " + branch, "--all")
    same_as_git(repo, RANDOM_REGEXES, "random history", "-E", "--all")
    same_as_git(repo, [text.upper().replace("\\B", "\\b") for text in RANDOM_REGEXES], "random history", "-E", "-i")
    same_as_git(repo, [string.upper() for string in strings], "random history", "-i")


class Versions:
    """Every change in a history with the lines of the file before and after it, read through git."""

    def __init__(self, repo):
        self.changes = {}  # per commit: (old path, path, lines before, lines after)
        blobs = {"0" * 40: []}
        fields = iter(git(repo, "log", "--raw", "-z", "--no-abbrev", "--format=C%H").split(b"\0"))
        for field in fields:
            field = field.lstrip(b"\n").decode()
            if field.startswith("C"):
                sha = field[1:]
                self.changes[sha] = []
            elif field:
                before, after, kind = field.split()[2:]
                old_path = path = next(fields).decode()
                if kind[0] == "R":
                    path = next(fields).decode()
                self.changes[sha].append((old_path, path, before, after))
                blobs[before] = blobs[after] = None
        names = [name for name, lines in blobs.items() if set(name) != {"0"}]
        contents = git(repo, "cat-file", "--batch", stdin="".join(name + "\n" for name in names).encode())
        at = 0
        for name in names:
            start = contents.index(b"\n", at) + 1
            at = start + int(contents[at:start].split()[2]) + 1
            blobs[name] = contents[start:at - 1].decode().splitlines()
        blobs["0" * 40] = []
        for sha, changes in self.changes.items():
            self.changes[sha] = [(old, new, blobs[before], blobs[after]) for old, new, before, after in changes]


def added_and_removed(repo, versions):
    """With --added and --removed only the commits after which there are more matches, or fewer."""
    def compare(string):
        for paths in [], ["d1"], ["*.txt"]:
            totals = {}
            for sha, changes in versions.changes.items():
                for old, new, before, after in changes:
                    if not paths or any(name.startswith("d1/") if paths == ["d1"] else name.endswith(".txt") for name in (old, new)):
                        difference = sum(line.count(string) for line in after) - sum(line.count(string) for line in before)
                        totals[sha] = totals.get(sha, 0) + difference
            for option, wanted in ("--added", lambda total: total > 0), ("--removed", lambda total: total < 0):
                if found(repo, string, option, paths=paths) != [sha for sha, total in totals.items() if wanted(total)]:
                    fail(f"{option} {string!r} in {paths} is not what the files say")
    in_parallel(compare, random_strings()[::2])


def who_added_it(repo):
    """--removed tells who had added a line. In a history without merges git blame has to agree.

    Not about a line that was in one file twice: the index does not know which of the two went away first."""
    random_history(repo, names=["main"])
    versions = Versions(repo)
    added_and_removed(repo, versions)
    twice = {line for changes in versions.changes.values() for *_, after in changes for line in after if after.count(line) > 1}

    def blame(sha, path, text):
        """The commits that git blame names for this line. Some of them only moved it within its file, or
        put a newline behind it at the end. Those are left out, because they did not add it."""
        commits = []
        for line in git(repo, "blame", "--line-porcelain", sha + "^", "--", path).decode().splitlines():
            if re.match("[0-9a-f]{40} ", line):
                blamed = line[:40]
            elif line.startswith("filename "):
                name = line[len("filename "):]
            elif line == "\t" + text:
                commits += [blamed for old, new, before, after in versions.changes[blamed]
                            if new == name and before.count(text) < after.count(text)]
        return commits

    def compare(string):
        checked = 0
        for result in dig(repo, "--removed", "--json", string).stdout.splitlines():
            result = json.loads(result)
            for line in result["lines"]:
                if line["type"] == "added":
                    continue
                if "added_by" not in line:
                    fail(f"nobody added {line} in {result['commit']}")
                if line["text"] in twice:
                    continue
                blamed = blame(result["commit"], line.get("old_path", line["path"]), line["text"])
                if blamed and line["added_by"]["commit"] not in blamed:
                    fail(f"{line} was added by {blamed}, says git blame of {result['commit']}^")
                checked += len(blamed) > 0
        return checked
    return sum(in_parallel(compare, WORDS))


def longest_agrees(repo):
    """--longest gives what --removed gives, sorted by the time between the two commits."""
    times = dict(line.split() for line in git(repo, "log", "--format=%H %ct").decode().splitlines())

    def compare(string):
        wanted = []
        for result in dig(repo, "--removed", "--json", string).stdout.splitlines():
            result = json.loads(result)
            if result["more_lines"]:
                return 0  # then --removed does not show enough to compare with
            added = [line["text"].strip() for line in result["lines"] if line["type"] == "added"]
            aged = []
            for line in result["lines"]:
                if line["type"] == "removed":
                    known = "added_by" in line
                    aged.append((max(0, int(times[result["commit"]]) - int(times[line["added_by"]["commit"]])) if known else -1, line))
                    if known and line["days"] != aged[-1][0] // 86400:
                        fail(f"{line} in {result['commit']} was there for {aged[-1][0]} seconds")
            aged.sort(key=lambda pair: -pair[0])
            gone = []
            for age, line in aged:
                if line["text"].strip() in added:
                    added.remove(line["text"].strip())
                else:
                    gone.append((age, line))
            gone = gone or aged
            wanted.append((gone[0][0], result["commit"], [line for _, line in gone]))
        wanted.sort(key=lambda entry: -entry[0])
        got = [json.loads(line) for line in dig(repo, "--longest", "--json", string).stdout.splitlines()]
        if [(result["commit"], result["lines"]) for result in got] != [entry[1:] for entry in wanted]:
            fail(f"--longest {string!r} gives {got}\ninstead of {wanted}")
        return len(wanted)
    return sum(in_parallel(compare, random_strings()))


def limited_to_paths(repo):
    """With paths git-dig shows the commits for which git log -S names a file in one of them."""
    os.makedirs(repo + "/d1/deep", exist_ok=True)
    cases = [(".", ["d0"]), (".", ["d1/deep/f1.c"]), (".", ["*.txt"]), (".", ["d0/f0.c", "d1/f2.txt"]),
             ("d1", ["."]), ("d1", ["deep", "../d0/f1.txt"]), ("d1/deep", ["../.."]), (".", ["nothing"]), (".", ["d1/f"]),
             (".", ["d?/f[12].c"]), (".", ["d[!0]*[0-1].*t"]), ("d1", ["*p/f*c", "[]x]*"])]
    for string in "w1", "w22 w", " ":
        commits = []
        for field in git(repo, "log", "-S" + string, "--raw", "-z", "--no-abbrev", "--format=C%H").split(b"\0"):
            field = field.lstrip(b"\n").decode()
            if field.startswith("C"):
                commits.append((field[1:], []))
            elif field and not field.startswith(":"):
                commits[-1][1].append(field)

        for folder, paths in cases:
            patterns = [posixpath.normpath(posixpath.join(folder, path)) for path in paths]

            def wanted(name):
                return any(p == "." or name == p or name.startswith(p + "/") or fnmatch.fnmatchcase(name, p)
                           for p in patterns)

            expected = [sha for sha, names in commits if any(wanted(name) for name in names)]
            if found(os.path.join(repo, folder), string, paths=paths) != expected:
                fail(f"{string!r} limited to {paths} in {folder}: not the {len(expected)} commits git names")
            if WINDOWS and found(os.path.join(repo, folder), string, paths=[path.replace("/", "\\") for path in paths]) != expected:
                fail(f"{string!r} limited to {paths} in {folder}: something else with backslashes")


def readable_output(repo):
    os.mkdir(repo)
    git(repo, "init", "-q", "-b", "main")
    ada = dict(GIT_AUTHOR_NAME="Ada Lovelace", GIT_AUTHOR_DATE="2024-03-01T12:00:00+0000")
    grace = dict(GIT_AUTHOR_NAME="Grace Hopper", GIT_AUTHOR_DATE="2024-03-02T12:00:00+0000")
    many = b"".join(b"hello %d\n" % i for i in range(10))
    commit(repo, {"hello.txt": b"say hello world\nbye\n", "many.txt": many}, "add greetings", **ada)
    long_line = b"x" * 500 + b" hello " + b"y" * 500 + b"\n"
    commit(repo, {"hello.txt": b"bye\n", "ctl.txt": b"\thello\x1b[2J\n", "src/long.txt": long_line}, "move the greeting", **grace)
    moved = b"".join(b"hello %d\n" % i for i in range(1, 10)) + b"hello 0\nhello again\n"
    commit(repo, {"many.txt": moved}, "move a line and add one", **ada)
    first, second, third = (git(repo, "rev-parse", "--short=12", rev).decode().strip() for rev in ("HEAD~2", "HEAD~1", "HEAD"))

    newest = (f"{third} 2024-03-01 move a line and add one (Ada Lovelace)\n"
              "  + many.txt: hello again\n")
    middle = (f"{second} 2024-03-02 move the greeting (Grace Hopper)\n"
              "  + ctl.txt: hello?[2J\n"
              "  - hello.txt: say hello world\n"
              f"  + src/long.txt: ...{'x' * 59} hello {'y' * 134}...\n")
    oldest = (f"{first} 2024-03-01 add greetings (Ada Lovelace)\n"
              "  + hello.txt: say hello world\n"
              + "".join(f"  + many.txt: hello {i}\n" for i in range(5))
              + "  ... 5 more lines\n")
    for options, wanted in ([], newest + middle + oldest), (["-n", "1"], newest), (["--reverse"], oldest + middle + newest), \
            (["--reverse", "-n", "2"], oldest + middle), (["-n", "0"], ""):
        got = dig(repo, *options, "hello").stdout.decode()
        if got != wanted:
            fail(f"output with {options}:\n{got}\ninstead of:\n{wanted}")

    colored = dig(repo, "--color", "hello").stdout.decode()
    if f"\033[33m{second}\033[m" not in colored or "\033[1mhello\033[22m" not in colored:
        fail("no colors with --color")

    hashes = found(repo, "hello")
    def result(sha, date, subject, author, change, lines, more_lines=0):
        return dict(commit=sha, date=date, author=author, subject=subject, change=change, more_lines=more_lines,
                    lines=[dict(type=kind, path=path, text=text, **cut) for kind, path, text, cut in lines])
    wanted = [
        result(hashes[0], "2024-03-01", "move a line and add one", "Ada Lovelace", 1, [("added", "many.txt", "hello again", {})]),
        result(hashes[1], "2024-03-02", "move the greeting", "Grace Hopper", 1,
               [("added", "ctl.txt", "hello\x1b[2J", {}), ("removed", "hello.txt", "say hello world", {}),
                ("added", "src/long.txt", "x" * 59 + " hello " + "y" * 134, dict(cut=True))]),
        result(hashes[2], "2024-03-01", "add greetings", "Ada Lovelace", 11,
               [("added", "hello.txt", "say hello world", {})] + [("added", "many.txt", f"hello {i}", {}) for i in range(5)], 5)]
    got = [json.loads(line) for line in dig(repo, "--json", "hello").stdout.splitlines()]
    if got != wanted:
        fail(f"output with --json:\n{got}\ninstead of:\n{wanted}")

    headers = "".join(block.splitlines(True)[0] for block in (newest, middle, oldest))
    got = dig(repo, "--oneline", "hello").stdout.decode()
    if got != headers:
        fail(f"output with --oneline:\n{got}\ninstead of:\n{headers}")


def easy_to_read(repo):
    """On a terminal there is room between the commits, and the last line tells how long it took."""
    def check(arguments, wanted, status=0, **env):
        code, seen = on_terminal(repo, *arguments, **env)
        seen = re.sub(r" \(\d+ years ago\)", " (AGE)", re.sub(r"in \d+\.\d+ s\n", "in TIME\n", seen))
        if (code, seen) != (status, wanted):
            fail(f"on a terminal {arguments} exits with {code} and prints:\n{seen}\ninstead of:\n{wanted}")

    first, second, third = (git(repo, "rev-parse", "--short=12", rev).decode().strip() for rev in ("HEAD~2", "HEAD~1", "HEAD"))
    newest = f"{third}  move a line and add one\n  Ada Lovelace, 2024-03-01 (AGE)\n  many.txt\n  + hello again\n"
    middle = (f"{second}  move the greeting\n  Grace Hopper, 2024-03-02 (AGE)\n  ctl.txt\n  + hello?[2J\n"
              f"  hello.txt\n  - say hello world\n  src/long.txt\n  + ...{'x' * 59} hello {'y' * 134}...\n")
    oldest = (f"{first}  add greetings\n  Ada Lovelace, 2024-03-01 (AGE)\n  hello.txt\n  + say hello world\n  many.txt\n"
              + "".join(f"  + hello {i}\n" for i in range(5)) + "  ... 5 more lines\n")
    everything = newest + "\n" + middle + "\n" + oldest
    check(["--no-color", "hello"], everything + "\n3 commits, searched 3 in TIME\n")
    check(["--no-color", "--first", "hello"], oldest + "\n1 of 3 commits, searched 3 in TIME\n")
    check(["--no-color", "say", "hello", "world"],
          f"{second}  move the greeting\n  Grace Hopper, 2024-03-02 (AGE)\n  hello.txt\n  - say hello world\n\n"
          f"{first}  add greetings\n  Ada Lovelace, 2024-03-01 (AGE)\n  hello.txt\n  + say hello world\n\n2 commits, searched 3 in TIME\n")
    check(["--no-color", "--quiet", "-n", "1", "hello"], newest)
    for option in "--hashes", "--json":
        check([option, "hello"], dig(repo, option, "hello").stdout.decode(), rows=2, GIT_PAGER="sed 's/^/paged /'")
    check(["-n", "0", "hello"], "", 1)
    check(["--no-color", "--oneline", "-n", "1", "hello"],
          dig(repo, "--oneline", "-n", "1", "hello").stdout.decode() + "\n1 of 3 commits, searched 3 in TIME\n")
    colored = on_terminal(repo, "hello")[1]
    if re.sub(r"\033\[\d*m", "", colored).splitlines()[:3] != on_terminal(repo, "--no-color", "hello")[1].splitlines()[:3] or \
            f"\033[33m{third}\033[m" not in colored or "\033[1mhello\033[22m" not in colored:
        fail(f"on a terminal the colors are:\n{colored}")

    # What does not fit goes to the pager of git, and the last line stays on the screen.
    paged = "".join(f"paged {line}\n" for line in everything.splitlines())
    last = "\n3 commits, searched 3 in TIME\n"
    pager = "sed 's/^/paged /'"
    check(["--no-color", "hello"], paged + last, rows=10, GIT_PAGER=pager)
    check(["--no-color", "hello"], everything + last, rows=100, GIT_PAGER=pager)
    check(["--no-color", "hello"], everything + last, rows=10, GIT_PAGER="cat")
    code, seen = on_terminal(repo, "--no-color", "hello", rows=10, GIT_PAGER="no-such-pager")
    if code != 0 or everything.splitlines()[0] not in seen:
        fail(f"with a pager that does not exist it prints:\n{seen}")

    # Silence would leave you guessing. In a script nothing changes.
    check(["nowhere"], "git-dig: nothing found for 'nowhere' on this branch. "
          "Try -i to ignore upper and lower case, or --all to search every branch\n", 1)
    check(["nowhere", "-i"], "git-dig: nothing found for 'nowhere' on this branch. Try --all to search every branch\n", 1)
    check(["nowhere", "-i", "--all"], "git-dig: nothing found for 'nowhere'\n", 1)
    check(["nowhere", "src"], "git-dig: nothing found for 'nowhere src'. To search only in src, put -- before it\n", 1)
    check(["nowhere", "--quiet"], "", 1)
    check(["nowhere", "--removed", "-i", "--all"], "git-dig: nothing found for 'nowhere'\n", 1)
    check(["--removed", "hello", "again"], "git-dig: no commit on this branch removed 'hello again'. "
          "Leave out --removed to see the commit that added or moved it\n", 1)
    check(["--removed", "--all", "hello", "--", "many.txt"], "git-dig: no commit removed 'hello' in these files. "
          "Leave out --removed to see the 2 commits that added or moved it\n", 1)
    run = dig(repo, "nowhere")
    if run.returncode != 1 or run.stdout or run.stderr:
        fail("in a script it is not silent when nothing is found")
    for easy, full in (["--first", "hello"], ["--reverse", "-n", "1", "hello"]), (["--first", "-n", "2", "hello"], ["--reverse", "-n", "2", "hello"]), \
            (["say", "hello", "-n", "1", "world"], ["-n", "1", "say hello world"]):
        if dig(repo, *easy).stdout != dig(repo, *full).stdout or not dig(repo, *full).stdout:
            fail(f"{easy} and {full} give different answers")

    # Just git dig starts the live search, or shows how to begin if there is no fzf.
    seen_by_fzf = work + "/fzf-on-a-terminal"
    code, seen = on_terminal(repo, PATH=tools + os.pathsep + ENV["PATH"], SEEN=seen_by_fzf)
    if code != 0 or not os.path.exists(seen_by_fzf):
        fail(f"git dig on its own does not start the live search:\n{seen}")
    code, seen = on_terminal(repo, PATH=only_git())
    if code != 2 or "git dig --first 'parse_config('" not in seen or "the live search needs fzf, " not in seen:
        fail(f"git dig on its own without fzf exits with {code} and prints:\n{seen}")


def ages(repo):
    os.mkdir(repo)
    git(repo, "init", "-q", "-b", "main")
    today = datetime.date.today()
    wanted = {0: " (today)", 1: " (yesterday)", 2: " (2 days ago)", 13: " (13 days ago)", 14: " (2 weeks ago)", 60: " (8 weeks ago)",
              61: " (2 months ago)", 730: " (24 months ago)", 731: " (2 years ago)", 4000: " (10 years ago)", -5: ""}
    for days in wanted:
        date = today - datetime.timedelta(days)
        commit(repo, {f"{days}.txt": b"age\n"}, f"{days} days", GIT_AUTHOR_DATE=f"{date}T12:00:00+0000", GIT_AUTHOR_NAME="Ada")
    seen = on_terminal(repo, "--no-color", "age")[1]
    for days, text in wanted.items():
        line = f"  {days} days\n  Ada, {today - datetime.timedelta(days)}{text}\n"
        if line not in seen:
            fail(f"on a terminal a commit of {days} days ago is not shown as {line!r}:\n{seen}")


def only_removed(repo):
    """What came in with a merge has no commit that added it, because merges are skipped."""
    os.mkdir(repo)
    git(repo, "init", "-q", "-b", "main")
    commit(repo, {"a.txt": b"a\n"})
    git(repo, "checkout", "-q", "-b", "side")
    commit(repo, {"b.txt": b"b\n"})
    git(repo, "checkout", "-q", "main")
    git(repo, "merge", "-q", "--no-ff", "--no-commit", "side")
    commit(repo, {"c.txt": b"from nowhere\n"}, "merge")
    commit(repo, {"c.txt": b"\n"}, "remove it")
    wanted = "git-dig: no commit on this branch added 'from nowhere'. Leave out --added to see the commit that removed or moved it\n"
    got = on_terminal(repo, "--added", "from nowhere")
    if got != (1, wanted):
        fail(f"--added for something that was only removed prints {got}")
    if dig(repo, "--longest", "nowhere").stdout != dig(repo, "--removed", "nowhere").stdout or not dig(repo, "--longest", "nowhere").stdout:
        fail("--longest does not show a line of which nobody knows who had added it")


def odd_bytes_in_json(repo):
    """JSON has to be valid whatever is in a file. What is not UTF-8 becomes the replacement character."""
    texts = [b"q \"quoted\" \\ back", b"q tab\tnul\0end", b"q latin \xe9", "q \u00e9 \u20ac \U0001f600".encode(), b"q cut \xe2\x82",
             b"q overlong \xc0\xaf", b"q surrogate \xed\xa0\x80", b"q too high \xf4\x90\x80\x80", b"q del \x7f \r"]
    for i, text in enumerate(texts):
        commit(repo, {f"odd{i}": text + b"\n"}, 'a "subject" \\ too')
    run = dig(repo, "--json", "--reverse", "-E", "^q ")
    got = [json.loads(line.decode())["lines"][0]["text"] for line in run.stdout.splitlines()]
    # Python makes one replacement character of a character that is cut off, git-dig one per byte.
    wanted = [re.sub("\ufffd+", "\ufffd", text.decode(errors="replace")) for text in texts]
    if [re.sub("\ufffd+", "\ufffd", text) for text in got] != wanted:
        fail(f"--json gives these lines:\n{got}\ninstead of:\n{wanted}")


def removed_lines(repo):
    """--removed names the commit that had added each line, also if the file had another name then."""
    os.mkdir(repo)
    git(repo, "init", "-q", "-b", "main")
    people = {name: dict(GIT_AUTHOR_NAME=name, GIT_AUTHOR_DATE="2024-03-01T12:00:00+0000") for name in ("Ada", "Grace", "Linus")}
    body = b"".join(b"int f%d(void);\n" % i for i in range(20))
    commit(repo, {"util.c": b"int helper(void);\nint helper_two(void);\n" + body}, "add helpers", **people["Ada"])
    git(repo, "mv", "util.c", "base.c")
    commit(repo, {"main.c": b"helper();\n"}, "rename and use", **people["Grace"])
    commit(repo, {"base.c": body + b"int helper_two(void);\nint helper(void);\n"}, "move inside the file", **people["Linus"])
    git(repo, "mv", "base.c", "lib.c")
    commit(repo, {"other.c": b"int moved_call;\n"}, "rename again", **people["Linus"])
    commit(repo, {"lib.c": body, "main.c": b"\n"}, "remove helpers", **people["Linus"])
    os.remove(repo + "/other.c")
    commit(repo, {"lib.c": body + b"int moved_call;\nint one_more;\n"}, "move to another file", **people["Grace"])
    sha = git(repo, "log", "--reverse", "--format=%h", "--abbrev=12").decode().split()

    removal = f"{sha[4]} 2024-03-01 remove helpers (Linus)\n"
    in_lib = ("  - lib.c: int helper(void);\n  - lib.c: int helper_two(void);\n"
              f"    added in {sha[0]} 2024-03-01 add helpers (Ada), stayed less than a day\n")
    in_main = f"  - main.c: helper();\n    added in {sha[1]} 2024-03-01 rename and use (Grace), stayed less than a day\n"
    moved = (f"{sha[5]} 2024-03-01 move to another file (Grace)\n  - other.c: int moved_call;\n"
             f"    added in {sha[3]} 2024-03-01 rename again (Linus), stayed less than a day\n")
    for arguments, wanted in (["helper"], removal + in_lib + in_main), (["helper", "--", "lib.c"], removal + in_lib), \
            (["--oneline", "helper"], removal), (["moved_call"], ""), (["moved_call", "--", "other.c"], moved), (["one_more"], ""):
        got = dig(repo, "--removed", *arguments).stdout.decode()
        if got != wanted:
            fail(f"output with --removed {arguments}:\n{got}\ninstead of:\n{wanted}")
    seen = re.sub(r" \(\d+ years ago\)", "", on_terminal(repo, "--no-color", "--quiet", "--removed", "helper")[1])
    wanted = (f"{sha[4]}  remove helpers\n  Linus, 2024-03-01\n  lib.c\n  - int helper(void);\n  - int helper_two(void);\n"
              f"    added by Ada, 2024-03-01 in {sha[0]}, stayed less than a day\n  main.c\n  - helper();\n"
              f"    added by Grace, 2024-03-01 in {sha[1]}, stayed less than a day\n")
    if seen != wanted:
        fail(f"--removed on a terminal prints:\n{seen}\ninstead of:\n{wanted}")
    line = json.loads(dig(repo, "--removed", "--json", "helper").stdout)["lines"][0]
    if line["added_by"] != dict(commit=git(repo, "rev-parse", sha[0]).decode().strip(), date="2024-03-01", author="Ada", subject="add helpers"):
        fail(f"--removed --json gives this line:\n{line}")


def longest_first(repo):
    """--longest sorts by how long a line was there, and leaves out what a commit only moved."""
    os.mkdir(repo)
    git(repo, "init", "-q", "-b", "main")

    def on(date, files, message, author_date=None):
        commit(repo, files, message, GIT_COMMITTER_DATE=f"{date}T12:00:00+0000", GIT_AUTHOR_DATE=f"{author_date or date}T12:00:00+0000")

    on("2005-04-16", {"a.c": b"\t/* temporary fix */\nint a;\n", "old.c": b"a temporary fix\n"}, "start")
    on("2010-01-01", {"b.c": b"temporary fix 1\ntemporary fix 2\ntemporary fix 3\n"}, "three more", author_date="1980-01-01")
    on("2015-01-02", {"a.c": b"int a;\n", "c.c": b"    /* temporary fix */\n", "old.c": b"\n"}, "move one and remove one")
    on("2016-06-01", {"b.c": b"temporary fix 3\n", "d.c": b"temporary fix 4\n"}, "swap")
    on("2016-05-01", {"d.c": b"\n"}, "a clock that was wrong")
    on("2016-06-20", {"b.c": b"\n"}, "remove the last one")
    on("2017-06-20", {"e.c": b"twice\n" * 3}, "three times")
    on("2017-07-25", {"e.c": b"\n", "f.c": b"twice\n"}, "once")
    sha = git(repo, "log", "--reverse", "--format=%h", "--abbrev=12").decode().split()

    three = f"    added in {sha[1]} 1980-01-01 three more (test), stayed 6 years\n"
    entries = [
        f"{sha[2]} 2015-01-02 move one and remove one (test)\n  - old.c: a temporary fix\n"
        f"    added in {sha[0]} 2005-04-16 start (test), stayed at least 9 years\n",
        f"{sha[5]} 2016-06-20 remove the last one (test)\n  - b.c: temporary fix 3\n" + three,
        f"{sha[3]} 2016-06-01 swap (test)\n  - b.c: temporary fix 1\n  - b.c: temporary fix 2\n" + three,
        f"{sha[4]} 2016-05-01 a clock that was wrong (test)\n  - d.c: temporary fix 4\n"
        f"    added in {sha[3]} 2016-06-01 swap (test), stayed less than a day\n",
    ]
    first_lines = "".join(entry[:entry.index("\n") + 1] for entry in entries)
    twice = (f"{sha[7]} 2017-07-25 once (test)\n  - e.c: twice\n"
             f"    added in {sha[6]} 2017-06-20 three times (test), stayed 5 weeks\n")
    for arguments, wanted in (["temporary fix"], "".join(entries)), (["-n", "1", "temporary fix"], entries[0]), \
            (["--oneline", "temporary fix"], first_lines), (["--removed", "temporary fix", "--", "b.c"], entries[1] + entries[2]), \
            (["--hashes", "-n", "2", "temporary fix"], git(repo, "rev-parse", sha[2], sha[5]).decode()), (["twice"], twice):
        got = dig(repo, "--longest", *arguments).stdout.decode()
        if got != wanted:
            fail(f"output with --longest {arguments}:\n{got}\ninstead of:\n{wanted}")

    seen = on_terminal(repo, "--no-color", "--longest", "-n", "1", "temporary fix")[1]
    if f"    added by test, 2005-04-16 in {sha[0]}, stayed at least 9 years\n\n1 of 4 commits, " not in seen:
        fail(f"--longest on a terminal prints:\n{seen}")
    code, seen = on_terminal(repo, "--longest", "int")
    if code != 1 or not seen.endswith("Leave out --longest to see the commit that added or moved it\n"):
        fail(f"--longest for something that was never removed prints:\n{seen}")


def shows_a_commit(repo):
    """--show prints the commit on one line and, of its diff, the lines around the string."""
    plain = [b"line %d\n" % i for i in range(30)]
    commit(repo, {"big.txt": b"".join(b"old %d\n" % i for i in range(30)), "two.txt": b"".join(plain),
                  "quiet.txt": b"".join(plain), "gone.txt": b"hello and goodbye\n"}, "four files")
    big = [b"new %d\n" % i for i in range(30)]
    big[2] = b"new 2 says hello\n"
    big[22] = b"new 22, hello again\x1b[2J\r\n"
    two = list(plain)
    two[3] = b"line 3 says hello\n"
    two[25] = b"another line\n"
    os.remove(repo + "/gone.txt")
    commit(repo, {"big.txt": b"".join(big), "two.txt": b"".join(two), "quiet.txt": b"".join(plain[:20])},
           "the greeting moves in", GIT_AUTHOR_NAME="Ada Lovelace", GIT_AUTHOR_DATE="2024-03-04T12:00:00+0000")
    full = git(repo, "rev-parse", "HEAD").decode().strip()
    header = f"{full[:12]} 2024-03-04 the greeting moves in (Ada Lovelace)\n"

    # Of the one big hunk only the lines around the two places, of two.txt only the first hunk.
    wanted = (header + "\n"
              "+++ b/big.txt\n"
              "@@ -1,30 +1,30 @@\n"
              "...\n"
              "-old 29\n+new 0\n+new 1\n+new 2 says hello\n+new 3\n+new 4\n+new 5\n"
              "...\n"
              "+new 19\n+new 20\n+new 21\n+new 22, hello again?[2J\n+new 23\n+new 24\n+new 25\n"
              "...\n"
              "--- a/gone.txt\n"
              "@@ -1 +0,0 @@\n"
              "-hello and goodbye\n"
              "+++ b/two.txt\n"
              "@@ -1,7 +1,7 @@\n"
              " line 0\n line 1\n line 2\n-line 3\n+line 3 says hello\n line 4\n line 5\n line 6\n")
    got = dig(repo, "--show", full[:12], "hello").stdout.decode()
    if got != wanted:
        fail(f"--show prints:\n{got}\ninstead of:\n{wanted}")

    colored = dig(repo, "--show", full, "--color", "hello").stdout.decode()
    if not colored.startswith(f"\033[33m{full[:12]}\033[m 2024-03-04 ") or "says \033[7mhello\033[27m" not in colored:
        fail(f"--show --color prints:\n{colored}")
    # The colors are escape codes that end in an m. A string like that must not be marked inside them.
    for string in "hello", "m", "3", "[":
        colored = dig(repo, "--show", full, "--color", string).stdout.decode()
        if re.sub("\033\\[[0-9;]*m", "", colored) != dig(repo, "--show", full, string).stdout.decode():
            fail(f"--show --color {string!r} is not the output without colors plus colors:\n{colored}")

    for options in ["-i", "HELLO"], ["-E", "hel+o"], ["-i", "-E", "HEL+O"], ["-iE", "(S|H)E?.+LO"]:
        if dig(repo, "--show", full[:12], *options).stdout.decode() != wanted:
            fail(f"--show with {options} prints something else than for hello")
    colored = dig(repo, "--show", full, "--color", "-iE", "s.y. |A[GN]").stdout.decode()
    if "\033[7msays \033[27mhello" not in colored or "hello \033[7mag\033[27main" not in colored or "\033[7man\033[27mother" not in colored:
        fail(f"--show --color with a regex prints:\n{colored}")

    run = dig(repo, "--show", full, "no such string")
    if run.returncode != 1 or run.stdout or run.stderr:
        fail(f"--show for a string the commit does not touch: exit {run.returncode}\n{(run.stdout + run.stderr).decode()}")
    expect("--show with an option as commit", dig(repo, "--show", "--output=x", "hello"), 2, b"is not a commit")
    expect("--show without a string", dig(repo, "--show", full), 2, b"needs a search string")
    expect("--show with an unknown commit", dig(repo, "--show", "abcdef123456", "hello"), 2)
    expect("--show with a file", dig(repo, "--show", "HEAD:two.txt", "hello"), 2)
    return full


def compile_fzf(tools):
    """The same stand-in for Windows, where a script cannot be a program. Every Windows has this compiler."""
    with open(tools + "/fzf.cs", "w") as f:
        f.write('''
            using System; using System.IO;
            static class Fzf {
                static string Get(string name) { return Environment.GetEnvironmentVariable(name); }
                static int Main(string[] arguments) {
                    if (arguments[0] == "--version") { Console.WriteLine(Get("FZF_VERSION") ?? "0.67.0 (test)"); return 0; }
                    File.WriteAllText(Get("SEEN"), string.Join("\\n", arguments) + "\\n" + Get("FZF_DEFAULT_COMMAND") + "\\n" + Get("SHELL") + "\\n");
                    return int.Parse(Get("FZF_SAYS") ?? "0");
                }
            }''')
    compiler = os.environ["SYSTEMROOT"] + r"\Microsoft.NET\Framework64\v4.0.30319\csc.exe"
    subprocess.run([compiler, "/nologo", "/out:fzf.exe", "fzf.cs"], cwd=tools, check=True)


def only_git():
    """A folder for the PATH with git and without fzf."""
    if WINDOWS:
        return os.path.dirname(shutil.which("git"))
    folder = tempfile.mkdtemp(prefix="only git ", dir=work)
    os.symlink(shutil.which("git"), folder + "/git")
    return folder


def make_tool_box():
    """A folder with git-dig and a stand-in for fzf. The commands of the live search go through a shell, so its name is hard."""
    tools = work + "/it's a tool box"
    os.mkdir(tools)
    shutil.copy(GIT_DIG, tools)
    if WINDOWS:
        compile_fzf(tools)
        return tools
    with open(tools + "/fzf", "w") as f:
        f.write('#!/bin/sh\n'
                '[ "$1" = --version ] && { echo "${FZF_VERSION-0.67.0 (test)}"; exit; }\n'
                'printf "%s\\n" "$@" "$FZF_DEFAULT_COMMAND" "$SHELL" > "$SEEN"\nexit ${FZF_SAYS:-0}\n')
    os.chmod(tools + "/fzf", 0o755)
    return tools


def live_search(repo, full):
    """Checks the commands that the live search hands to fzf."""
    seen = work + "/fzf-arguments"
    env = dict(ENV, PATH=tools + os.pathsep + ENV["PATH"], SEEN=seen, SHELL="/bin/another-shell")

    def live(*args, where=repo, **more):
        program = os.path.join(tools, os.path.basename(GIT_DIG))
        return subprocess.run([program, "-C", where, "--live", *args], env=dict(env, **more), capture_output=True)

    def shell(command, sha="", typed="", **more):
        # fzf puts these two in the command between single quotes
        for name, value in ("{1}", sha), ("{q}", typed):
            command = command.replace(name, "'" + value.replace("'", "'\\''") + "'")
        run = subprocess.run([shell_of_fzf, "-c", command], cwd=repo, env=dict(env, SHELL=shell_of_fzf, **more), capture_output=True)
        return (run.stdout + run.stderr).decode()

    expect("live search", live("hel", "--", "it's not there", "src"), 0)
    with open(seen) as f:
        arguments = f.read().splitlines()
    option = dict(zip(arguments, arguments[1:]))
    binds = [value for name, value in zip(arguments, arguments[1:]) if name == "--bind"]
    reload = next(bind for bind in binds if bind.startswith("change:reload:"))[len("change:reload:"):]
    enter = next(bind for bind in binds if bind.startswith("enter:execute:"))[len("enter:execute:"):]
    at_start, shell_of_fzf = arguments[-2:]

    in_src = dig(repo, "--oneline", "--color", "hello", "--", "src").stdout.decode()
    if not in_src or shell(reload, typed="hello") != in_src:
        fail(f"the live search lists:\n{shell(reload, typed='hello')}\ninstead of:\n{in_src}")
    if option.get("--query") != "hel" or shell(at_start) != dig(repo, "--oneline", "--color", "hel", "--", "src").stdout.decode():
        fail("the live search does not start with the string it was given")
    # On Windows git-dig runs the commands itself.
    if not os.path.samefile(shell_of_fzf, tools + "/git-dig.exe" if WINDOWS else SHELL):
        fail("fzf would run the commands with " + shell_of_fzf)
    for typed in "it's", "", "$(echo hello)", "hello'; echo 'hello":
        if shell(reload, typed=typed):
            fail(f"the live search lists something for {typed!r}:\n{shell(reload, typed=typed)}")

    def commands_with(*options):
        """What fzf gets to run with these options: for the list, below it and after enter."""
        expect(f"live search with {options}", live(*options), 0)
        with open(seen) as f:
            arguments = f.read().splitlines()
        value = dict(zip(arguments, arguments[1:]))
        binds = [text.split(":", 2)[2] for text in arguments if text.startswith(("change:reload:", "enter:execute:"))]
        return binds[0], value["--preview"], binds[1].rsplit(" | ", 1)[0]

    options = ["-i", "-E", "--all", "--added"]
    listed, below, opened = commands_with(*options)
    if shell(listed, typed="HEL+O") != dig(repo, "--oneline", "--color", *options, "HEL+O").stdout.decode():
        fail("the live search does not pass on " + " ".join(options))
    if shell(below, full[:12], "HEL+O") != dig(repo, "--show", full, "--color", "-iE", "HEL+O").stdout.decode():
        fail("below the list the live search looks for something else")
    if "says hello" not in shell(opened, full[:12], "HEL+O"):
        fail("enter in the live search looks for something else")
    if "not valid" not in shell(listed, typed="hel("):
        fail("the live search does not say what is wrong with a regex")
    if shell(commands_with("--removed")[0], typed="hello") != dig(repo, "--oneline", "--color", "--removed", "hello").stdout.decode():
        fail("the live search does not pass on --removed")

    preview = option["--preview"]
    if shell(preview, full[:12], "hello") != dig(repo, "--show", full, "--color", "hello").stdout.decode():
        fail("the live search shows something else next to the list than --show prints")
    opens, pager = enter.rsplit(" | ", 1)
    if pager != "less -R" or "says hello" not in shell(opens, full[:12], "hello"):
        fail("enter in the live search does not show the commit")
    for command in preview, opens:
        if shell(command, "", "hello") or shell(command, full[:12], ""):
            fail("the live search runs this without a commit or without a string: " + command)

    # Without a TERM less does not start, and fzf can empty it on Windows.
    if WINDOWS and not shell('echo "$TERM"', TERM="").strip():
        fail("enter in the live search opens a pager that does not know the terminal")

    # The sh of Git for Windows easily loses a backslash.
    for content in rb"one \n", rb"two \\n":
        commit(repo, {"slashes.txt": content}, "more slashes")
    for typed in r"\n", r"\\n":
        wanted = dig(repo, "--oneline", "--color", typed).stdout.decode()
        sha = wanted.split("\033[33m")[-1][:12]
        listed, below, opened = commands_with(typed)
        with open(seen) as f:
            at_start = f.read().splitlines()[-2]
        if wanted.count("\n") != 1 or shell(listed, typed=typed) != wanted or shell(at_start) != wanted:
            fail(f"the live search finds other commits for {typed}")
        if not shell(below, sha, typed) or "more slashes" not in shell(opened, sha, typed):
            fail(f"the live search does not show the commit with {typed}")

    expect("live search without a string", live(), 0)
    with open(seen) as f:
        at_start = f.read().splitlines()[-2]
    if shell(at_start):
        fail("the live search lists something before anything is typed")
    for fzf_says, wanted in (1, 0), (130, 0), (2, 2):
        expect(f"live search when fzf exits with {fzf_says}", live(FZF_SAYS=str(fzf_says)), wanted)
    oldest = 51 if WINDOWS else 25
    expect("live search with an old fzf", live(FZF_VERSION=f"0.{oldest - 1}.4 (devel)"), 2,
           b"needs fzf 0.%d or newer, this is fzf 0.%d.4\n" % (oldest, oldest - 1))
    for version in f"0.{oldest}.0", "0.67.0 (debian)", "1.0.0", "", "fzf, told another way":
        expect(f"live search when fzf says it is {version!r}", live(FZF_VERSION=version), 0)

    with open(seen) as f:
        if "shallow" in f.read():
            fail("the live search calls a full clone shallow")
    git(work, "clone", "-q", "--depth", "1", url_of(repo), "shallow-output")
    expect("live search in a shallow clone", live(where=work + "/shallow-output"), 0)
    with open(seen) as f:
        if "\nshallow clone: its oldest commits seem to add everything older\n" not in f.read():
            fail("the live search does not say that the clone is shallow")

    expect("live search without fzf", live(PATH=only_git()), 2, b"needs fzf")
    expect("live search with a path outside", live("hello", "--", "../x"), 2, b"outside the repository")


def many_lines(repo):
    """So many lines that they do not stay in memory while the index is built."""
    git(work, "init", "-q", "-b", "main", "many-lines")
    lines = [b"line %d of a file with %d of them, %s\n" % (i, i * 7, b"abcdefgh" * (i % 20)) for i in range(400000)]
    commit(repo, {"a.txt": b"".join(lines)})
    commit(repo, {"a.txt": b"".join(lines[1000:]), "b.txt": b"".join(lines[:200000])})
    commit(repo, {"a.txt": b"".join(line.replace(b"9 of", b"nine of") for line in lines)})
    strings = "line 399999 of", "line 500 of", "nine of a file", "abcdefgh", "with 7000 of", "not there"
    same_as_git(repo, strings, "a repository with many lines")

    # And the same when a second build has to be merged with the first one.
    git(repo, "checkout", "-q", "HEAD~2")
    expect("a build of the first commit", dig(repo, "--rebuild", "-j", "2"), 0)
    git(repo, "checkout", "-q", "main")
    same_as_git(repo, strings, "a repository with many lines, after an update")
    left = [name for name in os.listdir(repo + "/.git/dig") if "." in name]
    if left:
        fail(f"these files are still there after a build: {left}")


def at_the_same_time(repo):
    """Searches that start together right after a commit all have to see it."""
    for i in range(5):
        commit(repo, {"race.txt": b"needle %d\n" % i})
        wanted = git(repo, "log", "-Sneedle", "--format=%H").decode().split()
        with ThreadPoolExecutor(8) as pool:
            if any(got != wanted for got in pool.map(lambda _: found(repo, "needle"), range(8))):
                fail("searches at the same time give different answers")


def mistakes(repo):
    git(work, "init", "-q", "empty")
    expect("outside a repository", dig(work, "x"), 2, b"no repository here")
    expect("no commits", dig(work + "/empty", "x"), 2, b"no commits yet")
    expect("no string", dig(repo), 2, b"usage:")
    expect("empty string", dig(repo, ""), 2, b"is empty")
    expect("two lines", dig(repo, "a\nb"), 2, b"newline")
    expect("unknown option", dig(repo, "--nope", "x"), 2, b"unknown option")
    expect("bad count", dig(repo, "-n", "many", "x"), 2, b"not a valid value")
    expect("missing value", dig(repo, "x", "-n"), 2, b"needs a value")
    expect("two strings", dig(repo, "-e", "a", "b"), 2, b"after --")
    for other in "--added", "--reverse", "--first":
        expect(f"--longest with {other}", dig(repo, "--longest", other, "a"), 2, b"leave out " + other.encode())
    expect("two strings with -e", dig(repo, "-e", "a", "-e", "b"), 2, b"more than once")
    expect("path outside", dig(repo, "a", "--", "../x"), 2, b"outside the repository")
    expect("a regex that is not valid", dig(repo, "-E", "a(b"), 2, b"this regex is not valid: ")
    expect("a regex that matches nothing at all", dig(repo, "-E", "(needle)*"), 2, b"matches everywhere")
    expect("the same text as a string", dig(repo, "(needle)*"), 1)
    if sys.platform == "darwin":
        expect("a GNU escape in a regex", dig(repo, "-E", "a\\\\.\\w+needle"), 1, b"do not work in git on a Mac")
    expect("help", dig(repo, "--help"), 0, b"usage:")
    expect("version", dig(repo, "--version"), 0, b"git-dig 0.")

    # Files that are gone or come from another version are no reason to stop: the index is made again.
    folder = repo + "/.git/dig"
    wanted = found(repo, "needle")
    os.remove(folder + "/" + next(name for name in os.listdir(folder) if name.startswith("segment-")))
    if found(repo, "needle") != wanted:
        fail("wrong answer after a segment was removed")
    with open(folder + "/state", "wb") as f:
        f.write(b"gitdigS0 from the future")
    if found(repo, "needle") != wanted:
        fail("wrong answer with a state file of another version")

    # A first build that will not fit in memory is refused at the start. An update is not checked.
    little = dict(GIT_DIG_TEST_FREE_MEMORY="1000")
    expect("a first build without the memory for it", dig(repo, "--rebuild", **little), 2, b"Add --force to try anyway")
    if found(repo, "needle") != wanted:
        fail("wrong answer after a build that was refused")
    expect("a first build with --force", dig(repo, "--rebuild", "--force", **little), 0)
    commit(repo, {"small.txt": b"one more needle\n"})
    expect("an update without much memory", dig(repo, "needle", **little), 0)


def damage(data, rng):
    data = bytearray(data)
    if rng.random() < 0.1:
        return data[: rng.randrange(len(data))]
    for _ in range(rng.randint(1, 3)):
        # Half of the time in the header, where every byte means something.
        end = min(len(data), 256) if rng.random() < 0.5 else len(data)
        data[rng.randrange(end)] = rng.choice([0, 1, 127, 128, 255, rng.randrange(256)])
    return data


def read_files(folder, wanted):
    files = {}
    for name in os.listdir(folder):
        if wanted(name):
            with open(os.path.join(folder, name), "rb") as f:
                files[name] = f.read()
    return files


def write_files(folder, files, broken, rng):
    for name, data in files.items():
        path = os.path.join(folder, name)
        if os.path.exists(path):
            remove(path)
        with open(path, "wb") as f:
            f.write(damage(data, rng) if name == broken else data)


def manual_page(repo):
    """Git answers git dig --help with the manual page, so every option of the help text has to be in it."""
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../doc/git-dig.1")) as f:
        page = f.read().replace("\\-", "-")
    usage = dig(repo, "-h").stdout.decode()
    for option in re.findall(r"(?<![\w-])--?[a-zA-Z][\w-]*", usage[usage.index("\n  -"):]):
        if not re.search(r"(?<![\w-])" + option + r"(?![\w-])", page):
            fail(f"the manual page does not have {option}")


def damaged_files(repo):
    """Flipped bytes and files that are cut off must give an answer or an error message, never a crash."""
    commit(repo, {"late.txt": b"needle in a second segment\n"})
    found(repo, "needle")
    good_index = read_files(repo + "/.git/dig", lambda name: name != "lock")
    good_packs = read_files(repo + "/.git/objects/pack", lambda name: name.endswith((".pack", ".idx")))
    if len(good_index) < 3:
        fail("expected an index of several segments")

    copies = queue.Queue()
    for i in range(4):
        shutil.copytree(repo, f"{work}/copy{i}", symlinks=True)
        copies.put(f"{work}/copy{i}")

    def damaged_index(seed):
        rng = random.Random(seed)
        copy = copies.get()
        broken = rng.choice(sorted(good_index))
        remove_folder(copy + "/.git/dig")
        os.mkdir(copy + "/.git/dig")
        write_files(copy + "/.git/dig", good_index, broken, rng)
        options = rng.choice([["--hashes"], [], ["-n", "3", "--reverse"], ["--update"], ["--removed"], ["--longest"], ["--all", "--json"]])
        string = rng.choice([["needle"], ["-i", "NEEDLE"], ["-E", "n..dle$"], ["-E", "[d-n]{4}"]])
        run = dig(copy, *options, *string, "--", *rng.choice([[], ["dir"]]))
        if run.returncode not in (0, 1, 2):
            fail(f"damaged {broken}, number {seed}: exit {run.returncode}\n{run.stderr.decode(errors='replace')[-2000:]}")
        copies.put(copy)

    def damaged_pack(seed):
        rng = random.Random(seed)
        copy = copies.get()
        broken = rng.choice(sorted(good_packs))
        write_files(copy + "/.git/objects/pack", good_packs, broken, rng)
        run = dig(copy, "--rebuild")
        if run.returncode not in (0, 2):
            fail(f"damaged {broken}, number {seed}: exit {run.returncode}\n{run.stderr.decode(errors='replace')[-2000:]}")
        copies.put(copy)

    with ThreadPoolExecutor(4) as pool:
        list(pool.map(damaged_index, range(ROUNDS)))
        list(pool.map(damaged_pack, range(ROUNDS)))


def odd_repository():
    odd = work + "/odd"
    updated_in_steps(odd)
    ok(f"{len(STRINGS)} strings and {len(REGEXES)} regexes give the same commits as git, after every step and after a rebuild")
    moving_head(odd)
    ok("the same after going back in history, switching branches and rewriting commits")
    other_layouts(odd)
    ok("the same with several packs, loose objects, a linked worktree, a bare clone and a shallow clone")
    partial_clones(odd)
    ok("a partial clone is only searched with all its files there, and then gives the same commits as git")
    all_branches(odd)
    ok("--all gives the same commits as git with tags, a stash, a detached HEAD and unrelated branches")
    at_the_same_time(odd)
    ok("searches at the same time agree")
    mistakes(odd)
    ok("mistakes give an error message, missing files a new index")
    manual_page(odd)
    ok("the manual page has every option of the help text")
    damaged_files(odd)
    ok(f"no crashes on {ROUNDS} damaged index files and {ROUNDS} damaged packs")


def random_repository():
    repo = work + "/random"
    follows_random_history(repo)
    ok(f"{len(random_strings())} strings and {len(RANDOM_REGEXES)} regexes give the same commits as git on a random history with merges")
    limited_to_paths(repo)
    ok("paths limit the commits to the files git names")
    added_and_removed(repo, Versions(repo))
    ok("--added and --removed give the commits after which there are more matches, or fewer")
    ok(f"--longest puts {longest_agrees(repo)} of the removals in the right order")


def linear_repository():
    checked = who_added_it(work + "/linear")
    ok(f"git blame agrees on who had added {checked} removed lines")


def readable_repository():
    output = work + "/output"
    readable_output(output)
    easy_to_read(output)
    ages(work + "/ages")
    only_removed(work + "/only-removed")
    ok("on a terminal it is easy to read, long output goes to the pager, and there are tips when nothing is found")
    odd_bytes_in_json(work + "/output")
    removed_lines(work + "/removed")
    longest_first(work + "/longest")
    ok("the output shows the commit, the file, the line, who had added it and how long it was there, as text and as JSON")
    live_search(output, shows_a_commit(output))
    ok("--show prints the lines around the string, and the live search gives fzf commands that work")


def small_update(repo):
    """After a change of one line, the index only grows by that line and not by the whole file."""
    git(work, "init", "-q", "-b", "main", "small-update")
    lines = [b"line %d\n" % i for i in range(20000)]
    commit(repo, {"a.txt": b"".join(lines)})
    same_as_git(repo, ["line 700"], "before a small update")
    lines[700] = b"another line\n"
    commit(repo, {"a.txt": b"".join(lines)})
    same_as_git(repo, ["line 700", "another line", "line 19999"], "after a small update")
    sizes = sorted(os.path.getsize(f"{repo}/.git/dig/{name}") for name in os.listdir(repo + "/.git/dig") if "segment" in name)
    if len(sizes) != 2 or sizes[0] > 2000:
        fail(f"a change of one line gives an index of {sizes} bytes")


def large_repository():
    many_lines(work + "/many-lines")
    ok("a repository with 400,000 different lines gives the same commits as git")
    small_update(work + "/small-update")
    ok("a change of one line does not put the rest of the file in the index again")


def letters_repository():
    letters(work + "/letters")
    ok("letters with and without accents match the way they do in git")


# Before the threads start: a process that one of them starts can hold on to a file that is still
# being written, and Linux does not run a program like that.
tools = make_tool_box()

# These do not need each other, so they run side by side.
with ThreadPoolExecutor() as pool:
    parts = odd_repository, random_repository, linear_repository, readable_repository, letters_repository, large_repository
    for part in [pool.submit(part) for part in parts]:
        part.result()
remove_folder(work)
