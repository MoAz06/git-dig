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
case $system in
    Linux-x86_64) release=git-dig-linux-x86_64 ;;
    Linux-aarch64) release=git-dig-linux-aarch64 ;;
    Darwin-arm64) release=git-dig-macos-arm64 ;;
    Darwin-x86_64) release=git-dig-macos-x86_64 ;;
    MINGW* | MSYS* | CYGWIN*)
        echo "On Windows, run this in PowerShell: irm https://raw.githubusercontent.com/$repo/main/install.ps1 | iex" >&2
        exit 1
        ;;
    *)
        echo "There is no git-dig binary for $system yet. You can build it yourself: https://github.com/$repo" >&2
        exit 1
        ;;
esac

url=${GIT_DIG_URL:-https://github.com/$repo/releases/latest/download/$release.tar.gz}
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

# Not every Mac has sha256sum.
checksum() {
    if command -v sha256sum > /dev/null; then
        sha256sum "$1"
    else
        shasum -a 256 "$1"
    fi | cut -d' ' -f1
}

fetch "$url" "$tmp/release.tar.gz"
fetch "$url.sha256" "$tmp/sha256"
# This catches a download that was cut off. It does not prove who made the release.
if [ "$(checksum "$tmp/release.tar.gz")" != "$(cut -d' ' -f1 "$tmp/sha256")" ]; then
    echo "The download does not match its checksum. Try again." >&2
    exit 1
fi

tar -xzf "$tmp/release.tar.gz" -C "$tmp" --strip-components=1
mkdir -p "$prefix/bin" "$prefix/share/man/man1"
mv "$tmp/git-dig" "$prefix/bin/git-dig"
mv "$tmp/git-dig.1" "$prefix/share/man/man1/git-dig.1"  # git shows this for "git dig --help"
echo "Installed $("$prefix/bin/git-dig" --version) in $prefix/bin"

case ${SHELL:-} in
    */zsh) profile="~/.zprofile" ;;  # the shell of every new Mac
    *) profile="your shell profile" ;;
esac
case ":$PATH:" in
    *":$prefix/bin:"*) ;;
    *)
        echo "$prefix/bin is not on your PATH. Add this line to $profile and open a new terminal:"
        echo "export PATH=\"$prefix/bin:\$PATH\""
        ;;
esac
