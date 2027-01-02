#!/usr/bin/env bash
set -euo pipefail

# Packages the built standalone NamStage.app into /Applications/NamStage Developer.app
# with its own bundle identifier and NamStageDeveloperMode=true so it runs an isolated
# Day-1 Factory Preset sandbox without touching production NamStage presets or assets.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
SRC_APP="${1:-$ROOT_DIR/build/arm64/artifacts/NamStage.app}"
if [[ ! -d "$SRC_APP" && -d "$ROOT_DIR/build/arm64/NamStage.app" ]]; then
  SRC_APP="$ROOT_DIR/build/arm64/NamStage.app"
fi
DST_APP="/Applications/NamStage Developer.app"

if [[ ! -d "$SRC_APP" ]]; then
  echo "error: built standalone app not found at $SRC_APP" >&2
  exit 1
fi

if [[ -d "$DST_APP" ]]; then
  trash "$DST_APP"
fi

ditto "$SRC_APP" "$DST_APP"

PLIST="$DST_APP/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Set :CFBundleName NamStage Developer" "$PLIST"
/usr/libexec/PlistBuddy -c "Set :CFBundleDisplayName NamStage Developer" "$PLIST"
/usr/libexec/PlistBuddy -c "Set :CFBundleIdentifier com.reapertips.namstage.developer" "$PLIST"
/usr/libexec/PlistBuddy -c "Delete :NamStageDeveloperMode" "$PLIST" 2>/dev/null || true
/usr/libexec/PlistBuddy -c "Add :NamStageDeveloperMode bool true" "$PLIST"
# Remove URL scheme from Developer build so namstage:// deep links always open production NamStage.app
/usr/libexec/PlistBuddy -c "Delete :CFBundleURLTypes" "$PLIST" 2>/dev/null || true

xattr -cr "$DST_APP"
codesign --force --deep --sign - "$DST_APP"
codesign --verify --deep --strict "$DST_APP"

echo "Installed and verified: $DST_APP"
