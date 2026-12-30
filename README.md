# git-dig

Who removed this line? `git blame` does not say, because it shows the lines that are still in the
file. git-dig looks through the whole history:

```console
$ git dig --removed -n 1 def getargspec
d89fb9a5a610  bpo-45320: Remove long-deprecated inspect methods (GH-28618)
  Hugo van Kemenade, 2021-10-20 (5 years ago)
  Lib/inspect.py
  - def getargspec(func):
    added by Yury Selivanov, 2016-01-11 in 37dc2b28834c, stayed 5 years

1 of 2 commits, searched 134,984 in 0.05 s
```

You see who removed it, when, who had added it and how long it was there. Without `--removed` you
get every commit that added or removed the string.

This is CPython, with 135,000 commits. A search takes a few hundredths of a second there, which is
fast enough to search while you type. `git dig` without a string does that:

![git dig on CPython: the list of commits follows the string as it is typed](doc/live.gif)

Git can find these commits too, with `git log -S`, but it goes through the history again every time.
git-dig finds [the same commits](#what-it-finds) in an index. The first run in a repository builds
it. After that it looks after itself: if there are new commits, the next search adds them first.

On CPython:

| | time |
|---|---|
| `git log -S<string>` | 30 s |
| `git dig <string>`, the first time | 7 s |
| `git dig <string>` after that | 0.02 s |
| `git dig <string>` right after a new commit | 0.07 s |

There are more numbers [further down](#numbers).

## Install

With [Homebrew](https://brew.sh), on a Mac or on Linux:

```sh
brew install MoAz06/tap/git-dig
```

Without Homebrew:

```sh
curl -fsSL https://raw.githubusercontent.com/MoAz06/git-dig/main/install.sh | sh
```

This puts the program, `git-dig`, in `~/.local/bin` and its manual page in
`~/.local/share/man`. Either way it runs on Linux with an x86-64 or ARM64 CPU and on macOS 15 or newer,
and it needs git.

On Windows, in PowerShell:

```powershell
irm https://raw.githubusercontent.com/MoAz06/git-dig/main/install.ps1 | iex
```

This puts `git-dig.exe` in `%LOCALAPPDATA%\Programs\git-dig` and adds that folder to your PATH. It
needs [Git for Windows](https://gitforwindows.org) and Windows 10 version 1903 or newer.

Git finds the program by its name: `git dig` runs `git-dig`.

To build it yourself you need a C++20 compiler and libdeflate:

```sh
sudo apt install g++ make libdeflate-dev     # on a Mac: brew install libdeflate
make
sudo make install
```

The program for Windows is built on Linux too, the commands are in
[test.yml](.github/workflows/test.yml).

## Usage

```sh
git dig                                  # search while you type, needs fzf
git dig parse_config                     # the commits that added or removed this string
git dig def parse_config                 # several words are one string
git dig 'parse_config('                  # characters such as ( * $ need quotes, that is up to the shell
git dig -n 5 'parse_config('             # only the five newest
git dig --first 'parse_config('          # only the commit that introduced it
git dig 'parse_config(' -- src '*.h'     # only where it changed in these files
git dig -i 'parse_config('               # upper and lower case are the same
git dig -E 'parse_?config\('             # a regular expression, as in grep -E
git dig --all 'parse_config('            # in all branches, tags and stashes
git dig --added 'parse_config('          # only where it was added
git dig --removed 'parse_config('        # only where it was removed, and who had added it
git dig --longest 'temporary fix'        # the same, but what had been there the longest comes first
```

You can combine these. Under every commit you get the lines with the string that the commit added (`+`) or removed
(`-`), six at most:

```console
$ git dig --first PyUnicode_AsUTF8AndSize
d63a3b8beb4a  Implement PEP 393.
  Martin v. Löwis, 2011-09-28 (15 years ago)
  Include/unicodeobject.h
  + Like PyUnicode_AsUTF8AndSize(), this also caches the UTF-8 representation
  + _PyUnicode_AsStringAndSize is a #define for PyUnicode_AsUTF8AndSize to
  + #define _PyUnicode_AsStringAndSize PyUnicode_AsUTF8AndSize
  + PyAPI_FUNC(char *) PyUnicode_AsUTF8AndSize(
  Modules/_ctypes/_ctypes.c
  + proto_str = PyUnicode_AsUTF8AndSize(proto, &proto_len);
  Modules/_dbmmodule.c
  + key.dptr = PyUnicode_AsUTF8AndSize(arg, &size);
  ... 7 more lines

1 of 154 commits, searched 134,984 in 0.02 s
```

`--oneline` leaves those lines out. If there is more than fits on the screen, it goes to the pager
that git uses.

`--longest` finds out how long something really lasted. In the Linux kernel:

```console
$ git dig --longest -n 1 -i 'temporary fix'
3fc36ae6abd2  tty: serial: ip22zilog: Use platform device for probing
  Thomas Bogendoerfer, 2025-07-25 (17 months ago)
  drivers/tty/serial/ip22zilog.c
  - * Temporary fix.
    added by Linus Torvalds, 2005-04-16 in 1da177e4c3f4, stayed at least 20 years

1 of 26 commits, searched 1,533,239 in 0.46 s
```

It says "at least" for a line that was there in the first commit, because it can be older than that.

`git dig` without a string is the search from the animation at the top. The list follows what you
type, below it you see where the selected commit added or removed the string, and enter opens that
commit in a pager. It needs [fzf](https://github.com/junegunn/fzf) 0.25 or newer, on Windows 0.51.
With `--live` you can give it something to start with:

```sh
git dig --live parse_config        # start with this string
git dig --live -- src '*.h'        # only where it changed in these files
git dig --live -iE --all           # with any of the options above
```

`git dig --show <commit> <string>` prints that view of one commit without fzf: the lines around
the string in its diff.

### In a script or an editor

When the output does not go to a terminal, every commit is one line with the hash, the date, the
subject and the author, every line below it starts with `+` or `-` and the path, and there is no
summary at the end. With `--hashes` you get only the commit hashes, for use in a script or to hand
to git:

```sh
git dig --hashes -n 3 'parse_config(' | xargs -r git show
```

`--json` prints every commit as one line of JSON, with the full hash, the lines and, with
`--removed`, who had added them and how many days they were there. `git dig --help` describes the
fields.

```console
$ git dig --json --removed -n 1 'def getargspec'
{"commit":"d89fb9a5a610a257014d112bdceef73d7df14082","date":"2021-10-20","author":"Hugo van Kemenade", ...
```

### The rest

The exit status is 0 if there are commits, 1 if there are none and 2 if something went wrong,
like grep. `git dig -h` lists the other options and `git dig --help` opens the manual page.

The index is a folder, `.git/dig`. It is between a quarter and 60% of the size of the
repository's packfiles and you can delete it at any time. `git dig --rebuild` makes it again
from scratch. `git dig --update` brings it up to date without searching, which is handy in a
git hook.

## What it finds

The same commits as `git log -S<string>` for the commit you have checked out, in the same
order. With `-i`, `-E` and `--all` they are those of `git log -S` with `-i`, `--pickaxe-regex`
and `--all`. A commit is a result when the number of times the string occurs changes in one of its
files. A line that only moves inside a file does not count, and merge commits are skipped,
just like git does by default.

A few things are different from git:

- The string has to fit on one line, and a regular expression sees one line at a time. So `\s`
  does not match the end of a line, as it does in git.
- On a Mac a regular expression cannot use `\w`, `\s` or `\b`. That is the same in git there, but
  git finds nothing and does not say why. Write `[[:alnum:]_]` or `[[:space:]]`.
- On Windows only `a` to `z` are letters for `\w`, `[[:alpha:]]` and `-i`. Git can also take half of
  an `é` for a letter there, depending on the language settings.
- Windows PowerShell 5.1 leaves out the double quotes in an argument, for every program. Write
  `git dig '\"name\"'` there. PowerShell 7 does not need that.
- With paths you get the commits in which the string changed in one of those files.
  `git log -S<string> -- <path>` can give a slightly different list, for two reasons. Git
  leaves out side branches that made no difference to those paths in the end, unless you add
  `--full-history`. And git sees a file that was moved into or out of the path as new or
  deleted, so the move itself is a result there and not here.
- Without `--all`, other branches are indexed when you switch to them, not before.
- Filters from `.gitattributes` that turn a file into text first (`textconv`) are not used.
- Renames are taken from git at the moment a commit is indexed. If you change `diff.renames`
  later, run `git dig --rebuild`.

### Who had added a line

`--removed` gives the commits after which the string occurs less often than before. A commit that
only moves it to another file is not one of them. For every removed line git-dig looks for the
last commit before it that added the same text to the same file, and follows the file back
through renames. Most of the time that is the commit `git blame` names if you ask it just before
the removal. It can be another one in these cases:

- The line was in the file more than once. git-dig cannot tell the copies apart and names the
  last commit that added one.
- A commit moved the line within the file. `git blame` may name that commit, git-dig does not.
- The same line was added on two branches that were merged later. Both answers are right then.
- Something happened in a merge commit: the line was written there while solving a conflict, or
  the file got its name there. Merges are not in the index, so you get an older commit that added
  the same line, or nothing.

On 1,400 to 3,000 removed lines per repository, not counting those that were in the file more
than once, both named the same commit for 97% of the lines in redis, 96% in git and 94% in
CPython. The cases above explain the rest, except for about ten lines.

How long a line stayed is the time between those two commits, by their committer dates. The author
dates, which are the ones you see, are not good enough for that: Linux has a commit from 1970 and one
from 2085. A line that gets another indentation is a new line to git-dig, so the text can have been
there longer than it says.

## Shallow and partial clones

In a shallow clone the history is cut off. The commits at the cut have no parents there, so to
git and to git-dig they add everything that is older. When one of them is in the results,
git-dig says so on stderr. `--quiet` leaves that note out.

A partial clone, made with `git clone --filter`, leaves file contents at the remote until git
needs them. git-dig needs every version of every file, and git would fetch those one at a time.
So git-dig tells git not to download anything, stops, and asks you to run
`git backfill --no-sparse` first. That command fetches them in large batches, and with
`--no-sparse` also the files outside a sparse checkout. It came with git 2.49. After you fetch
new commits you may have to run it again.

Git can only be told not to download since version 2.45, and in later updates of some older
versions. With a git that cannot, the first run in a partial clone does work, but you wait
while git fetches what is missing.

## How it works

If a string fits on one line, the number of times it occurs in a file can only change when
lines are added or removed. So it is enough to store every distinct line once, together with
the changes that added or removed it.

There are far fewer distinct lines than you would expect. All versions of all files in CPython
add up to 558 million lines, but only 6.1 million different ones. A search scans those
6.1 million lines, looks up the changes for each line that matches and adds up the plusses and
minuses. A commit is a result if the total for one of its files is not zero, which is the rule
git uses too.

To ignore case it does the same with a comparison that ignores case. A regular expression is
slower, so git-dig first looks for a piece of plain text that every match must contain, such as
`_async(` in `def \w+_async\(`, and tries the expression only on lines with that text. If there is
no such text it tries all of them.

Git itself tells git-dig which files a commit changed, so renames are treated the way git treats
them. The contents of those files are read straight from the packfiles, each one unpacked once.

New commits go into a small index of their own, a segment. A search goes through all segments.
Segments are merged when a new one is more than half the size of the one before it, so there
are never many of them and the big one is rarely written again.

To print the commits in the order of `git log`, git-dig stores the parents and the date of every
commit and walks the history the way git does.

## Numbers

| Repository | Commits | Packfiles | First run | Index | Search |
|---|---|---|---|---|---|
| redis | 13,529 | 223 MB | 0.8 s | 95 MB | 0.009 s |
| git | 83,404 | 330 MB | 2.8 s | 87 MB | 0.010 s |
| cpython | 134,984 | 945 MB | 6.5 s | 535 MB | 0.022 s |
| linux | 1,533,239 | 6.7 GB | 115 s | 2.1 GB | 0.2 s |

`git log -S` itself takes 3.5 s on redis, 30 s on cpython and 7 minutes on linux.

A search first checks for new commits. This is what that adds:

| Repository | Nothing new | 1 new commit | A pull |
|---|---|---|---|
| redis | 0.004 s | 0.02 s | 0.09 s (100 commits) |
| git | 0.005 s | 0.03 s | 0.15 s (306 commits) |
| cpython | 0.006 s | 0.05 s | 0.14 s (100 commits) |

For linux a pull of 926 commits adds about 2 s.

Measured on a laptop with a Ryzen 9 8940HX (16 cores) under WSL2, with git 2.53. git-dig uses
up to 16 threads by default. The times are for the whole command, from start to finish, with
the files already in the file cache. With one thread (`-j 1`) a search in CPython takes 0.03 s.

On Windows itself, on the same laptop, the first run took 1.3 s for redis and 10 s for CPython, a
search 0.09 s and 0.16 s, and `git log -S` 4 s and 44 s. Starting a program takes longer there, and
every search starts git once to ask for new commits.

On a Mac it has only been timed on the test machines of GitHub, a virtual M1 with three cores and
7 GB of memory. For CPython the first run took 24 s and 34 s there, a search 0.07 s and 0.08 s, and
`git log -S` 38 s and 47 s.

Very common strings take longer because there is more to print: `the` changes in 49,243 commits
of CPython, which takes 0.17 s, or 0.05 s with `-n 5`.

The options cost a little extra. On CPython:

| Search | Time |
|---|---|
| `PyUnicode_AsUTF8AndSize` | 0.022 s |
| the same with `-i` | 0.021 s |
| the same with `--all` (175,500 commits) | 0.034 s |
| the same with `--removed` or `--longest` | 0.045 s |
| `-E 'def \w+_async\('` | 0.022 s |
| `-E '[A-Z][a-z]+_[0-9]{3}'`, without any plain text to look for | 0.3 to 0.4 s |
| the same with `-i` | 0.7 s |

The first run needs the most memory: 0.25 GB for redis, 0.5 GB for git, 0.6 GB for CPython and
3.8 GB for Linux. That includes the git processes it starts, but not the file cache. What does not
have to stay in memory goes to a temporary file in `.git/dig`, which for Linux grows to 3 GB.

Before a first run git-dig estimates from the size of the packfiles how much memory it will take, and
stops if that is not free. The estimate is rough, and too low for packfiles that are packed very
tightly. `--force` skips the check. If the packfiles do not fit in memory next to that, the first run
is slower: with 5 GB in all it took 3 minutes for Linux.

`test/bench.sh` measures the first run and the searches on a repository of your own:

```sh
test/bench.sh path/to/cpython PyUnicode_AsUTF8AndSize
```

## Testing

```sh
make check
```

This needs Python and git. It builds small repositories with odd cases (renames, submodules,
binary files, lines of 400 KB, a random history with merges and clocks that run backwards) and
compares every answer with git: after each new commit, after switching branches, after rewriting
history, in a shallow clone, in a partial clone, in a linked worktree, and with `-i`, `-E` and
`--all`. What `--removed` says is compared with `git blame`, and `--longest` with the dates in
`git log`. Then it damages index files and packfiles at random and checks that git-dig stops with a
message instead of crashing. The live search is tested without fzf: a stand-in records the commands
fzf would run, and the test runs those.

The tests also pass with the sanitizers of gcc switched on:

```sh
make clean
make check CXXFLAGS='-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined'
```

`test/compare.sh` compares git-dig with git on a real repository:

```sh
printf 'dictFind(\nTODO\n' | test/compare.sh path/to/redis
printf 'todo|fixme\n' | test/compare.sh path/to/redis -i -E --all
```

So far 41 strings on redis, git and cpython and 8 on linux all match, including `é`, `====` and
strings that do not occur at all, and so do 35 searches with `-i`, `-E` or `--all`.

## What is missing

git-dig is new. These things are not there yet:

- Strings that span more than one line.
- Speed for a regular expression without plain text in it. Alternatives such as `foo|bar` are
  also tried on every line.
- `git dig --help` on Windows, where git looks for a web page. `git dig -h` does work there.
- SHA-256 repositories.
- Speed for unusual setups: objects borrowed from another repository (alternates) are read
  through git, which is slow.
- Partial clones as they are. You have to run `git backfill --no-sparse` first.
- The lines under a commit in the order of the file. They are sorted by their text.
- Cleaning up. Commits that left the history, after a rebase for example, stay in the index
  until you run `git dig --rebuild`.

The tests pass with git 2.34, 2.43, 2.53 and 2.98, on a Mac with 2.56 and with the 2.39 that
comes from Apple, and on Windows with 2.55 and 2.56. Redis, git and cpython were compared with
git 2.53 and 2.98, linux and the searches with `-i`, `-E` and `--all` only with 2.53. If another
git prints its log differently, git-dig stops with an error and does not guess. Of the partial
clones only one without file contents (`--filter=blob:none`) was tried on a real repository, redis.

The live search has only been run with fzf 0.67 and 0.76, and with 0.77 on Windows. It asks for 0.25
because, going by fzf's changelog, that is the version that brought the `--disabled` option it uses.
On Windows it asks for 0.51, because older versions can take git-dig for `cmd.exe` when they run it.

Lines are told apart by a 64-bit hash. A collision could give a wrong answer. It is very
unlikely, but git-dig does not check for it. A damaged index cannot crash the search, but there
is no checksum, so it can still give a wrong answer. `git dig --rebuild` fixes that.

## License

MIT, see [LICENSE](LICENSE). The binaries in the releases also contain libdeflate, the one for Linux
parts of glibc and GCC, and the one for Windows parts of MinGW-w64 and GCC and the regular
expressions of git (LGPL). Those licenses are in [THIRD-PARTY-LICENSES](THIRD-PARTY-LICENSES).
