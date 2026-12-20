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
# those three variables are taken from the file.

set -e
set -o pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
TREE="$(cd "$HERE/../.." && pwd)"
OUT="$PWD"
SIGN=""
ADHOC=0
NOTARIZE=1
while [ $# -gt 0 ]; do
    case "$1" in
        -o) OUT="$2"; shift 2 ;;
        --sign) SIGN="$2"; shift 2 ;;
        --adhoc) ADHOC=1; shift ;;
        --no-notarize) NOTARIZE=0; shift ;;
        *) echo "usage: $0 [-o OUTDIR] [--sign IDENTITY | --adhoc] [--no-notarize]" >&2; exit 2 ;;
    esac
done

NOTARIZE_EMAIL="" NOTARIZE_PWD="" DEVELOPMENT_TEAM=""
INFO="${FPP_NOTARIZE_INFO:-$HOME/.apple-notarize-info}"
if [ "$ADHOC" = 0 ] && [ -f "$INFO" ]; then
    # Sourced in a subshell, so nothing else in it reaches this script's
    # environment or the tools it runs.
    eval "$(. "$INFO" > /dev/null 2>&1
            for v in NOTARIZE_EMAIL NOTARIZE_PWD DEVELOPMENT_TEAM; do printf '%s=%q\n' "$v" "${!v}"; done)"
fi
if [ "$ADHOC" = 1 ]; then
    SIGN="-"
elif [ -z "$SIGN" ] && [ -n "$DEVELOPMENT_TEAM" ]; then
    SIGN="$(security find-identity -v -p codesigning |
            awk -v team="($DEVELOPMENT_TEAM)\"" 'index($0, "\"Developer ID Application:") && index($0, team) { print $2; exit }')"
    [ -n "$SIGN" ] || { echo "no \"Developer ID Application\" identity for team $DEVELOPMENT_TEAM ($INFO) in the keychain" >&2; exit 1; }
    echo "signing with the Developer ID Application identity of team $DEVELOPMENT_TEAM ($INFO)"
fi
SIGN="${SIGN:--}"

BREW="$(brew --prefix 2>/dev/null || echo /opt/homebrew)"
need() {
    [ -e "$1" ] || { echo "missing: $1 ($2)" >&2; exit 1; }
}
need "$TREE/src/fppd" "build FPP first: make in src/"
need "$TREE/src/fpp-frontdoor" "build FPP first: make in src/"
need "$BREW/opt/php/sbin/php-fpm" "brew install php"
need "$BREW/opt/gstreamer/libexec/gstreamer-1.0/gst-plugin-scanner" "brew install gstreamer"

APP="$OUT/FPP.app"
C="$APP/Contents"
R="$C/Resources"
rm -rf "$APP"
mkdir -p "$C/MacOS" "$C/Frameworks" "$R/bin" "$R/sbin" "$R/libexec" "$R/php/conf.d" "$R/fpp/src"

# --- FPP's own files ---------------------------------------------------------
# What runs (www, scripts, etc, capes) and the built programs and libraries,
# not the sources or objects.  The UI reads its version from
# www/fppversion.php, which the build generated; there is no git in the app.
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
cp "$BREW/opt/php/sbin/php-fpm" "$R/sbin/"
cp "$BREW/opt/php/bin/php" "$R/bin/"
cp "$HERE/php.ini" "$R/php/php.ini"

# --- tools FPP's PHP and scripts call that macOS lacks -----------------------
# jq: the CSP generator and many scripts.  macOS has /usr/bin/jq from 15 on;
# the app runs on the macOS it was built on or later (Homebrew's libraries
# are built for it), so it needs its own only when built on 14 or earlier.
if [ "$(sw_vers -productVersion | cut -d. -f1)" -lt 15 ]; then
    need "$BREW/bin/jq" "brew install jq"
    cp "$(realpath "$BREW/bin/jq")" "$R/bin/jq"
fi
for t in ffmpeg ffprobe gm; do
    [ -x "$BREW/bin/$t" ] && cp "$(realpath "$BREW/bin/$t")" "$R/bin/$t"
done

# git: the app is no git checkout, and on a Mac without Xcode's command-line
# tools /usr/bin/git raises a dialog offering to install them.  FPP's version
# helpers fall back to "Unknown" when git fails.
cat > "$R/bin/git" <<'GIT'
#!/bin/sh
# FPP.app is not a git checkout.  (Present so that macOS's /usr/bin/git stub
# never asks the user to install developer tools.)
exit 128
GIT
chmod 755 "$R/bin/git"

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
    dtls srtp webrtc interleave level"
mkdir -p "$R/gstreamer-1.0"
for p in $GST_PLUGINS; do
    f="$BREW/lib/gstreamer-1.0/libgst$p.dylib"
    if [ -e "$f" ]; then
        cp "$f" "$R/gstreamer-1.0/"
    else
        echo "note: GStreamer plugin $p is not installed; leaving it out" >&2
    fi
