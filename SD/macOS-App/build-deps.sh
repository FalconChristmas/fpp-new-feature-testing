#!/bin/bash
#
# Builds the libraries and programs FPP.app is made of -- PHP, GStreamer,
# GraphicsMagick, FFmpeg, drogon and the rest -- for macOS 12 and later, on
# Apple Silicon and Intel, into a prefix of their own:
#
#   SD/macOS-App/build-deps.sh PREFIX
#
# Homebrew builds everything for the Mac it runs on (a macOS 27 Mac gives
# libraries only macOS 27 can load), so the app can't be made from it for
# older Macs.  This uses MacPorts instead, installed into PREFIX by this
# script (no root, nothing outside PREFIX; any Homebrew or MacPorts already
# on the Mac is left alone and not used), set to build every port from
# source for macOS 12, universal.  What MacPorts lacks -- drogon, and
# GStreamer's RTSP server library -- is built here into the same prefix, as
# are the few of GStreamer's "bad" plugins FPP uses, and FFmpeg with
# GStreamer's libav plugin on it (MacPorts' ports of those bring dozens of
# libraries, Rust's librsvg among them).
#
# The first run takes hours (a few hundred packages from source, twice over
# for the two architectures); later runs only build what is missing or out
# of date.  Then build FPP and the app against it:
#
#   SD/macOS-App/make-fpp.sh PREFIX
#   SD/macOS-App/build-app.sh --deps PREFIX
#
# PREFIX must not contain spaces (MacPorts can't be installed there).

set -e
set -o pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
PREFIX="$1"
[ -n "$PREFIX" ] || { echo "usage: $0 PREFIX" >&2; exit 2; }
case "$PREFIX" in *" "*) echo "PREFIX must not contain spaces" >&2; exit 2 ;; esac
mkdir -p "$PREFIX"
PREFIX="$(cd "$PREFIX" && pwd)"

TARGET=12.0
ARCHS="arm64 x86_64"
MACPORTS_VERSION=2.12.7
# The ports tree, at a fixed commit so that a rebuild gets the same versions,
# with the fixes in macports/*.diff for building universal from source.
PORTS_REPO=https://github.com/macports/macports-ports.git
PORTS_COMMIT=2ac5bd1f4df5d14889e5c451490fa8c790ccb82e
MACPORTS_SHA256=6a3730de846bb78e3fb4ced2ed8d13f777e6aca2ab2f59cade9ca0d549ccc4ba
# drogon as FPP 11 uses it on the appliance (FalconChristmas/drogon, branch
# fpp: upstream 1.9.14), built with the same options as its .debs.
# FFmpeg: its own decoders, demuxers and filters and Apple's codecs, no
# external codec libraries (an LGPL build).  The sum is the pinned ports
# tree's (multimedia/ffmpeg8).
FFMPEG_VERSION=8.1.4
FFMPEG_SHA256=8155bdaf6640bfcec206d543a152832d1737a225eb64edf7d9e4f912f0f04bac
DROGON_REPO=https://github.com/FalconChristmas/drogon.git
DROGON_REF=fpp

# Only the system's tools and the prefix's own: nothing from Homebrew or
# another MacPorts may end up in what is built.
export PATH="$PREFIX/bin:$PREFIX/sbin:/usr/bin:/bin:/usr/sbin:/sbin"
export DEVELOPER_DIR="${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}"
unset CFLAGS CXXFLAGS CPPFLAGS LDFLAGS PKG_CONFIG_PATH SDKROOT

WORK="$PREFIX/var/fpp-build"
mkdir -p "$WORK"

# --- MacPorts ----------------------------------------------------------------
if [ ! -x "$PREFIX/bin/port" ]; then
    echo "installing MacPorts $MACPORTS_VERSION into $PREFIX"
    curl -fsSL -o "$WORK/MacPorts.tar.bz2" \
        "https://github.com/macports/macports-base/releases/download/v$MACPORTS_VERSION/MacPorts-$MACPORTS_VERSION.tar.bz2"
    echo "$MACPORTS_SHA256  $WORK/MacPorts.tar.bz2" | shasum -a 256 -c - > /dev/null
    rm -rf "$WORK/MacPorts-$MACPORTS_VERSION"
    tar xjf "$WORK/MacPorts.tar.bz2" -C "$WORK"
    (cd "$WORK/MacPorts-$MACPORTS_VERSION" &&
        ./configure --prefix="$PREFIX" --with-applications-dir="$PREFIX/Applications" \
                    --with-no-root-privileges --without-startupitems > "$WORK/macports-configure.log" &&
        make -j"$(sysctl -n hw.ncpu)" > "$WORK/macports-make.log" &&
        make install > "$WORK/macports-install.log")
