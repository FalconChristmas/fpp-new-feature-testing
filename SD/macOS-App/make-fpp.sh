#!/bin/bash
#
# Builds FPP (make in src/) against FPP.app's libraries, for the macOS
# version and architectures they were built for, instead of against
# Homebrew:
#
#   SD/macOS-App/make-fpp.sh [DEPS] [make arguments]
#
# DEPS is an unpacked fpp-dependencies bundle; with none (or "-"), the one
# SD/desktop-deps/VERSION names is downloaded (SD/desktop-deps/fetch.sh).
# A MacPorts prefix from build-deps.sh works too.
#
# Run "make clean" through it (or by hand) when switching a tree between
# this and a Homebrew build: make does not see the flags change.

set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
DEPS=""
if [ $# -gt 0 ] && { [ "$1" = - ] || [ -d "$1" ]; }; then
    DEPS="$1"
    shift
fi
[ -n "$DEPS" ] && [ "$DEPS" != - ] || DEPS="$("$HERE/../desktop-deps/fetch.sh" macos)"
DEPS="$(cd "$DEPS" && pwd)"

if [ -f "$DEPS/BUILD_INFO.txt" ] && [ -d "$DEPS/GStreamer.framework" ]; then
    # An fpp-dependencies bundle.  GStreamer (and the OpenSSL, curl, TagLib
    # and others FPP links from it) is a framework; its pkg-config too.
    TARGET="$(sed -n 's/^macos_target=//p' "$DEPS/BUILD_INFO.txt")"
    ARCHS="$(sed -n 's/^archs=//p' "$DEPS/BUILD_INFO.txt")"
    GST="$DEPS/GStreamer.framework/Versions/1.0"
    TOOLPATH="$DEPS/bin:$GST/bin"
    PCPATH="$DEPS/lib/pkgconfig:$GST/lib/pkgconfig"
elif [ -f "$DEPS/share/fpp/deps.env" ]; then
    . "$DEPS/share/fpp/deps.env"
    TARGET="$FPP_DEPS_TARGET"
    ARCHS="$FPP_DEPS_ARCHS"
    TOOLPATH="$DEPS/bin"
    PCPATH="$DEPS/lib/pkgconfig:$DEPS/share/pkgconfig"
else
    echo "$DEPS is neither an fpp-dependencies bundle nor a build-deps.sh prefix" >&2
    exit 2
fi
[ -n "$TARGET" ] && [ -n "$ARCHS" ] || { echo "$DEPS does not say its macOS target and architectures" >&2; exit 2; }

ARCHFLAGS=""
for a in $ARCHS; do
    ARCHFLAGS="$ARCHFLAGS -arch $a"
done

# The dependencies' pkg-config and files only: PKG_CONFIG_LIBDIR replaces
# the default search path, so no Homebrew .pc file can be picked up.
export PATH="$TOOLPATH:/usr/bin:/bin:/usr/sbin:/sbin"
export PKG_CONFIG_LIBDIR="$PCPATH"
unset PKG_CONFIG_PATH SDKROOT
export FPP_MACOS_DEPS="$DEPS"
export MACOSX_DEPLOYMENT_TARGET="$TARGET"
export CFLAGS="$ARCHFLAGS"
export LDFLAGS="$ARCHFLAGS"
cd "$HERE/../../src"
exec make -j"$(sysctl -n hw.ncpu)" "$@"