done
cp "$BREW/opt/gstreamer/libexec/gstreamer-1.0/gst-plugin-scanner" "$R/libexec/"
# The soup plugin (souphttpsrc) opens libsoup by name at run time, so no
# walk of load commands finds it: ship it, found through the launcher's
# DYLD_FALLBACK_LIBRARY_PATH.
need "$BREW/opt/libsoup/lib/libsoup-3.0.0.dylib" "brew install libsoup"
cp "$(realpath "$BREW/opt/libsoup/lib/libsoup-3.0.0.dylib")" "$C/Frameworks/libsoup-3.0.0.dylib"
# GIO's TLS module, for https sources (souphttpsrc).
if [ -d "$BREW/lib/gio/modules" ]; then
    mkdir -p "$R/gio-modules"
    cp "$BREW"/lib/gio/modules/libgio*.so "$R/gio-modules/" 2>/dev/null || true
fi

# --- GraphicsMagick ----------------------------------------------------------
GMDIR="$(realpath "$BREW/opt/graphicsmagick")"
mkdir -p "$R/GraphicsMagick"
cp -R "$GMDIR/lib/GraphicsMagick/modules-Q16" "$R/GraphicsMagick/"
cp -R "$GMDIR/lib/GraphicsMagick/config" "$R/GraphicsMagick/config"
cp -R "$GMDIR/share/GraphicsMagick/config" "$R/GraphicsMagick/share-config"
# Its module loader (libltdl) finds a coder through its .la file, which
# names Homebrew's folder as installed=yes, libdir=...: libltdl would try
# that folder first, and load Homebrew's coder wherever Homebrew has one.
# Marked not installed, it loads the one beside the .la file.
find "$R/GraphicsMagick" -name '*.la' -exec sed -i '' -e "s/^installed=.*/installed=no/" -e "s/^libdir=.*/libdir=''/" {} +

# --- the app itself ----------------------------------------------------------
VERSION="$(sed -n 's/.*return "\(.*\)";.*/\1/p' "$TREE/www/fppversion.php" | head -1)"
SHORT="$(echo "$VERSION" | sed -E 's/^([0-9]+(\.[0-9x]+)*).*/\1/')"
MINOS="$(sw_vers -productVersion | cut -d. -f1).0"
sed -e "s|@VERSION@|${SHORT:-0}|" -e "s|@BUILD@|${VERSION:-0}|" -e "s|@MINOS@|$MINOS|" "$HERE/Info.plist" > "$C/Info.plist"
clang -fobjc-arc -O2 -Wl,-headerpad_max_install_names -mmacosx-version-min="$MINOS" -framework Cocoa -o "$C/MacOS/FPP" "$HERE/Launcher.m"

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

# --- notarize ----------------------------------------------------------------
if [ "$SIGN" != "-" ] && [ "$NOTARIZE" = 1 ] && [ -n "$NOTARIZE_EMAIL" ] && [ -n "$NOTARIZE_PWD" ]; then
    TEAM="${DEVELOPMENT_TEAM:-$(codesign -dv "$APP" 2>&1 | sed -n 's/^TeamIdentifier=//p')}"
    ZIP="$(mktemp -d)/FPP.zip"
    ditto -c -k --keepParent "$APP" "$ZIP"
    echo "sending $APP to Apple's notary service (team $TEAM); this takes a few minutes"
    # notarytool takes the password on its command line or from a keychain
    # profile; the file gives it, so it is on the command line while this runs.
    RESULT="$(xcrun notarytool submit "$ZIP" --apple-id "$NOTARIZE_EMAIL" --password "$NOTARIZE_PWD" \
              --team-id "$TEAM" --wait --output-format json)" || true
    rm -rf "$(dirname "$ZIP")"
    STATUS="$(echo "$RESULT" | sed -n 's/.*"status" *: *"\([^"]*\)".*/\1/p' | head -1)"
    ID="$(echo "$RESULT" | sed -n 's/.*"id" *: *"\([^"]*\)".*/\1/p' | head -1)"
    if [ "$STATUS" != "Accepted" ]; then
        echo "notarization: ${STATUS:-failed} ${ID:+(see: xcrun notarytool log $ID --apple-id ... --team-id $TEAM)}" >&2
        echo "$RESULT" >&2
        exit 1
    fi
    xcrun stapler staple "$APP"
    spctl --assess --type execute -v "$APP"
elif [ "$SIGN" != "-" ] && [ "$NOTARIZE" = 1 ]; then
    echo "not notarized: no NOTARIZE_EMAIL/NOTARIZE_PWD in $INFO" >&2
fi

du -sh "$APP"
echo "built $APP ($VERSION)"