fi

CONF="$PREFIX/etc/macports/macports.conf"
if ! grep -q "^# --- FPP.app" "$CONF"; then
    cat >> "$CONF" <<EOF

# --- FPP.app's dependency stack (SD/macOS-App/build-deps.sh) --------------
# Every port built here from source for macOS $TARGET, Apple Silicon and Intel:
# binary archives are built for the build Mac's own macOS.
macosx_deployment_target	$TARGET
buildfromsource     	always
universal_archs     	$ARCHS
developer_dir       	$DEVELOPER_DIR
keeplogs            	yes
EOF
fi
# Universal everywhere; macOS's own graphics rather than X11; no GTK or
# PulseAudio (GStreamer's good plugins default to both; audio is CoreAudio);
# no VMAF in FFmpeg; GraphicsMagick at 16 bits a channel, as Homebrew and
# Debian ship it.  These apply to every port, dependencies included.
VARIANTS="$PREFIX/etc/macports/variants.conf"
FPP_VARIANTS="+universal -x11 +quartz -gtk3 -pulseaudio -vmaf +q16 -q8"
sed -i '' -e '/^+universal/d' "$VARIANTS"
echo "$FPP_VARIANTS" >> "$VARIANTS"

# --- the ports tree ----------------------------------------------------------
PORTS_TREE="$WORK/ports"
STAMP="$PORTS_COMMIT $(cat "$HERE"/macports/*.diff | shasum -a 256 | cut -c1-16)"
if [ "$(cat "$WORK/ports.stamp" 2> /dev/null)" != "$STAMP" ]; then
    echo "fetching the ports tree at $PORTS_COMMIT"
    rm -rf "$PORTS_TREE"
    mkdir -p "$PORTS_TREE"
    git -C "$PORTS_TREE" init -q
    git -C "$PORTS_TREE" fetch -q --depth 1 "$PORTS_REPO" "$PORTS_COMMIT"
    git -C "$PORTS_TREE" checkout -q FETCH_HEAD
    for p in "$HERE"/macports/*.diff; do
        git -C "$PORTS_TREE" apply "$p"
    done
    (cd "$PORTS_TREE" && portindex > "$WORK/portindex.log")
    echo "$STAMP" > "$WORK/ports.stamp"
fi
# The only source of ports: never the rsync tree selfupdate would fetch.
sed -i '' -e "s|^[^#].*\[default\]\$|file://$PORTS_TREE [default]|" "$PREFIX/etc/macports/sources.conf"

# --- ports -------------------------------------------------------------------
# PHP and the extensions FPP's pages use that MacPorts builds separately
# (ctype, dom, fileinfo, session, simplexml, tokenizer and bcmath are
# in its php84 itself).
PORTS=(
    php84 php84-fpm php84-curl php84-iconv php84-intl php84-mbstring php84-openssl php84-posix
    php84-sockets php84-zip php84-opcache
    gstreamer1 gstreamer1-gst-plugins-base gstreamer1-gst-plugins-good
    GraphicsMagick jq
    jsoncpp taglib mosquitto libusb zstd curl openssl3 libtool lcms2 freetype
    # for drogon and GStreamer's bad plugins (below)
    pkgconfig brotli c-ares libxml2
)
# A port's build folder outlives only a build that failed: an earlier run's,
# perhaps with other variants, which MacPorts would refuse to continue.
rm -rf "${PREFIX:?}"/var/macports/build/*

# Tools that only run during the build, for this Mac alone.  Built
# universal, a tool's own build runs its Intel half (cmake's bootstrap, under
# Rosetta), which calls the developer tools' shims (/usr/bin/make) as Intel,
# and the Command Line Tools' libxcrun has no Intel half from macOS 27 on.
# Mesa is one too: GStreamer's Cocoa GL takes only its headers; and without
# llvmpipe, which would mean building LLVM.  (A variant applies to the port
# named just before it.)
port -N install cmake -universal ninja -universal meson -universal gmake -universal \
    nasm -universal mesa -universal -llvmpipe
port -N install "${PORTS[@]}"

# "php" for FPP's build (it generates www/fppdefines.php with it).
port -N select --set php php84 > /dev/null

# --- drogon ------------------------------------------------------------------
CMAKE_COMMON=(-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON -DBUILD_TESTING=OFF
              -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_PREFIX_PATH="$PREFIX"
              -DCMAKE_OSX_DEPLOYMENT_TARGET="$TARGET" -DCMAKE_OSX_ARCHITECTURES="${ARCHS// /;}"
              -DCMAKE_INSTALL_NAME_DIR="$PREFIX/lib" -DCMAKE_FIND_FRAMEWORK=LAST
              # trantor builds with -Werror, and macOS's libc++ marks
              # std::future::get() [[nodiscard]] (Debian's libstdc++ doesn't).
              -DCMAKE_CXX_FLAGS=-Wno-error=unused-result)
if [ ! -f "$PREFIX/lib/libdrogon.dylib" ]; then
    echo "building drogon ($DROGON_REF)"
    rm -rf "${WORK:?}/drogon" "${WORK:?}/trantor-build" "${WORK:?}/drogon-build"
    git clone -q --depth 1 --branch "$DROGON_REF" --recurse-submodules --shallow-submodules "$DROGON_REPO" "$WORK/drogon"
    cmake -S "$WORK/drogon/trantor" -B "$WORK/trantor-build" "${CMAKE_COMMON[@]}" \
        -DBUILD_C-ARES=ON -DTRANTOR_USE_TLS=openssl > "$WORK/trantor-cmake.log"
    cmake --build "$WORK/trantor-build" -j "$(sysctl -n hw.ncpu)" > "$WORK/trantor-build.log"
    cmake --install "$WORK/trantor-build" > /dev/null
    cmake -S "$WORK/drogon" -B "$WORK/drogon-build" "${CMAKE_COMMON[@]}" -DUSE_SUBMODULE=OFF \
        -DBUILD_CTL=OFF -DBUILD_EXAMPLES=OFF -DBUILD_ORM=ON -DBUILD_REDIS=OFF \
        -DUSE_POSTGRESQL=OFF -DUSE_MYSQL=OFF -DUSE_SQLITE3=OFF -DBUILD_YAML_CONFIG=OFF -DBUILD_BROTLI=ON \
        > "$WORK/drogon-cmake.log"
    cmake --build "$WORK/drogon-build" -j "$(sysctl -n hw.ncpu)" > "$WORK/drogon-build.log"
    cmake --install "$WORK/drogon-build" > /dev/null
fi

# --- GStreamer: the RTSP server, and the bad plugins FPP uses ----------------
# Releases matching the GStreamer MacPorts built, each architecture built on
# its own (meson can't check for a framework with two -arch flags) and the
# two joined with lipo.

# gst_fetch NAME: the release's source, checked against its published sum.
gst_fetch() {
    local name="$1" url="https://gstreamer.freedesktop.org/src/$1/$1-$GST_VERSION.tar.xz"
    curl -fsSL -o "$WORK/$name.tar.xz" "$url"
    curl -fsSL -o "$WORK/$name.tar.xz.sha256sum" "$url.sha256sum"
    echo "$(cut -d' ' -f1 "$WORK/$name.tar.xz.sha256sum")  $WORK/$name.tar.xz" | shasum -a 256 -c - > /dev/null
    rm -rf "${WORK:?}/$name-$GST_VERSION"
    tar xJf "$WORK/$name.tar.xz" -C "$WORK"
}

# merge_stages NAME: installs what each architecture's build put in its
# stage ($WORK/NAME-stage-ARCH) into PREFIX: a Mach-O file joined from every
# stage, anything else (headers, .pc) from the first.
merge_stages() {
    local name="$1" a f first
    first="${ARCHS%% *}"
    (cd "$WORK/$name-stage-$first$PREFIX" && find . \( -type f -o -type l \)) | while IFS= read -r f; do
        mkdir -p "$(dirname "$PREFIX/$f")"
        if [ ! -L "$WORK/$name-stage-$first$PREFIX/$f" ] &&
            file "$WORK/$name-stage-$first$PREFIX/$f" | grep -q Mach-O; then
            lipo -create $(for a in $ARCHS; do echo "$WORK/$name-stage-$a$PREFIX/$f"; done) -output "$PREFIX/$f"
            unstage "$name" "$PREFIX/$f"
        else
            rm -f "$PREFIX/$f"
            cp -a "$WORK/$name-stage-$first$PREFIX/$f" "$PREFIX/$f"
        fi
    done
}

# unstage NAME FILE: some installs (FFmpeg's, with DESTDIR) write the stage
# into the install names; each architecture's slice names its own stage.
# Those become the PREFIX paths they stand for, and the file is signed again
# (install_name_tool voids the linker's signature, without which an arm64
# binary does not run).
unstage() {
    local name="$1" f="$2" a s p
    for a in $ARCHS; do
        s="$WORK/$name-stage-$a"
        p="$(otool -arch "$a" -D "$f" | sed -n 2p)"
        [ "${p#"$s"}" = "$p" ] || install_name_tool -id "${p#"$s"}" "$f" 2> /dev/null
        otool -arch "$a" -L "$f" | sed -n 's/^[[:space:]]*\(.*\) (compatibility.*/\1/p' |
            while IFS= read -r p; do
                [ "${p#"$s"}" = "$p" ] || install_name_tool -change "$p" "${p#"$s"}" "$f" 2> /dev/null
            done
    done
    codesign --force --sign - "$f" 2> /dev/null
}

