# Signing and notarization for FPP.app and its DMG, sourced by build-app.sh
# and build-dmg.sh (bash).
#
# signing_setup ADHOC IDENTITY
#   Sets SIGN: "-" (ad hoc) when ADHOC is 1; else IDENTITY when given; else
#   the "Developer ID Application" identity, in the keychain, of the
#   DEVELOPMENT_TEAM in ~/.apple-notarize-info (or $FPP_NOTARIZE_INFO) --
#   the file xLights' release script reads; else "-".  Also sets
#   NOTARIZE_EMAIL, NOTARIZE_PWD (an app-specific password) and
#   DEVELOPMENT_TEAM from that file, and nothing else from it: it is sourced
#   in a subshell, so whatever else it holds never reaches the tools run.
#
# can_notarize
#   True when SIGN is a real identity and the file gave the Apple ID and
#   password.
#
# notarize PATH
#   Sends PATH (an .app, zipped for the upload, or a .dmg) to Apple's notary
#   service, waits for the verdict, and staples the ticket to PATH.  Exits on
#   anything but "Accepted", with the submission's id for notarytool log.

signing_setup() {
    local adhoc="$1" identity="$2"
    NOTARIZE_EMAIL="" NOTARIZE_PWD="" DEVELOPMENT_TEAM=""
    NOTARIZE_INFO="${FPP_NOTARIZE_INFO:-$HOME/.apple-notarize-info}"
    if [ "$adhoc" = 0 ] && [ -f "$NOTARIZE_INFO" ]; then
        eval "$(. "$NOTARIZE_INFO" > /dev/null 2>&1
                for v in NOTARIZE_EMAIL NOTARIZE_PWD DEVELOPMENT_TEAM; do printf '%s=%q\n' "$v" "${!v}"; done)"
    fi
    if [ "$adhoc" = 1 ]; then
        SIGN="-"
    elif [ -n "$identity" ]; then
        SIGN="$identity"
    elif [ -n "$DEVELOPMENT_TEAM" ]; then
        SIGN="$(security find-identity -v -p codesigning |
                awk -v team="($DEVELOPMENT_TEAM)\"" 'index($0, "\"Developer ID Application:") && index($0, team) { print $2; exit }')"
        if [ -z "$SIGN" ]; then
            echo "no \"Developer ID Application\" identity for team $DEVELOPMENT_TEAM ($NOTARIZE_INFO) in the keychain" >&2
            exit 1
        fi
        echo "signing with the Developer ID Application identity of team $DEVELOPMENT_TEAM ($NOTARIZE_INFO)"
    else
        SIGN="-"
    fi
}

can_notarize() {
    [ "$SIGN" != "-" ] && [ -n "$NOTARIZE_EMAIL" ] && [ -n "$NOTARIZE_PWD" ]
}

notarize() {
    local path="$1" upload dir result status id team
    team="${DEVELOPMENT_TEAM:-$(codesign -dv "$path" 2>&1 | sed -n 's/^TeamIdentifier=//p')}"
    dir="$(mktemp -d)"
    if [ -d "$path" ]; then
        upload="$dir/$(basename "$path" .app).zip"
        ditto -c -k --keepParent "$path" "$upload"
    else
        upload="$path"
    fi
    echo "sending $path to Apple's notary service (team $team); this takes a few minutes"
    # notarytool takes the password on its command line or from a keychain
    # profile; the file gives it, so it is on the command line while this runs.
    result="$(xcrun notarytool submit "$upload" --apple-id "$NOTARIZE_EMAIL" --password "$NOTARIZE_PWD" \
              --team-id "$team" --wait --output-format json)" || true
    rm -rf "$dir"
    status="$(echo "$result" | sed -n 's/.*"status" *: *"\([^"]*\)".*/\1/p' | head -1)"
    id="$(echo "$result" | sed -n 's/.*"id" *: *"\([^"]*\)".*/\1/p' | head -1)"
    if [ "$status" != "Accepted" ]; then
        echo "notarization of $path: ${status:-failed}${id:+ (xcrun notarytool log $id --apple-id ... --team-id $team)}" >&2
        echo "$result" >&2
        exit 1
    fi
    xcrun stapler staple "$path"
}
