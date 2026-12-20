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
ALLOW_NO_T3K_KEY="${RT_AMP_ALLOW_NO_T3K_KEY:-0}"
SIGN_IDENTITY="${MACOS_APP_SIGN_IDENTITY:--}"
FORCE_CONFIGURE="${FORCE_CONFIGURE:-0}"
BUILD_TESTS="${BUILD_TESTS:-1}"

ARM64_DIR="$BUILD_ROOT/arm64"
X86_DIR="$BUILD_ROOT/x86_64"
UNIV_DIR="$BUILD_ROOT/universal"

mkdir -p "$DEPS_DIR" "$ARM64_DIR" "$X86_DIR" "$UNIV_DIR"

check_t3k_key() {
  local build_dir="$1"
  local hdr="$build_dir/generated/tone3000_config.h"
  if [ "$ALLOW_NO_T3K_KEY" != "1" ]; then
    if [ ! -f "$hdr" ] || grep -q '#define RT_AMP_TONE3000_CLIENT_ID ""' "$hdr"; then
      echo "ERROR: RT_AMP_TONE3000_CLIENT_ID is empty in $hdr." >&2
      echo "Run outside sandbox so CMake can read KEYS/tone3000_client_id.txt (or set TIPRIG_TONE3000_CLIENT_ID; set RT_AMP_ALLOW_NO_T3K_KEY=1 to override)." >&2
      exit 1
    fi
  fi
}

configure_if_needed() {
  local arch="$1"
  local build_dir="$2"
  local arch_deps="$build_dir/_deps"
  local cache="$build_dir/CMakeCache.txt"
  local makefile="$build_dir/Makefile"
  local needs_configure=0

  if [ "$FORCE_CONFIGURE" = "1" ] || [ ! -f "$cache" ] || [ ! -f "$makefile" ]; then
    needs_configure=1
  elif ! grep -q "FETCHCONTENT_BASE_DIR:PATH=$arch_deps" "$cache"; then
    needs_configure=1
  else
    for watch in \
      "$REPO_ROOT/CMakeLists.txt" \
      "$REPO_ROOT/cmake/Dependencies.cmake" \
      "$REPO_ROOT/src/standalone/Info.plist.in"; do
      if [ "$watch" -nt "$makefile" ]; then
        needs_configure=1
        break
      fi
    done
  fi

  if [ "$needs_configure" -eq 1 ]; then
    mkdir -p "$arch_deps"
    for dep in blend2d clap-wrapper; do
      if [ -d "$DEPS_DIR/${dep}-src" ] && [ ! -d "$arch_deps/${dep}-src" ]; then
        ditto "$DEPS_DIR/${dep}-src" "$arch_deps/${dep}-src"
      fi
    done
    nice -n 10 cmake -S "$REPO_ROOT" -B "$build_dir" \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_OSX_ARCHITECTURES="$arch" \
      -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0 \
      -DFETCHCONTENT_BASE_DIR="$arch_deps"
    touch "$makefile"
  else
    echo "  Skipping CMake reconfigure for $arch (Makefile up to date)"
  fi
}

ARM64_TARGETS=(tiprig_standalone namstage_vst3_scanner rt_amp_clap rt_amp_vst3)
X86_TARGETS=(tiprig_standalone namstage_vst3_scanner rt_amp_clap rt_amp_vst3)
if [ "$BUILD_TESTS" = "1" ]; then
  ARM64_TARGETS+=(rt_amp_dep_smoke rt_amp_dsp_tests rt_amp_looper_tests rt_amp_community_tests rt_amp_ui_snapshots rt_amp_calibrate)
  X86_TARGETS+=(rt_amp_dep_smoke rt_amp_dsp_tests rt_amp_looper_tests rt_amp_community_tests rt_amp_ui_snapshots)
fi

echo "=== [1/4] Configuring & building arm64 slice ==="
configure_if_needed arm64 "$ARM64_DIR"
check_t3k_key "$ARM64_DIR"
nice -n 10 cmake --build "$ARM64_DIR" --target "${ARM64_TARGETS[@]}" -j"$NCPU"

echo "=== [2/4] Configuring & building x86_64 slice ==="
configure_if_needed x86_64 "$X86_DIR"
check_t3k_key "$X86_DIR"
nice -n 10 cmake --build "$X86_DIR" --target "${X86_TARGETS[@]}" -j"$NCPU"

echo "=== [3/4] Lipo universal bundles ==="
rm_bundle() {
  local target="$1"
  if [ -e "$target" ]; then
    if command -v trash >/dev/null 2>&1; then
      trash "$target"
    else
      mv "$target" "${target}.old.$$"
    fi
  fi
}

sign_path() {
  local deep=0
  local entitlements=""
  local target=""
  while [ $# -gt 0 ]; do
    case "$1" in
      --deep)
        deep=1
        shift
        ;;
      --entitlements)
        entitlements="$2"
        shift 2
        ;;
      *)
        target="$1"
        shift
        ;;
    esac
  done

  local args=(--force --sign "$SIGN_IDENTITY")
  if [ "$SIGN_IDENTITY" != "-" ]; then
    args+=(--options runtime --timestamp)
  fi
  if [ "$deep" -eq 1 ]; then
    args+=(--deep)
  fi
  if [ -n "$entitlements" ]; then
    args+=(--entitlements "$entitlements")
  fi
  codesign "${args[@]}" "$target"
}