# meson_universal NAME SOURCE [meson options]: built and installed for each
# architecture on its own, then merged.
meson_universal() {
    local name="$1" src="$2" a flags
    shift 2
    for a in $ARCHS; do
        flags="-arch $a -mmacosx-version-min=$TARGET"
        rm -rf "${WORK:?}/$name-build-$a" "${WORK:?}/$name-stage-$a"
        CFLAGS="$flags" CXXFLAGS="$flags" OBJCFLAGS="$flags" LDFLAGS="$flags" \
            meson setup "$WORK/$name-build-$a" "$src" --prefix="$PREFIX" --buildtype=release "$@" \
            > "$WORK/$name-meson-$a.log"
        ninja -C "$WORK/$name-build-$a" > "$WORK/$name-build-$a.log"
        DESTDIR="$WORK/$name-stage-$a" ninja -C "$WORK/$name-build-$a" install > /dev/null
    done
    merge_stages "$name"
}

GST_VERSION="$(pkg-config --modversion gstreamer-1.0)"
GST_COMMON=(-Dexamples=disabled -Dtests=disabled -Dintrospection=disabled -Ddoc=disabled)

if [ "$(pkg-config --modversion gstreamer-rtsp-server-1.0 2> /dev/null)" != "$GST_VERSION" ]; then
    echo "building gst-rtsp-server $GST_VERSION"
    gst_fetch gst-rtsp-server
    meson_universal rtsp "$WORK/gst-rtsp-server-$GST_VERSION" "${GST_COMMON[@]}"
