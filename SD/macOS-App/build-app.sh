#!/bin/bash
#
# Builds FPP.app from a built FPP tree and the Homebrew packages it was built
# against (SD/FPP_Install_Mac.sh), as one self-contained app: nothing in it
# loads from Homebrew or needs it installed.
#
#   SD/macOS-App/build-app.sh [-o OUTDIR] [--sign IDENTITY | --adhoc] [--no-notarize]
#
# Build FPP first (make in src/, which also builds fpp-frontdoor).  The app is
# written to OUTDIR/FPP.app (default: the current directory).
#
# Signing: --sign IDENTITY signs with that identity (hardened runtime).  Without
# it, ~/.apple-notarize-info (or $FPP_NOTARIZE_INFO), the file xLights'
# release script reads, picks it: the "Developer ID Application" identity of
# its DEVELOPMENT_TEAM in the keychain.  With neither, or with --adhoc, the app
# is signed ad hoc, which runs on this Mac only.
#
# Notarization: a Developer ID signed app is sent to Apple's notary service
# when that file also gives NOTARIZE_EMAIL and NOTARIZE_PWD (an app-specific
# password), and the ticket is stapled to it; --no-notarize skips that.  Only
# those three variables are taken from the file (signing.sh).
#
# The icon is www/images/redesign/app-icon.svg, the web UI's own, rendered
# with rsvg-convert (librsvg, which Homebrew's gstreamer brings).  For a DMG
# to hand out, run build-dmg.sh on the app.

set -e
set -o pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
TREE="$(cd "$HERE/../.." && pwd)"
OUT="$PWD"
SIGN=""
ADHOC=0
NOTARIZE=1
DEPS=""
while [ $# -gt 0 ]; do
    case "$1" in
        -o) OUT="$2"; shift 2 ;;
        --sign) SIGN="$2"; shift 2 ;;
        --adhoc) ADHOC=1; shift ;;
        --no-notarize) NOTARIZE=0; shift ;;
        --deps) DEPS="$2"; shift 2 ;;
        *) echo "usage: $0 [-o OUTDIR] [--sign IDENTITY | --adhoc] [--no-notarize] [--deps DEPS|-]" >&2; exit 2 ;;
    esac
done
# Absolute and with no links in it: the link check compares realpath's
# answers (physical, absolute) against the app's own path.
mkdir -p "$OUT" && OUT="$(cd "$OUT" && pwd -P)" || exit 1

. "$HERE/signing.sh"
signing_setup "$ADHOC" "$SIGN"

need() {
    [ -e "$1" ] || { echo "missing: $1 ($2)" >&2; exit 1; }
}
# Where the libraries and programs the app is made of come from: Homebrew
# (an app for the build Mac's macOS and later, its architecture only), or
# with --deps an unpacked fpp-dependencies bundle ("-": the one
# SD/desktop-deps/VERSION names, downloaded if need be) or a prefix
# build-deps.sh made, for the macOS and architectures recorded there.  FPP
# must have been built against the same one (make-fpp.sh).
[ "$DEPS" != - ] || DEPS="$("$HERE/../desktop-deps/fetch.sh" macos)"
if [ -n "$DEPS" ] && [ -f "$DEPS/BUILD_INFO.txt" ] && [ -d "$DEPS/GStreamer.framework" ]; then
    DEPS="$(cd "$DEPS" && pwd)"
    MINOS="$(sed -n 's/^macos_target=//p' "$DEPS/BUILD_INFO.txt")"
    ARCHS="$(sed -n 's/^archs=//p' "$DEPS/BUILD_INFO.txt")"
    GST="$DEPS/GStreamer.framework/Versions/1.0"
    PHP_FPM="$DEPS/bin/php-fpm"
    PHP_CLI="$DEPS/bin/php"
    PHP_EXT="$DEPS/lib/php/extensions"
    GST_LIB="$GST/lib"
    GST_SCANNER="$GST/libexec/gstreamer-1.0/gst-plugin-scanner"
    GM_LIB="$(ls -d "$DEPS"/lib/GraphicsMagick* 2>/dev/null | head -1)"
    GM_SHARE="$(ls -d "$DEPS"/share/GraphicsMagick* 2>/dev/null | head -1)"
    TOOLS="$DEPS/bin/ffmpeg $DEPS/bin/ffprobe $DEPS/bin/gm"
    JQ="$DEPS/bin/jq"
    export FPP_MACOS_DEPS="$DEPS"
    for a in $ARCHS; do
        lipo "$TREE/src/fppd" -verify_arch "$a" 2>/dev/null ||
            { echo "src/fppd has no $a: build FPP with SD/macOS-App/make-fpp.sh $DEPS" >&2; exit 1; }
    done