SCANNER_ARM="$ARM64_DIR/artifacts/namstage_vst3_scanner"
SCANNER_X86="$X86_DIR/artifacts/namstage_vst3_scanner"
ENTITLEMENTS="$REPO_ROOT/src/standalone/NamStage.entitlements"

if [ ! -f "$SCANNER_ARM" ] || [ ! -f "$SCANNER_X86" ]; then
  echo "ERROR: Missing namstage_vst3_scanner slice ($SCANNER_ARM or $SCANNER_X86)" >&2
  exit 1
fi

for ext in clap vst3; do
  SRC_ARM="$ARM64_DIR/artifacts/NamStage.$ext"
  SRC_X86="$X86_DIR/artifacts/NamStage.$ext"
  DST="$UNIV_DIR/NamStage.$ext"

  if [ ! -d "$SRC_ARM" ] || [ ! -d "$SRC_X86" ]; then
    echo "ERROR: Missing slice bundle for .$ext ($SRC_ARM or $SRC_X86)" >&2
    exit 1
  fi

  rm_bundle "$DST"
  ditto "$SRC_ARM" "$DST"
  lipo -create \
    "$SRC_ARM/Contents/MacOS/NamStage" \
    "$SRC_X86/Contents/MacOS/NamStage" \
    -output "$DST/Contents/MacOS/NamStage"
  mkdir -p "$DST/Contents/Helpers"
  lipo -create \
    "$SCANNER_ARM" \
    "$SCANNER_X86" \
    -output "$DST/Contents/Helpers/namstage_vst3_scanner"
  chmod +x "$DST/Contents/Helpers/namstage_vst3_scanner"
  sign_path --entitlements "$ENTITLEMENTS" "$DST/Contents/Helpers/namstage_vst3_scanner"
  if [ -f "$REPO_ROOT/docs/NamStage User Guide.pdf" ]; then
    mkdir -p "$DST/Contents/Resources"
    cp "$REPO_ROOT/docs/NamStage User Guide.pdf" "$DST/Contents/Resources/NamStage User Guide.pdf"
  fi
  sign_path --deep "$DST"
  touch "$DST"
done

APP_ARM="$ARM64_DIR/artifacts/NamStage.app"
APP_X86="$X86_DIR/artifacts/NamStage.app"
APP_DST="$UNIV_DIR/NamStage.app"

if [ ! -d "$APP_ARM" ] || [ ! -d "$APP_X86" ]; then
  echo "ERROR: Missing NamStage.app slice ($APP_ARM or $APP_X86)" >&2
  exit 1
fi

rm_bundle "$APP_DST"
ditto "$APP_ARM" "$APP_DST"
lipo -create \
  "$APP_ARM/Contents/MacOS/NamStage" \
  "$APP_X86/Contents/MacOS/NamStage" \
  -output "$APP_DST/Contents/MacOS/NamStage"

mkdir -p "$APP_DST/Contents/Helpers"
lipo -create \
  "$SCANNER_ARM" \
  "$SCANNER_X86" \
  -output "$APP_DST/Contents/Helpers/namstage_vst3_scanner"
chmod +x "$APP_DST/Contents/Helpers/namstage_vst3_scanner"

if [ -f "$REPO_ROOT/docs/NamStage User Guide.pdf" ]; then
  mkdir -p "$APP_DST/Contents/Resources"
  cp "$REPO_ROOT/docs/NamStage User Guide.pdf" "$APP_DST/Contents/Resources/NamStage User Guide.pdf"
fi

sign_path --entitlements "$ENTITLEMENTS" "$APP_DST/Contents/Helpers/namstage_vst3_scanner"
sign_path --deep --entitlements "$ENTITLEMENTS" "$APP_DST"
touch "$APP_DST"

echo "=== [4/4] Verifying universal architectures & signatures ==="
VERIFY_BINS=(
  "$UNIV_DIR/NamStage.clap/Contents/MacOS/NamStage"
  "$UNIV_DIR/NamStage.vst3/Contents/MacOS/NamStage"
  "$APP_DST/Contents/MacOS/NamStage"
  "$APP_DST/Contents/Helpers/namstage_vst3_scanner"
)

for BIN in "${VERIFY_BINS[@]}"; do
  INFO="$(lipo -info "$BIN")"
  echo "  $INFO"
  if [[ "$INFO" != *"arm64"* ]] || [[ "$INFO" != *"x86_64"* ]]; then
    echo "ERROR: $BIN is not universal arm64 + x86_64" >&2
    exit 1
  fi
done

for BUNDLE in "$UNIV_DIR/NamStage.clap" "$UNIV_DIR/NamStage.vst3" "$APP_DST"; do
  codesign --verify --deep --strict "$BUNDLE"
  plutil -lint "$BUNDLE/Contents/Info.plist"
done

echo "Universal build complete: $UNIV_DIR"
