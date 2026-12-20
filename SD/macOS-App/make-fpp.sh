#!/bin/bash
#
# Builds FPP (make in src/) against the libraries build-deps.sh built, for
# the macOS version and architectures they were built for, instead of
# against Homebrew:
#
#   SD/macOS-App/make-fpp.sh PREFIX [make arguments]
#
# Run "make clean" through it (or by hand) when switching a tree between
# this and a Homebrew build: make does not see the flags change.

set -e
PREFIX="$1"
[ -n "$PREFIX" ] && [ -f "$PREFIX/share/fpp/deps.env" ] ||
    { echo "usage: $0 PREFIX [make arguments]  (PREFIX: from build-deps.sh)" >&2; exit 2; }
shift
PREFIX="$(cd "$PREFIX" && pwd)"
. "$PREFIX/share/fpp/deps.env"

ARCHFLAGS=""
for a in $FPP_DEPS_ARCHS; do
    ARCHFLAGS="$ARCHFLAGS -arch $a"
done

# The prefix's pkg-config and files only: PKG_CONFIG_LIBDIR replaces the
# default search path, so no Homebrew .pc file can be picked up.
export PATH="$PREFIX/bin:/usr/bin:/bin:/usr/sbin:/sbin"
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig:$PREFIX/share/pkgconfig"
unset PKG_CONFIG_PATH SDKROOT
export FPP_MACOS_DEPS="$PREFIX"
export MACOSX_DEPLOYMENT_TARGET="$FPP_DEPS_TARGET"
export CFLAGS="$ARCHFLAGS"
export LDFLAGS="$ARCHFLAGS"
cd "$(dirname "$0")/../../src"
exec make -j"$(sysctl -n hw.ncpu)" "$@"