elif [ -n "$DEPS" ]; then
    DEPS="$(cd "$DEPS" && pwd)"
    need "$DEPS/share/fpp/deps.env" "an fpp-dependencies bundle or SD/macOS-App/build-deps.sh $DEPS"
    . "$DEPS/share/fpp/deps.env"
    MINOS="$FPP_DEPS_TARGET"
    ARCHS="$FPP_DEPS_ARCHS"
    PHP_FPM="$DEPS/sbin/php-fpm84"
    PHP_CLI="$DEPS/bin/php84"
    PHP_EXT="$(ls -d "$DEPS"/lib/php84/extensions/no-debug-non-zts-* 2>/dev/null | head -1)"
    GST_LIB="$DEPS/lib"
    GST_SCANNER="$DEPS/libexec/gstreamer-1.0/gst-plugin-scanner"
    GM_LIB="$(ls -d "$DEPS"/lib/GraphicsMagick* 2>/dev/null | head -1)"
    GM_SHARE="$(ls -d "$DEPS"/share/GraphicsMagick* 2>/dev/null | head -1)"
    TOOLS="$DEPS/bin/ffmpeg $DEPS/bin/ffprobe $DEPS/bin/gm"
    JQ="$DEPS/bin/jq"
    export FPP_MACOS_DEPS="$DEPS"
    # FPP itself must have been built for the same: a Homebrew-built fppd in
    # an app of the prefix's libraries loads neither.
    for a in $ARCHS; do
        lipo "$TREE/src/fppd" -verify_arch "$a" 2> /dev/null ||
            { echo "src/fppd has no $a: build FPP with SD/macOS-App/make-fpp.sh $DEPS" >&2; exit 1; }
    done
else
    BREW="$(brew --prefix 2>/dev/null || echo /opt/homebrew)"
    # Homebrew's libraries are built for the Mac they were installed on,
    # to its minor version (a 27.2 Mac's need 27.2).
    MINOS="$(sw_vers -productVersion | cut -d. -f1-2)"
    ARCHS="$(uname -m)"
    PHP_FPM="$BREW/opt/php/sbin/php-fpm"
    PHP_CLI="$BREW/opt/php/bin/php"
    PHP_EXT=""
    GST_LIB="$BREW/lib"
    GST_SCANNER="$BREW/opt/gstreamer/libexec/gstreamer-1.0/gst-plugin-scanner"
    GMDIR="$(realpath "$BREW/opt/graphicsmagick")"
    GM_LIB="$GMDIR/lib/GraphicsMagick"
    GM_SHARE="$GMDIR/share/GraphicsMagick"
    TOOLS="$BREW/bin/ffmpeg $BREW/bin/ffprobe $BREW/bin/gm"
    JQ="$BREW/bin/jq"
fi
need "$TREE/src/fppd" "build FPP first: make in src/"
need "$TREE/src/fpp-frontdoor" "build FPP first: make in src/"
need "$PHP_FPM" "PHP's php-fpm"
need "$GST_SCANNER" "GStreamer"
need "$GM_LIB/config" "GraphicsMagick"
command -v rsvg-convert > /dev/null || { echo "missing: rsvg-convert (brew install librsvg)" >&2; exit 1; }
ARCHFLAGS=""
for a in $ARCHS; do
    ARCHFLAGS="$ARCHFLAGS -arch $a"
done

APP="$OUT/FPP.app"
C="$APP/Contents"
R="$C/Resources"
rm -rf "$APP"
mkdir -p "$C/MacOS" "$C/Frameworks" "$R/bin" "$R/sbin" "$R/libexec" "$R/php/conf.d" "$R/fpp/src"

# --- FPP's own files ---------------------------------------------------------
# What runs (www, scripts, etc, capes) and the built programs and libraries,
# not the sources or objects.  The UI reads its version from
# www/fppversion.php, which the build generated: the app is no git checkout.
for d in www scripts etc capes; do
    rsync -a --exclude '.git*' --exclude '.DS_Store' "$TREE/$d" "$R/fpp/"
done
# www/virtualdisplay_assets is a link to the appliance's media folder; the
# front door serves that path from the media folder itself.
rm -f "$R/fpp/www/virtualdisplay_assets"
for f in LICENSE*; do
    cp "$TREE/$f" "$R/fpp/" 2>/dev/null || true
