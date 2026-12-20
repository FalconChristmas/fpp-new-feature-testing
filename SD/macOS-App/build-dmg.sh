#!/bin/bash
#
# Puts FPP.app in a DMG to hand out: a window with the app beside a link to
# /Applications and a background saying to drag one onto the other.
#
#   SD/macOS-App/build-dmg.sh [-o OUTDIR] [--sign IDENTITY | --adhoc] [--no-notarize] FPP.app
#
# Writes OUTDIR/FPP-<version>.dmg (default: beside the app), the version
# being the app's CFBundleVersion.  The DMG is signed and notarized as
# build-app.sh does the app (signing.sh: ~/.apple-notarize-info), and the
# ticket stapled to it; the app in it should already be notarized, which
# build-app.sh does, so that it opens on a Mac that is offline too.
#
# The window's layout is set through Finder, so the first run may ask to let
# the terminal control Finder; without that the DMG is still made, with
# Finder's default layout.

set -e
set -o pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
OUT=""
SIGN=""
ADHOC=0
NOTARIZE=1
APP=""
while [ $# -gt 0 ]; do
    case "$1" in
        -o) OUT="$2"; shift 2 ;;
        --sign) SIGN="$2"; shift 2 ;;
        --adhoc) ADHOC=1; shift ;;
        --no-notarize) NOTARIZE=0; shift ;;
        -*) echo "usage: $0 [-o OUTDIR] [--sign IDENTITY | --adhoc] [--no-notarize] FPP.app" >&2; exit 2 ;;
        *) APP="$1"; shift ;;
    esac
done
[ -d "$APP/Contents/MacOS" ] || { echo "usage: $0 [-o OUTDIR] [--sign IDENTITY | --adhoc] [--no-notarize] FPP.app" >&2; exit 2; }
APP="$(cd "$APP" && pwd)"
OUT="$(cd "${OUT:-$(dirname "$APP")}" && pwd)"
command -v rsvg-convert > /dev/null || { echo "missing: rsvg-convert (brew install librsvg)" >&2; exit 1; }

. "$HERE/signing.sh"
signing_setup "$ADHOC" "$SIGN"

VERSION="$(/usr/libexec/PlistBuddy -c "Print CFBundleVersion" "$APP/Contents/Info.plist")"
SHORT="$(/usr/libexec/PlistBuddy -c "Print CFBundleShortVersionString" "$APP/Contents/Info.plist")"
DMG="$OUT/FPP-$VERSION.dmg"
VOLNAME="FPP $SHORT"

# A DMG for other Macs holds a notarized app: say so when it isn't.
if [ "$SIGN" != "-" ] && ! xcrun stapler validate -q "$APP" 2>/dev/null; then
    echo "warning: $APP has no notarization ticket stapled; build it with build-app.sh (notarized) first" >&2
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# --- the contents ------------------------------------------------------------
STAGE="$WORK/stage"
mkdir -p "$STAGE/.background"
ditto "$APP" "$STAGE/FPP.app"
ln -s /Applications "$STAGE/Applications"
# The background at 1x and 2x in one TIFF, so a Retina screen gets the sharp one.
rsvg-convert -w 600 -h 400 -o "$WORK/bg.png" "$HERE/dmg-background.svg"
rsvg-convert -w 1200 -h 800 -o "$WORK/bg@2x.png" "$HERE/dmg-background.svg"
tiffutil -cathidpicheck "$WORK/bg.png" "$WORK/bg@2x.png" -out "$STAGE/.background/background.tiff" 2> /dev/null

# A read-write image first, for Finder to lay out; then the compressed one.
hdiutil create -quiet -srcfolder "$STAGE" -volname "$VOLNAME" -fs HFS+ -format UDRW -ov "$WORK/rw.dmg"
# diskutil image attach replaces hdiutil attach on newer macOS (which warns
# that it is deprecated); both print "/dev/diskN <tab> hint <tab> mountpoint".
if diskutil image 2>&1 | grep -q '^  attach '; then
    ATTACH=(diskutil image attach)
else
    ATTACH=(hdiutil attach -readwrite -noverify -noautoopen)
fi
MOUNT="$("${ATTACH[@]}" "$WORK/rw.dmg" | awk -F'\t' '/\/Volumes\// { print $NF; exit }' | sed 's/[[:space:]]*$//')"
[ -d "$MOUNT" ] || { echo "could not mount $WORK/rw.dmg" >&2; exit 1; }
DISK="$(basename "$MOUNT")" # "FPP 10.x", or "FPP 10.x 1" if one is mounted already
# Finder learns of a new volume a moment after it is mounted.
for i in $(seq 1 40); do
    [ "$(osascript -e "tell application \"Finder\" to exists disk \"$DISK\"" 2>/dev/null)" = true ] && break
    sleep 0.25
done

# --- the window --------------------------------------------------------------
# 600x400 of content (the background's size), icons 128 points, the app on
# the left and Applications on the right where the background's arrow points.
if ! osascript > /dev/null <<EOF; then
tell application "Finder"
    tell disk "$DISK"
        open
        set current view of container window to icon view
        set toolbar visible of container window to false
        set statusbar visible of container window to false
        set the bounds of container window to {200, 120, 800, 548}
        set opts to the icon view options of container window
        set arrangement of opts to not arranged
        set icon size of opts to 128
        set text size of opts to 13
        set background picture of opts to file ".background:background.tiff"
        set position of item "FPP.app" of container window to {150, 190}
        set position of item "Applications" of container window to {450, 190}
        close
        open
        update without registering applications
        delay 1
        close
    end tell
end tell
EOF
    echo "warning: Finder did not lay out the window (allow the terminal to control Finder); the DMG keeps Finder's default layout" >&2
fi
chflags hidden "$MOUNT/.background"
rm -rf "$MOUNT/.fseventsd"
sync
hdiutil detach -quiet "$MOUNT" || { sleep 2; hdiutil detach -force -quiet "$MOUNT"; }

rm -f "$DMG"
hdiutil convert -quiet "$WORK/rw.dmg" -format ULFO -o "$DMG"

# --- sign and notarize -------------------------------------------------------
if [ "$SIGN" != "-" ]; then
    codesign --force --timestamp --sign "$SIGN" "$DMG"
    if [ "$NOTARIZE" = 1 ] && can_notarize; then
        notarize "$DMG"
        spctl --assess --type open --context context:primary-signature -v "$DMG"
    elif [ "$NOTARIZE" = 1 ]; then
        echo "not notarized: no NOTARIZE_EMAIL/NOTARIZE_PWD in $NOTARIZE_INFO" >&2
    fi
fi

du -h "$DMG" | cut -f1 | xargs echo "built $DMG,"
