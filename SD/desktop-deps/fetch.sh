#!/bin/bash
#
# Downloads the libraries the macOS and Windows apps are built with, prebuilt
# by https://github.com/FalconChristmas/fpp-dependencies:
#
#   SD/desktop-deps/fetch.sh macos
#       prints the folder they are in, after downloading, checking and
#       unpacking them the first time.  (On Windows: fetch.ps1.)
#   SD/desktop-deps/fetch.sh --update RELEASE
#       changes VERSION to another release, and its checksums to that
#       release's as published now.
#
# They go to $FPP_DEPS_CACHE (default ~/Library/Caches/fpp-dependencies on
# macOS), one folder per release, so every checkout shares them.

set -e
set -o pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="FalconChristmas/fpp-dependencies"

die() {
    echo "fetch.sh: $*" >&2
    exit 1
}
usage() {
    echo "usage: $0 macos | --update RELEASE" >&2
    exit 2
}
asset() {
    case "$1" in
        macos) echo fpp-macOS-dependencies.tar.zst ;;
        windows) echo fpp-windows-dependencies-x64.zip ;;
        *) usage ;;
    esac
}
sha256() {
    if command -v sha256sum > /dev/null; then
        sha256sum "$1" | cut -d' ' -f1
    else
        shasum -a 256 "$1" | cut -d' ' -f1
    fi
}

if [ "$1" = "--update" ]; then
    [ $# -eq 2 ] || usage
    # GitHub's own checksum of each file.
    JSON="$(curl -fsSL "https://api.github.com/repos/$REPO/releases/tags/$2")" || die "no release $2"
    digest() {
        printf '%s' "$JSON" | jq -er --arg n "$(asset "$1")" '.assets[] | select(.name == $n) | .digest' | sed -n 's/^sha256://p'
    }
    MAC="$(digest macos)" && WIN="$(digest windows)" && [ -n "$MAC" ] && [ -n "$WIN" ] ||
        die "release $2 does not have both platforms' files"
    TMP="$HERE/VERSION.$$"
    sed -e "s/^FPP_DEPS_RELEASE=.*/FPP_DEPS_RELEASE=$2/" -e "s/^FPP_DEPS_SHA256_macos=.*/FPP_DEPS_SHA256_macos=$MAC/" \
        -e "s/^FPP_DEPS_SHA256_windows=.*/FPP_DEPS_SHA256_windows=$WIN/" "$HERE/VERSION" > "$TMP"
    mv "$TMP" "$HERE/VERSION"
    cat "$HERE/VERSION" >&2
    exit 0
fi

[ $# -eq 1 ] && [ "$1" = macos ] || usage
FILE="$(asset "$1")"
. "$HERE/VERSION"
WANT="FPP_DEPS_SHA256_$1"
WANT="${!WANT}"
[ -n "$WANT" ] || die "VERSION has no checksum for $1"

FPP_DEPS_CACHE="${FPP_DEPS_CACHE:-$HOME/Library/Caches/fpp-dependencies}"
# By checksum too: a release's files can be replaced.
DEST="$FPP_DEPS_CACHE/$FPP_DEPS_RELEASE-$1-${WANT:0:12}"
if [ ! -d "$DEST" ]; then
    mkdir -p "$FPP_DEPS_CACHE"
    TMP="$(mktemp -d "$FPP_DEPS_CACHE/.fetch.XXXXXX")"
    trap 'rm -rf "$TMP"' EXIT
    echo "Downloading $FILE $FPP_DEPS_RELEASE" >&2
    curl -fL --retry 3 --progress-bar -o "$TMP/$FILE" "https://github.com/$REPO/releases/download/$FPP_DEPS_RELEASE/$FILE" >&2 ||
        die "could not download $FILE $FPP_DEPS_RELEASE"
    GOT="$(sha256 "$TMP/$FILE")"
    [ "$GOT" = "$WANT" ] || die "$FILE has checksum $GOT, VERSION says $WANT"
    mkdir "$TMP/out"
    echo "Unpacking" >&2
    zstd -dc "$TMP/$FILE" | tar -xf - -C "$TMP/out"
    # One folder at the top of each.
    set -- "$TMP"/out/*
    [ $# -eq 1 ] && [ -d "$1" ] || die "$FILE is not laid out as expected"
    # Another run may have been quicker.
    mv "$1" "$DEST" 2> /dev/null || [ -d "$DEST" ] || die "could not create $DEST"
fi
echo "$DEST"