done
cp "$TREE/src/fppd" "$TREE/src/fpp" "$TREE/src/fppmm" "$TREE/src/fsequtils" "$TREE/src/fpp-frontdoor" "$R/fpp/src/"
cp "$TREE"/src/libfpp*.dylib "$R/fpp/src/"
mkdir -p "$R/fpp/media" "$R/fpp/plugins"
cp -R "$TREE/media/." "$R/fpp/media/" 2>/dev/null || true
# Never ship a generated policy or a local build's leftovers.
rm -f "$R/fpp/etc/apache2.csp"

# The version the UI shows, from the build: make regenerates it only when
# fppversion.sh changes, so a tree built before a pull still names the old
# commit.
if git -C "$TREE" rev-parse --git-dir >/dev/null 2>&1; then
    head="$(git -C "$TREE" rev-parse --short=9 HEAD)"
    if ! grep -q "g$head" "$TREE/www/fppversion.php"; then
        echo "warning: www/fppversion.php is not for HEAD ($head): rm src/fppversion.c and make, for the right version" >&2
    fi
fi

# www/fppdefines.php must be the generator's output: a copy of the generator
# itself (an old make with short tags off) reads ../src/Sequence.h at page
# load, which the app does not have.
grep -q "^define('FPPD_MAX_CHANNELS'" "$TREE/www/fppdefines.php" ||
    { echo "www/fppdefines.php holds no defines: rm src/fppversion.c and make" >&2; exit 1; }

# --- PHP ---------------------------------------------------------------------
cp "$PHP_FPM" "$R/sbin/php-fpm"
cp "$PHP_CLI" "$R/bin/php"
cp "$HERE/php.ini" "$R/php/php.ini"
# Homebrew's PHP has its extensions built in; MacPorts' are modules, loaded
# from the app's own folder (the launcher sets FPP_PHP_EXTENSIONS to it).
if [ -n "$PHP_EXT" ]; then
    mkdir -p "$R/php/extensions"
    {
        echo '; The PHP extensions FPP.app ships (build-app.sh)'
        echo 'extension_dir = "${FPP_PHP_EXTENSIONS}"'
    } > "$R/php/conf.d/extensions.ini"
    for f in "$PHP_EXT"/*.so; do
        cp "$f" "$R/php/extensions/"
        n="$(basename "$f")"
        case "$n" in
            opcache.so) echo "zend_extension = $n" ;;
            *) echo "extension = $n" ;;
        esac >> "$R/php/conf.d/extensions.ini"
    done
fi

# --- tools FPP's PHP and scripts call that macOS lacks -----------------------
# jq: the CSP generator and many scripts.  macOS has /usr/bin/jq from 15 on,
# so the app needs its own when it runs on anything older.
if [ "${MINOS%%.*}" -lt 15 ]; then
    need "$JQ" "jq"
    cp "$(realpath "$JQ")" "$R/bin/jq"
fi
for t in $TOOLS; do
    [ -x "$t" ] && cp "$(realpath "$t")" "$R/bin/$(basename "$t")"
done

# git, which plugins are installed and updated with.  It finds its helper and
# templates from its own place, so they keep theirs beside it.
if [ -n "$DEPS" ] && [ -x "$DEPS/libexec/git-core/git-remote-https" ]; then
    cp "$DEPS/bin/git" "$R/bin/git"
    mkdir -p "$R/share"
    cp -R "$DEPS/libexec/git-core" "$R/libexec/"
    cp -R "$DEPS/share/git-core" "$R/share/"
else
    # Libraries without one.  On a Mac without Xcode's command-line tools
    # /usr/bin/git raises a dialog offering to install them, so there has to be
    # something in front of it.
    printf '#!/bin/sh\nexit 128\n' > "$R/bin/git"
    chmod 755 "$R/bin/git"
fi

# The licenses of the programs in bin, which have to come along with them, as
# has the source of the GPL and LGPL ones.
if [ -n "$DEPS" ] && [ -d "$DEPS/licenses" ]; then
    cp -R "$DEPS/licenses" "$R/"
    if [ -d "$DEPS/GStreamer.framework/Versions/1.0/share/licenses" ]; then
        cp -R "$DEPS/GStreamer.framework/Versions/1.0/share/licenses" "$R/licenses/gstreamer"
    fi
fi

# --- GStreamer ---------------------------------------------------------------
# The plugins fppd's pipelines use: playback, decoding, conversion, audio
# and video output, network sources.  Not all 270-odd Homebrew ships, which
# would bring in OpenCV, Qt, GTK and the like.
GST_PLUGINS="coreelements playback typefindfunctions app audioconvert audioresample volume
    audiorate audiomixer audioparsers autodetect osxaudio applemedia opengl videoconvertscale
    videorate videofilter videoparsersbad videocrop compositor overlaycomposition
    isomp4 matroska ogg vorbis opus flac wavparse mpg123 lame libav id3demux icydemux
    apetag audiofx deinterlace soup tcp udp rtp rtpmanager rtsp rtpmanagerbad dash
    hls adaptivedemux2 subparse pango jpeg png multifile mpegtsdemux mpegpsdemux aiff
    interleave level"
mkdir -p "$R/gstreamer-1.0"
for p in $GST_PLUGINS; do
    f="$GST_LIB/gstreamer-1.0/libgst$p.dylib"
    if [ -e "$f" ]; then
        cp "$f" "$R/gstreamer-1.0/"
    else
        echo "note: GStreamer plugin $p is not installed; leaving it out" >&2
    fi
done
cp "$GST_SCANNER" "$R/libexec/"
# The soup plugin (souphttpsrc) opens libsoup by name at run time, so no
# walk of load commands finds it: ship it, found through the launcher's
# DYLD_FALLBACK_LIBRARY_PATH.
if [ -e "$R/gstreamer-1.0/libgstsoup.dylib" ]; then
    need "$GST_LIB/libsoup-3.0.0.dylib" "libsoup"
    cp "$(realpath "$GST_LIB/libsoup-3.0.0.dylib")" "$C/Frameworks/libsoup-3.0.0.dylib"
fi
# GIO's TLS module, for https sources (souphttpsrc).
if [ -d "$GST_LIB/gio/modules" ]; then
    mkdir -p "$R/gio-modules"
    cp "$GST_LIB"/gio/modules/libgio*.so "$R/gio-modules/" 2>/dev/null || true
fi

# --- GraphicsMagick ----------------------------------------------------------
mkdir -p "$R/GraphicsMagick"
# Homebrew's loads its coders as modules; MacPorts' has them built in.
if [ -d "$GM_LIB/modules-Q16" ]; then
    cp -R "$GM_LIB/modules-Q16" "$R/GraphicsMagick/"
fi
cp -R "$GM_LIB/config" "$R/GraphicsMagick/config"
cp -R "$GM_SHARE/config" "$R/GraphicsMagick/share-config"
# Its module loader (libltdl) finds a coder through its .la file, which
# names Homebrew's folder as installed=yes, libdir=...: libltdl would try
# that folder first, and load Homebrew's coder wherever Homebrew has one.
# Marked not installed, it loads the one beside the .la file.
find "$R/GraphicsMagick" -name '*.la' -exec sed -i '' -e "s/^installed=.*/installed=no/" -e "s/^libdir=.*/libdir=''/" {} +