fi

# The bad plugins FPP's pipelines use: Apple's VideoToolbox decoders and
# AVFoundation capture (applemedia), the H.264/H.265 parsers (videoparsers),
# rtpsrc/rtpsink (rtp), HLS and DASH, MPEG-TS and -PS demuxers, AIFF.
BAD_PLUGINS="applemedia videoparsers rtp hls dash mpegtsdemux mpegdemux aiff"
if [ "$(cat "$WORK/gst-plugins-bad.stamp" 2> /dev/null)" != "$GST_VERSION $BAD_PLUGINS" ]; then
    echo "building gst-plugins-bad $GST_VERSION ($BAD_PLUGINS)"
    gst_fetch gst-plugins-bad
    # gl: GStreamer GL, which applemedia's decoders hand frames over in.
    BAD_OPTS=(-Dauto_features=disabled -Dnls=disabled -Dgpl=disabled -Dhls-crypto=openssl -Dgl=enabled)
    for p in $BAD_PLUGINS; do
        BAD_OPTS+=("-D$p=enabled")
    done
    meson_universal bad "$WORK/gst-plugins-bad-$GST_VERSION" "${GST_COMMON[@]}" "${BAD_OPTS[@]}"
    echo "$GST_VERSION $BAD_PLUGINS" > "$WORK/gst-plugins-bad.stamp"
fi

