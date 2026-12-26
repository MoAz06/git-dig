#!/bin/bash
# Checks that git-dig prints the same commits as git log -S, in the same order.
# usage: test/compare.sh <repository> [-i] [-E] [--all] < strings, one per line
# Set EXPECTED to a folder to keep git's answers for the next run.
export repo=$1 git_dig=$(realpath "${GIT_DIG:-./git-dig}")
shift
export options=$* git_options=${*/-E/--pickaxe-regex}
export expected=${EXPECTED:-$(mktemp -d)}
mkdir -p "$expected"
"$git_dig" -C "$repo" --update $options || exit 2

check() {
    file=$expected/$(printf %s "$options$1" | git hash-object --stdin | cut -c1-12)
    if [ ! -f "$file.ok" ]; then
        git -C "$repo" log $git_options -S"$1" --format=%H > "$file" && touch "$file.ok"
    fi
    "$git_dig" -C "$repo" --hashes -j 4 $options -e "$1" > "$file.new" 2> /dev/null
    status=$?  # 1 means no commits, anything higher went wrong
    if [ $status -le 1 ] && cmp -s "$file.new" "$file"; then
        echo "ok    $options $1 ($(wc -l < "$file") commits)"
    else
        echo "WRONG $options $1"
        exit 1
    fi
}
export -f check

# xargs exits non-zero if any check failed
tr '\n' '\0' | xargs -0 -P 8 -I{} bash -c 'check "$1"' _ {}