# --- the app itself ----------------------------------------------------------
VERSION="$(sed -n 's/.*return "\(.*\)";.*/\1/p' "$TREE/www/fppversion.php" | head -1)"
SHORT="$(echo "$VERSION" | sed -E 's/^([0-9]+(\.[0-9x]+)*).*/\1/')"
sed -e "s|@VERSION@|${SHORT:-0}|" -e "s|@BUILD@|${VERSION:-0}|" -e "s|@MINOS@|$MINOS|" "$HERE/Info.plist" > "$C/Info.plist"
# shellcheck disable=SC2086 # ARCHFLAGS is a list of flags
clang -fobjc-arc -O2 -Wl,-headerpad_max_install_names -mmacosx-version-min="$MINOS" $ARCHFLAGS \
    -framework Cocoa -framework ServiceManagement -o "$C/MacOS/FPP" "$HERE/Launcher.m"

# The icon: the web UI's app-icon.svg, which fills its 96x96 square, drawn
# on macOS's icon grid (an 824-point body centred on a 1024 canvas) by
# widening its viewBox, at every size an .icns holds.
ICONS="$(mktemp -d)"
sed 's|width="96" height="96" viewBox="0 0 96 96"|width="1024" height="1024" viewBox="-11.65 -11.65 119.3 119.3"|' \
    "$TREE/www/images/redesign/app-icon.svg" > "$ICONS/icon.svg"
grep -q 'viewBox="-11.65' "$ICONS/icon.svg" || { echo "www/images/redesign/app-icon.svg is no longer 96x96: fix the icon step" >&2; exit 1; }
mkdir "$ICONS/FPP.iconset"
for s in 16 32 128 256 512; do
    rsvg-convert -w "$s" -h "$s" -o "$ICONS/FPP.iconset/icon_${s}x${s}.png" "$ICONS/icon.svg"
    rsvg-convert -w $((s * 2)) -h $((s * 2)) -o "$ICONS/FPP.iconset/icon_${s}x${s}@2x.png" "$ICONS/icon.svg"
