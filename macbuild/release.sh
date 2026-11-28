#!/bin/sh
# ---------------------------------------------------------------------------
# Build, sign, notarise and staple NOLF2Launcher.app -- from the command line.
#
#   macbuild/release.sh "Developer ID Application: Your Name (TEAMID)" [profile]
#
# This is the scripted alternative to Xcode's own route (Product > Archive, then
# Distribute App > Direct Distribution in the Organizer), which does the same
# job with no script at all. Both build NOLF2.xcodeproj; neither needs CMake.
#
# `profile` is a notarytool keychain profile. Create it once with:
#
#   xcrun notarytool store-credentials nolf2-notary \
#       --apple-id you@example.com --team-id TEAMID --password <app-specific-password>
#
# ⚠️ The app-specific password comes from appleid.apple.com, NOT your Apple ID
# password. Store it via the command above so it never appears in a script.
#
# ⚠️ Notarisation UPLOADS the bundle to Apple. This script only does that when
# you pass a profile name; without one it builds and signs locally and stops,
# so you can inspect the result first.
# ---------------------------------------------------------------------------
set -e

IDENTITY=${1:?Usage: release.sh "Developer ID Application: ... (TEAMID)" [notary-profile]}
PROFILE=$2

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=$ROOT/build-xcode
APP=$BUILD/Release/NOLF2Launcher.app

# ⚠️ THE TEAM ID COMES FROM THE CERTIFICATE, NOT FROM ITS NAME.
#
# This used to be the parenthesised suffix of the identity string, which is only
# the team for a "Developer ID" certificate. On an "Apple Development" one the
# parenthesis holds the CERTIFICATE's id and the team is somewhere else entirely:
#
#   CN=Apple Development: Matthias Schonder (B99SCL239F)  OU=EJBTKE7CEJ
#                                            ^ not a team    ^ the team
#
# Passing the former as DEVELOPMENT_TEAM fails every target with "No certificate
# for team 'X' matching 'Y' found", which reads as a missing certificate when the
# certificate is present and merely mislabelled. The team is the OU field.
TEAM=$(security find-certificate -c "$IDENTITY" -p 2>/dev/null \
       | openssl x509 -noout -subject 2>/dev/null \
       | sed -n 's|.*/OU=\([A-Z0-9]*\).*|\1|p')
# Fall back to the old parse if the certificate is not in the keychain, so the
# failure is still xcodebuild's clear one rather than this script's.
[ -n "$TEAM" ] || TEAM=$(printf '%s' "$IDENTITY" | sed -n 's/.*(\([A-Z0-9]*\))$/\1/p')
[ -n "$TEAM" ] || { echo "Could not determine a Team ID for that identity."; exit 1; }

# (This script used to clear "archive residue" here: with the CMake-generated
# project, Product > Archive replaced the products in this folder with symlinks
# into Xcode's archive intermediates. NOLF2.xcodeproj archives into DerivedData
# like any other project and never touches $BUILD, so there is nothing to clear.)

# ⚠️ A STAPLED .app CANNOT BE REBUILT IN PLACE.
#
# Once a notarisation ticket has been stapled into the bundle, macOS treats it
# as a managed application and App Management protection blocks other processes
# from modifying its contents. The build then fails in the launcher's PostBuild
# copy with "Error copying file (if different) ... Lithtech" and, by hand,
# "Operation not permitted" -- which reads like a build fault and is not. There
# are no uchg flags and chmod is irrelevant; the markers are the bundle's
# com.apple.provenance / com.apple.macl xattrs.
#
# Deleting the bundle is allowed, so do that and let the build make a fresh one.
# Nothing is lost: the signed+stapled artifact of the previous version is the
# dist zip this script produces.
if [ -d "$APP" ]; then
    echo "==> Removing the previous bundle (a stapled .app cannot be rebuilt in place)"
    rm -rf "$APP"
fi

echo "==> Building Release (signed as $TEAM)"
# ⚠️ KEEP THE LOG. This used to be `> /dev/null`, so a failure printed nothing
# but "** BUILD FAILED **" and every diagnosis started by re-running the build
# by hand to find out what went wrong. The full log is too noisy to show, so it
# goes to a file and only the error lines are echoed.
mkdir -p "$BUILD"
BUILD_LOG=$BUILD/release-build.log
# SYMROOT/OBJROOT keep the products where they have always been
# ($BUILD/Release/NOLF2Launcher.app) instead of in Xcode's DerivedData.
if ! xcodebuild -project "$ROOT/NOLF2.xcodeproj" \
        -target NOLF2Launcher -configuration Release \
        SYMROOT="$BUILD" OBJROOT="$BUILD/Intermediates" \
        CODE_SIGN_IDENTITY="$IDENTITY" DEVELOPMENT_TEAM="$TEAM" \
        CODE_SIGN_STYLE=Manual OTHER_CODE_SIGN_FLAGS="--timestamp" \
        build > "$BUILD_LOG" 2>&1
