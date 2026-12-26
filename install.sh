#!/bin/sh
# Installs the latest release of git-dig:
#
#   curl -fsSL https://raw.githubusercontent.com/MoAz06/git-dig/main/install.sh | sh
#
# The program goes to ~/.local/bin and its manual page to ~/.local/share/man/man1.
# Set PREFIX to use another place than ~/.local.
set -eu

repo=MoAz06/git-dig
system=$(uname -s)-$(uname -m)
if [ "$system" != Linux-x86_64 ]; then
    echo "There is no git-dig binary for $system yet. You can build it yourself: https://github.com/$repo" >&2
    exit 1
fi

url=${GIT_DIG_URL:-https://github.com/$repo/releases/latest/download/git-dig-linux-x86_64.tar.gz}
prefix=${PREFIX:-$HOME/.local}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

fetch() {
    if command -v curl > /dev/null; then
        curl -fsSL -o "$2" "$1"
    else
        wget -q -O "$2" "$1"
    fi
}

fetch "$url" "$tmp/release.tar.gz"
fetch "$url.sha256" "$tmp/sha256"
# This catches a download that was cut off. It does not prove who made the release.
if ! echo "$(cut -d' ' -f1 "$tmp/sha256")  $tmp/release.tar.gz" | sha256sum -c - > /dev/null 2>&1; then
    echo "The download does not match its checksum. Try again." >&2
    exit 1
fi

tar -xzf "$tmp/release.tar.gz" -C "$tmp" --strip-components=1
mkdir -p "$prefix/bin" "$prefix/share/man/man1"
mv "$tmp/git-dig" "$prefix/bin/git-dig"
mv "$tmp/git-dig.1" "$prefix/share/man/man1/git-dig.1"  # git shows this for "git dig --help"
echo "Installed $("$prefix/bin/git-dig" --version) in $prefix/bin"

case ":$PATH:" in
    *":$prefix/bin:"*) ;;
    *) echo "$prefix/bin is not on your PATH. Add this line to your shell profile: export PATH=\"$prefix/bin:\$PATH\"" ;;
esac
