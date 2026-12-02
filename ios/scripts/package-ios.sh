#!/bin/bash
set -euo pipefail

VERSION="${1:-0.7.23}"
if [[ ! "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+([-.][A-Za-z0-9.-]+)?$ ]]; then
  echo "Invalid version: $VERSION" >&2
  exit 1
fi
PROJECT="ios/SwitchFrameTap.xcodeproj"
SCHEME="SwitchFrameTap"
BUNDLE_ID="io.github.tomasuribe.switchframetap.ios"
DERIVED_DATA="build/ios"
DIST="dist"
mkdir -p "$DIST"

if [[ -z "${IOS_CERTIFICATE_BASE64:-}" && -z "${IOS_PROVISIONING_PROFILE_BASE64:-}" && -z "${IOS_TEAM_ID:-}" ]]; then
  xcodebuild -project "$PROJECT" -scheme "$SCHEME" -configuration Release \
    -sdk iphoneos -destination 'generic/platform=iOS' -derivedDataPath "$DERIVED_DATA" \
    CODE_SIGNING_ALLOWED=NO build
  ditto -c -k --sequesterRsrc --keepParent \
    "$DERIVED_DATA/Build/Products/Release-iphoneos/SwitchFrameTap.app" \
    "$DIST/switch-frame-tap-${VERSION}-ios-unsigned.app.zip"
  echo "Built an unsigned app bundle; set all iOS signing secrets to export an installable IPA."
  exit 0
fi

if [[ -z "${IOS_CERTIFICATE_BASE64:-}" || -z "${IOS_CERTIFICATE_PASSWORD:-}" \
   || -z "${IOS_PROVISIONING_PROFILE_BASE64:-}" || -z "${IOS_TEAM_ID:-}" ]]; then
  echo "Provide IOS_CERTIFICATE_BASE64, IOS_CERTIFICATE_PASSWORD, IOS_PROVISIONING_PROFILE_BASE64, and IOS_TEAM_ID together." >&2
  exit 1
fi

TEMP_DIR="$(mktemp -d)"
KEYCHAIN="$TEMP_DIR/ios-build.keychain-db"
KEYCHAIN_PASSWORD="$(uuidgen)"
trap 'security delete-keychain "$KEYCHAIN" >/dev/null 2>&1 || true; rm -rf "$TEMP_DIR"' EXIT

printf '%s' "$IOS_CERTIFICATE_BASE64" | base64 -D > "$TEMP_DIR/signing.p12"
printf '%s' "$IOS_PROVISIONING_PROFILE_BASE64" | base64 -D > "$TEMP_DIR/profile.mobileprovision"
security create-keychain -p "$KEYCHAIN_PASSWORD" "$KEYCHAIN"
security set-keychain-settings -lut 21600 "$KEYCHAIN"
security unlock-keychain -p "$KEYCHAIN_PASSWORD" "$KEYCHAIN"
security import "$TEMP_DIR/signing.p12" -k "$KEYCHAIN" -P "$IOS_CERTIFICATE_PASSWORD" \
  -T /usr/bin/codesign -T /usr/bin/security
security set-key-partition-list -S apple-tool:,apple: -s -k "$KEYCHAIN_PASSWORD" "$KEYCHAIN"
security list-keychains -d user -s "$KEYCHAIN" login.keychain-db
security default-keychain -d user -s "$KEYCHAIN"

security cms -D -i "$TEMP_DIR/profile.mobileprovision" > "$TEMP_DIR/profile.plist"
PROFILE_UUID="$(/usr/libexec/PlistBuddy -c 'Print :UUID' "$TEMP_DIR/profile.plist")"
PROFILE_TEAM="$(/usr/libexec/PlistBuddy -c 'Print :TeamIdentifier:0' "$TEMP_DIR/profile.plist")"
PROFILE_NAME="$(/usr/libexec/PlistBuddy -c 'Print :Name' "$TEMP_DIR/profile.plist")"
PROFILE_GET_TASK_ALLOW="$(/usr/libexec/PlistBuddy -c 'Print :Entitlements:get-task-allow' "$TEMP_DIR/profile.plist")"
PROFILE_ALL_DEVICES="$(/usr/libexec/PlistBuddy -c 'Print :ProvisionsAllDevices' "$TEMP_DIR/profile.plist" 2>/dev/null || echo false)"
if [[ "$PROFILE_TEAM" != "$IOS_TEAM_ID" ]]; then
  echo "IOS_TEAM_ID does not match the provisioning profile's TeamIdentifier." >&2
  exit 1
fi

SIGNING_CERTIFICATE="Apple Distribution"
if [[ "$PROFILE_GET_TASK_ALLOW" == "true" ]]; then
  EXPORT_METHOD="development"
  SIGNING_CERTIFICATE="Apple Development"
elif [[ "$PROFILE_ALL_DEVICES" == "true" ]]; then
  EXPORT_METHOD="enterprise"
elif /usr/libexec/PlistBuddy -c 'Print :ProvisionedDevices' "$TEMP_DIR/profile.plist" >/dev/null 2>&1; then
  EXPORT_METHOD="ad-hoc"
else
  EXPORT_METHOD="app-store-connect"
fi

PROFILE_DIR="$HOME/Library/MobileDevice/Provisioning Profiles"
mkdir -p "$PROFILE_DIR"
cp "$TEMP_DIR/profile.mobileprovision" "$PROFILE_DIR/${PROFILE_UUID}.mobileprovision"

xcodebuild -project "$PROJECT" -scheme "$SCHEME" -configuration Release \
  -destination 'generic/platform=iOS' -derivedDataPath "$DERIVED_DATA" \
  -archivePath "$TEMP_DIR/SwitchFrameTap.xcarchive" \
  CODE_SIGN_STYLE=Manual DEVELOPMENT_TEAM="$IOS_TEAM_ID" \
  CODE_SIGN_IDENTITY="$SIGNING_CERTIFICATE" \
  PROVISIONING_PROFILE_SPECIFIER="$PROFILE_NAME" archive

python3 - "$TEMP_DIR/ExportOptions.plist" "$EXPORT_METHOD" "$IOS_TEAM_ID" "$PROFILE_UUID" "$BUNDLE_ID" "$SIGNING_CERTIFICATE" <<'PY'
import plistlib
import sys

path, method, team, profile, bundle_id, certificate = sys.argv[1:]
options = {
    "method": method,
    "teamID": team,
    "signingStyle": "manual",
    "signingCertificate": certificate,
    "provisioningProfiles": {bundle_id: profile},
    "stripSwiftSymbols": True,
}
with open(path, "wb") as output:
    plistlib.dump(options, output)
PY

xcodebuild -exportArchive -archivePath "$TEMP_DIR/SwitchFrameTap.xcarchive" \
  -exportPath "$TEMP_DIR/export" -exportOptionsPlist "$TEMP_DIR/ExportOptions.plist"
cp "$TEMP_DIR/export/SwitchFrameTap.ipa" "$DIST/switch-frame-tap-${VERSION}-ios.ipa"
echo "Exported signed IPA with the ${EXPORT_METHOD} provisioning profile."
