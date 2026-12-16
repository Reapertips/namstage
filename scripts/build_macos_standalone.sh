#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

OTIS_ROOT="/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp"
if [ -n "${RT_AMP_BUILD_ROOT:-}" ]; then
  BUILD_ROOT="$RT_AMP_BUILD_ROOT"
elif [ -d "$OTIS_ROOT" ]; then
  BUILD_ROOT="$OTIS_ROOT/build"
else
  BUILD_ROOT="$REPO_ROOT/build"
fi
DEPS_DIR="${RT_AMP_DEPS_DIR:-$BUILD_ROOT/_deps}"
NCPU="$(sysctl -n hw.ncpu 2>/dev/null || echo 8)"

ARM64_DIR="$BUILD_ROOT/arm64"
mkdir -p "$DEPS_DIR" "$ARM64_DIR"

echo "=== [1/3] Configuring & building arm64 Standalone + Scanner + Tests ==="
nice -n 10 cmake -S "$REPO_ROOT" -B "$ARM64_DIR" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0 \
  -DFETCHCONTENT_BASE_DIR="$DEPS_DIR"

T3K_HDR="$ARM64_DIR/generated/tone3000_config.h"
if [ "${RT_AMP_ALLOW_NO_T3K_KEY:-0}" != "1" ]; then
  if [ ! -f "$T3K_HDR" ] || grep -q '#define RT_AMP_TONE3000_CLIENT_ID ""' "$T3K_HDR"; then
    echo "ERROR: RT_AMP_TONE3000_CLIENT_ID is empty in $T3K_HDR." >&2
    echo "Run outside sandbox so CMake can read KEYS/tone3000_client_id.txt (or set TIPRIG_TONE3000_CLIENT_ID; set RT_AMP_ALLOW_NO_T3K_KEY=1 to override)." >&2
    exit 1
  fi
fi

nice -n 10 cmake --build "$ARM64_DIR" --target tiprig_standalone namstage_vst3_scanner rt_amp_dsp_tests rt_amp_ui_snapshots -j"$NCPU"

APP_BUNDLE="$ARM64_DIR/artifacts/NamStage.app"
SCANNER_BIN="$ARM64_DIR/artifacts/namstage_vst3_scanner"
ENTITLEMENTS="$REPO_ROOT/src/standalone/NamStage.entitlements"

if [ ! -d "$APP_BUNDLE" ]; then
  echo "ERROR: Missing standalone bundle at $APP_BUNDLE" >&2
  exit 1
fi
if [ ! -f "$SCANNER_BIN" ]; then
  echo "ERROR: Missing scanner binary at $SCANNER_BIN" >&2
  exit 1
fi

echo "=== [2/3] Bundling Helpers/namstage_vst3_scanner ==="
mkdir -p "$APP_BUNDLE/Contents/Helpers"
cp "$SCANNER_BIN" "$APP_BUNDLE/Contents/Helpers/namstage_vst3_scanner"
chmod +x "$APP_BUNDLE/Contents/Helpers/namstage_vst3_scanner"

echo "=== [3/3] Codesigning with entitlements & verifying NamStage.app ==="
codesign --force --sign - --entitlements "$ENTITLEMENTS" "$APP_BUNDLE/Contents/Helpers/namstage_vst3_scanner"
codesign --force --deep --sign - --entitlements "$ENTITLEMENTS" "$APP_BUNDLE"
codesign --verify --deep --strict "$APP_BUNDLE"
plutil -lint "$APP_BUNDLE/Contents/Info.plist"

echo "Standalone build complete: $APP_BUNDLE"