then
    echo "** BUILD FAILED **"
    # warning: too -- a linker warning fails the link (-fatal_warnings) but the
    # only error line it leaves is "linker command failed with exit code 1".
    grep -E 'error:|warning:' "$BUILD_LOG" | sort -u | head -10
    echo "    full log: $BUILD_LOG"
    exit 1
fi

# ★ ZERO WARNINGS. The project treats warnings as errors -- C/C++/Objective-C
# (GCC_TREAT_WARNINGS_AS_ERRORS), Swift (SWIFT_TREAT_WARNINGS_AS_ERRORS) and the
# linker (-Wl,-fatal_warnings) -- so those already failed the build above. This
# catches the rest, which no build setting can turn into an error: libtool,
# Xcode's own tools, anything else that prints a warning. A release is not made
# from a build that warned.
if grep -q 'warning:' "$BUILD_LOG"; then
    echo "** BUILD HAS WARNINGS ** (zero-warnings policy)"
    grep 'warning:' "$BUILD_LOG" | sort -u | head -20
    echo "    full log: $BUILD_LOG"
    exit 1
fi

# ⚠️ Sign inner-out. The nested binaries must each carry Developer ID AND the
# hardened runtime, or notarisation is rejected — the enclosing app's signature
# is not enough. Re-signing here is belt-and-braces: the project already sets
# ENABLE_HARDENED_RUNTIME for every target and signs the embedded copies itself,
# and this guarantees the secure timestamp too.
# ⚠️ --identifier EXPLICITLY. These are plain Mach-O files, not bundles, so
# there is no Info.plist for codesign to take an identifier from: without this
# it invents one per build ("Lithtech-55554944aad12..."), which is unstable
# across builds. Xcode's PRODUCT_BUNDLE_IDENTIFIER does not apply to unbundled
# products, so it has to be set here.
echo "==> Signing embedded modules"
sign_one() {   # sign_one <file> <identifier>
    codesign --force --options runtime --timestamp \
             --identifier "$2" --sign "$IDENTITY" "$1"
}
sign_one "$APP/Contents/Frameworks/libCShell.dylib"   com.schonder.nolf2mac.cshell
sign_one "$APP/Contents/Frameworks/libObject.lto"     com.schonder.nolf2mac.object
sign_one "$APP/Contents/Frameworks/libClientFx.dylib" com.schonder.nolf2mac.clientfx
sign_one "$APP/Contents/MacOS/Lithtech"               com.schonder.nolf2mac.lithtech
echo "==> Signing the app"
codesign --force --options runtime --timestamp --sign "$IDENTITY" "$APP"

echo "==> Verifying"
codesign --verify --strict --verbose=2 "$APP"
# Every Mach-O must show the runtime flag; anything at 0x2 would be rejected.
for f in "$APP/Contents/MacOS/"* "$APP/Contents/Frameworks/"*; do
    printf '    %-22s ' "$(basename "$f")"
    codesign -dvv "$f" 2>&1 | grep -o 'flags=0x[0-9a-f]*([a-z,]*)' || echo '(none)'
done

if [ -z "$PROFILE" ]; then
    echo ""
    echo "Built and signed: $APP"
    echo "No notary profile given, so nothing was uploaded."
    echo "Re-run with the profile name to notarise."
    exit 0
fi

# ⚠️ TWO DIFFERENT ZIPS. The one uploaded is only a carrier for the bits Apple
# inspects; the ticket comes back separately and is stapled INTO THE .app. So
# the archive you distribute must be created AFTER stapling — re-using the
# submission zip ships an UNSTAPLED app, which then needs an online Gatekeeper
# check on first launch and fails outright offline.
SUBMIT_ZIP=$BUILD/NOLF2Launcher-submit.zip
DIST_ZIP=$BUILD/NOLF2Launcher.zip

echo "==> Submitting to Apple for notarisation"
rm -f "$SUBMIT_ZIP"
/usr/bin/ditto -c -k --keepParent "$APP" "$SUBMIT_ZIP"
xcrun notarytool submit "$SUBMIT_ZIP" --keychain-profile "$PROFILE" --wait

echo "==> Stapling"
xcrun stapler staple "$APP"
xcrun stapler validate "$APP"

echo "==> Packaging the stapled app for distribution"
rm -f "$DIST_ZIP" "$SUBMIT_ZIP"
/usr/bin/ditto -c -k --keepParent "$APP" "$DIST_ZIP"

echo ""
echo "Gatekeeper assessment:"
spctl --assess --type execute --verbose=2 "$APP" || true
echo ""
echo "SHIP THIS:  $DIST_ZIP"