done
iconutil -c icns -o "$R/FPP.icns" "$ICONS/FPP.iconset"
rm -rf "$ICONS"

# A link out of the bundle (or to nothing) makes Gatekeeper and the notary
# service reject the whole app ("invalid destination for symbolic link").
links_out() {
    local l t
    find "$APP" -type l | while read -r l; do
        t="$(cd "$(dirname "$l")" && realpath -q "$(readlink "$l")" 2>/dev/null)" || t=""
        if [ "${t#"$APP"/}" = "$t" ]; then
            echo "  ${l#"$APP"/} -> $(readlink "$l")"
        fi
    done
}
BAD="$(links_out)"
[ -z "$BAD" ] || { echo "links out of the bundle:" >&2; echo "$BAD" >&2; exit 1; }

# --- relocate and sign -------------------------------------------------------
python3 -I "$HERE/bundle_macho.py" "$APP" --sign "$SIGN" --entitlements "$HERE/entitlements.plist"

# Every program and library in the app for every architecture and for the
# macOS the app says it runs on (LSMinimumSystemVersion): one built for a
# newer macOS fails to load there, often only when a page first uses it.
BAD=0
while IFS= read -r f; do
    for a in $ARCHS; do
        # otool fails when the file has no such architecture: reported below.
        m="$( (otool -arch "$a" -l "$f" 2> /dev/null || true) |
            awk '/LC_BUILD_VERSION/ { b = 1 } /LC_VERSION_MIN_MACOSX/ { v = 1 }
                b && $1 == "minos" && m == "" { m = $2 } v && $1 == "version" && m == "" { m = $2 }
                END { print m }')"
        if [ -z "$m" ]; then
            echo "  ${f#"$APP"/}: no $a" >&2
            BAD=1
        elif [ "$(printf '%s\n%s\n' "$m" "$MINOS" | sort -V | tail -1)" != "$MINOS" ]; then
            echo "  ${f#"$APP"/}: $a needs macOS $m" >&2
            BAD=1
        fi
    done
done < <(find "$APP/Contents" -type f -print0 | xargs -0 file | awk -F: '/Mach-O/ && !/ \(for architecture / { print $1 }')
[ "$BAD" = 0 ] || { echo "the files above do not run on macOS $MINOS ($ARCHS)" >&2; exit 1; }

# --- symbols -----------------------------------------------------------------
# For the line numbers in crash reports (symbolicate.py).  They can only be
# made from this build's object files, and only fit this build: keep the zip
# with whatever is handed out.  Not in the app, which has nothing to read them.
SYMBOLS="$(mktemp -d)"
trap 'rm -rf "$SYMBOLS"' EXIT
mkdir "$SYMBOLS/FPP-$VERSION-dSYM"
for f in "$R"/fpp/src/*; do
    n="$(basename "$f")"
    # The app's own copy has been relocated and signed, neither of which
    # changes its UUID; the build tree's is the one with the paths to follow.
    dsymutil -o "$SYMBOLS/FPP-$VERSION-dSYM/$n.dSYM" "$TREE/src/$n" 2> "$SYMBOLS/$n.log" ||
        { cat "$SYMBOLS/$n.log" >&2; exit 1; }
    if [ "$(dwarfdump --uuid "$f" | awk '{ print $2 }' | sort)" != \
        "$(dwarfdump --uuid "$SYMBOLS/FPP-$VERSION-dSYM/$n.dSYM" | awk '{ print $2 }' | sort)" ]; then
        echo "the symbols of $n are not of the one in the app" >&2
        exit 1
    fi
done
rm -f "$OUT/FPP-$VERSION-dSYM.zip"
ditto -c -k --keepParent "$SYMBOLS/FPP-$VERSION-dSYM" "$OUT/FPP-$VERSION-dSYM.zip"
echo "symbols: $OUT/FPP-$VERSION-dSYM.zip"

# --- notarize ----------------------------------------------------------------
if [ "$NOTARIZE" = 1 ] && can_notarize; then
    notarize "$APP"
    spctl --assess --type execute -v "$APP"
elif [ "$SIGN" != "-" ] && [ "$NOTARIZE" = 1 ]; then
    echo "not notarized: no NOTARIZE_EMAIL/NOTARIZE_PWD in $NOTARIZE_INFO" >&2
fi

du -sh "$APP"
echo "built $APP ($VERSION)"