# --- FFmpeg, and GStreamer's libav plugin on it ------------------------------
if [ "$(pkg-config --modversion libavcodec 2> /dev/null)" = "" ] ||
    [ "$(cat "$WORK/ffmpeg.stamp" 2> /dev/null)" != "$FFMPEG_VERSION" ]; then
    echo "building FFmpeg $FFMPEG_VERSION"
    curl -fsSL -o "$WORK/ffmpeg.tar.xz" "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz"
    echo "$FFMPEG_SHA256  $WORK/ffmpeg.tar.xz" | shasum -a 256 -c - > /dev/null
    for a in $ARCHS; do
        rm -rf "${WORK:?}/ffmpeg-$a" "${WORK:?}/ffmpeg-stage-$a"
        mkdir -p "$WORK/ffmpeg-$a"
        tar xJf "$WORK/ffmpeg.tar.xz" -C "$WORK/ffmpeg-$a" --strip-components 1
        cross=()
        [ "$a" = "$(uname -m)" ] || cross=(--enable-cross-compile --target-os=darwin)
        (cd "$WORK/ffmpeg-$a" &&
            ./configure --prefix="$PREFIX" --arch="$a" "${cross[@]}" --cc="clang -arch $a" --cxx="clang++ -arch $a" \
                --extra-cflags="-mmacosx-version-min=$TARGET -I$PREFIX/include" \
                --extra-ldflags="-mmacosx-version-min=$TARGET -L$PREFIX/lib" \
                --enable-shared --disable-static --disable-doc --disable-debug --disable-ffplay \
                --disable-sdl2 --disable-xlib --disable-libxcb > "$WORK/ffmpeg-configure-$a.log" &&
            make -j"$(sysctl -n hw.ncpu)" > "$WORK/ffmpeg-build-$a.log" &&
            make install DESTDIR="$WORK/ffmpeg-stage-$a" > /dev/null)
    done
    merge_stages ffmpeg
    echo "$FFMPEG_VERSION" > "$WORK/ffmpeg.stamp"
fi
if [ "$(cat "$WORK/gst-libav.stamp" 2> /dev/null)" != "$GST_VERSION $FFMPEG_VERSION" ]; then
    echo "building gst-libav $GST_VERSION"
    gst_fetch gst-libav
    meson_universal libav "$WORK/gst-libav-$GST_VERSION" -Dtests=disabled -Ddoc=disabled
    echo "$GST_VERSION $FFMPEG_VERSION" > "$WORK/gst-libav.stamp"
fi

# --- check -------------------------------------------------------------------
# Every library and program in the prefix for both architectures and for
# macOS $TARGET, but the build-only tools' (which run on this Mac alone); a
# port that ignored the settings would make the app unloadable on an older
# Mac.  Build-only means installed without +universal: those above, and what
# MacPorts builds only for this Mac (Perl, Python, texinfo...), which its own
# check refuses as a library of a universal port.  (build-app.sh checks every
# file of the app itself the same way.)
port -q installed active | awk '!/\+universal/ { print $1 }' | while IFS= read -r p; do
    port -q contents "$p"
done | sed 's/^ *//' > "$WORK/native-files.txt"
BAD=0
while IFS= read -r f; do
    grep -qxF "$f" "$WORK/native-files.txt" && continue
    if otool -L "$f" 2> /dev/null | grep -qF "$WORK/"; then
        echo "  $f: loads from the build folders ($WORK)" >&2
        BAD=1
    fi
    for a in $ARCHS; do
        # otool fails when the file has no such architecture: reported below.
        m="$( (otool -arch "$a" -l "$f" 2> /dev/null || true) |
            awk '/LC_BUILD_VERSION/ { b = 1 } /LC_VERSION_MIN_MACOSX/ { v = 1 }
                b && $1 == "minos" && m == "" { m = $2 } v && $1 == "version" && m == "" { m = $2 }
                END { print m }')"
        if [ -z "$m" ]; then
            echo "  $f: no $a" >&2
            BAD=1
        elif [ "$(printf '%s\n%s\n' "$m" "$TARGET" | sort -V | tail -1)" != "$TARGET" ]; then
            echo "  $f: $a needs macOS $m" >&2
            BAD=1
        fi
    done
done < <(find "$PREFIX/lib" "$PREFIX/bin" "$PREFIX/sbin" -type f \( -name '*.dylib' -o -name '*.so' -o -perm -u+x \) \
             -not -path "$PREFIX/libexec/macports/*" -not -path "$PREFIX/bin/port*" \
             -not -path "$PREFIX/bin/daemondo" -print0 2> /dev/null |
         xargs -0 file | awk -F: '/Mach-O/ && !/ \(for architecture / { print $1 }')
[ "$BAD" = 0 ] || { echo "the binaries above are not universal for macOS $TARGET" >&2; exit 1; }

# What make-fpp.sh and build-app.sh build FPP and the app for.
mkdir -p "$PREFIX/share/fpp"
printf 'FPP_DEPS_TARGET=%s\nFPP_DEPS_ARCHS="%s"\n' "$TARGET" "$ARCHS" > "$PREFIX/share/fpp/deps.env"
echo "dependencies ready in $PREFIX (macOS $TARGET, $ARCHS)"
