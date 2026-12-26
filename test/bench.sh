#!/bin/bash
# Times git-dig against git log -S in a repository:
#
#   test/bench.sh <repository> <string>...
#
# The index of that repository is built again from scratch, to time the first run.
set -e
git_dig=${GIT_DIG:-$(cd "$(dirname "$0")/.." && pwd)/git-dig}
cd "${1:?usage: test/bench.sh <repository> <string>...}"
shift
"$git_dig" --version > /dev/null

# date does not know milliseconds on every Mac
now() { perl -MTime::HiRes=time -e 'printf "%d", time * 1000'; }

# how many seconds a command takes
seconds() {
    local start=$(now)
    "$@" > /dev/null 2>&1 || true
    local ms=$(($(now) - start))
    printf '%d.%03d\n' $((ms / 1000)) $((ms % 1000))
}

echo "$(git rev-list --count HEAD) commits, $(du -sh "$(git rev-parse --git-path objects/pack)" | cut -f1) of packfiles"
echo "first run: $(seconds "$git_dig" --rebuild) s"
echo "index: $(du -sh "$(git rev-parse --git-common-dir)/dig" | cut -f1)"
for string in "$@"; do
    # the median of eleven searches
    search=$(for i in 1 2 3 4 5 6 7 8 9 10 11; do seconds "$git_dig" -e "$string"; done | sort -n | sed -n 6p)
    echo "$string: git dig $search s, git log -S $(seconds git log -S"$string" --format=%H) s"
done
