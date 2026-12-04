#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 4 || $4 != *.app ]]; then
    printf 'Usage: [OMNI_SIGN_IDENTITY=-] bash %s HELPER SWIFT_CHECK REFERENCE_WAV NEW_APP.app\n' "$0" >&2
    exit 2
fi

root=$(cd "$(dirname "$0")/.." && pwd)
helper=$1 check=$2 voice=$3 app=$4
identity=${OMNI_SIGN_IDENTITY:--}
id=local.omniduplex.sandbox-check
mkdir "$app"
contents=$app/Contents
cmake -DHELPER="$helper" -DSTAGE="$contents" -DAPP_HELPER_IDENTIFIER="$id.omni-duplex-helper" \
    -P "$root/cmake/stage-macos-helper.cmake"
mkdir "$contents/MacOS" "$contents/Resources"
cp "$check" "$contents/MacOS/omni-helper-check"
cp "$voice" "$contents/Resources/default_ref_audio.wav"
printf '%s\n' '<?xml version="1.0" encoding="UTF-8"?>' '<plist version="1.0"><dict>' \
    "<key>CFBundleIdentifier</key><string>$id</string>" \
    '<key>CFBundleExecutable</key><string>omni-helper-check</string>' \
    '<key>CFBundleName</key><string>Omni Duplex Sandbox Check</string>' \
    '<key>CFBundlePackageType</key><string>APPL</string>' \
    '<key>CFBundleVersion</key><string>1</string>' '</dict></plist>' > "$contents/Info.plist"

sign=(codesign --force --sign "$identity" --timestamp=none)
if [[ $identity != - ]]; then
    for lib in "$contents/Frameworks/"*.dylib; do
        [[ -L $lib ]] || "${sign[@]}" "$lib"
    done
    "${sign[@]}" --options runtime --identifier "$id.omni-duplex-helper" \
        --entitlements "$root/macos/Helper/Helper.entitlements" "$contents/Helpers/omni-duplex-helper"
fi
entitlements=$(mktemp)
trap 'rm -f "$entitlements"' EXIT
printf '%s\n' '<?xml version="1.0" encoding="UTF-8"?>' '<plist version="1.0"><dict>' \
    '<key>com.apple.security.app-sandbox</key><true/>' \
    '<key>com.apple.security.files.user-selected.read-only</key><true/>' '</dict></plist>' > "$entitlements"
"${sign[@]}" --options runtime --entitlements "$entitlements" "$app"
codesign --verify --strict --deep "$app"
